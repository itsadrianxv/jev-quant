#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <optional>
#include <utility>
#include <mutex>

#include "common/async_logger.h"
#include "common/lf_queue.h"
#include "exchange/market_data/market_update.h"
#include "exchange/order_server/client_request.h"
#include "exchange/order_server/client_response.h"
#include "jev_decision.h"
#include "feature_engine.h"
#include "market_order_book.h"
#include "order_manager.h"
#include "position_keeper.h"
#include "risk_manager.h"
#include "trading/performance/measurement.h"
#include "trading/performance/callgrind_profiler.h"

namespace Trading {

/// Participant-side event owner. All callbacks run on the TradeEngine thread
/// when processPending() or run() drains the queues.
class TradeEngine final {
  public:
    using ClientResponseHandler =
            std::function<void(const Exchange::ClientResponse&)>;
    using MarketUpdateHandler =
            std::function<void(const Exchange::MarketUpdate&, const MarketOrderBook&)>;
    using JevDecisionHandler = std::function<void(const JevDecision&)>;

    /// Transfer unbound handles; the owning logger must outlive this component.
    TradeEngine(Common::ClientId client_id, RiskLimits risk_limits,
                            Exchange::ClientRequestLFQueue* outgoing_requests,
                            Exchange::ClientResponseLFQueue* incoming_responses,
                            Exchange::MarketUpdateLFQueue* incoming_market_updates,
                            JevDecisionLFQueue* incoming_jev_decisions,
                            std::optional<Common::AsyncLogger::ProducerHandle> log_handle = std::nullopt);

    TradeEngine(Exchange::ClientRequestLFQueue* outgoing_requests,
                            Exchange::ClientResponseLFQueue* incoming_responses,
                            Exchange::MarketUpdateLFQueue* incoming_market_updates,
                            JevDecisionLFQueue* incoming_jev_decisions);

    ~TradeEngine();

    TradeEngine(const TradeEngine&) = delete;
    TradeEngine& operator=(const TradeEngine&) = delete;
    TradeEngine(TradeEngine&&) = delete;
    TradeEngine& operator=(TradeEngine&&) = delete;

    auto start() -> void;
    auto stop() -> void;

    /// Drain available queues once in response, market, and Jev order.
    auto processPending() -> bool;

    // Install before start; measurement must outlive all workers.
    void setMeasurement(Measurement* measurement) noexcept { measurement_ = measurement; }
    void setCallgrindProfiler(CallgrindProfiler* profiler) noexcept { profiler_ = profiler; }

    /// Send a request to the OrderGateway queue.
    auto sendClientRequest(const Exchange::ClientRequest& request) -> void;

    /// Populate and enqueue an order request directly into the outgoing LFQueue slot.
    auto sendOrderRequest(Exchange::ClientRequestType type,
                          Common::ClientId client_id,
                          Common::TickerId ticker_id,
                          Common::OrderId order_id,
                          Common::Side side,
                          Common::Price price,
                          Common::Qty qty,
                          Common::OrderType order_type,
                          Common::OrderOffset offset) -> void;

    auto registerEvaluation(Common::TickerId ticker_id,
                                                    std::uint64_t evaluation_id) -> void;

    auto attachJevEvaluationQueue(JevEvaluationStateLFQueue* evaluations,
                                                                std::chrono::milliseconds interval,
                                                                Common::TickerId ticker_id = 0) -> void;

    auto setDecisionOrderQuantity(Common::Qty quantity) -> void {
        if (quantity == 0 || quantity == Common::Qty_INVALID) {
            throw std::invalid_argument("Decision order quantity must be positive");
        }
        decision_order_quantity_ = quantity;
    }

    auto setVerboseMarketData(bool enabled) noexcept -> void {
        verbose_market_data_ = enabled;
    }

    // Configure before starting the engine. Applies to the simex integration.
    auto enableSimexConstraints() noexcept -> void { simex_constraints_ = true; }

    // Configure before start; mailbox updates are safe from the venue thread.
    void enableSingleOrderVenue() noexcept {
        single_order_venue_ = true;
        simex_constraints_ = true;
        venue_ready_.store(false, std::memory_order_release);
    }
    void updateVenueState(bool ready, AccountState account, double multiplier) {
        std::scoped_lock lock(venue_write_mutex_);
        const auto seq = venue_seq_.load(std::memory_order_relaxed);
        venue_seq_.store(seq + 1, std::memory_order_relaxed);
        // Release fence strictly orders odd seq before relaxed payload stores
        // and synchronizes with readVenueSnapshot()'s acquire fence.
        std::atomic_thread_fence(std::memory_order_release);
        venue_available_margin_.store(account.available_margin_, std::memory_order_relaxed);
        venue_used_margin_.store(account.used_margin_, std::memory_order_relaxed);
        venue_equity_.store(account.equity_, std::memory_order_relaxed);
        venue_multiplier_.store(multiplier, std::memory_order_relaxed);
        venue_seq_.store(seq + 2, std::memory_order_release);
        venue_ready_.store(ready, std::memory_order_release);
        if (!ready) {
            for (auto& id : latest_evaluation_ids_) {
                id.store(0, std::memory_order_release);
            }
        }
    }
    void disableVenueTrading() noexcept {
        std::scoped_lock lock(venue_write_mutex_);
        venue_ready_.store(false, std::memory_order_release);
        for (auto& id : latest_evaluation_ids_) {
            id.store(0, std::memory_order_release);
        }
    }

    [[nodiscard]] auto acceptsEvaluation(const JevEvaluationState& state) const noexcept -> bool {
        return (!single_order_venue_ || venue_ready_.load(std::memory_order_acquire)) &&
               state.ticker_id_ < latest_evaluation_ids_.size() &&
               state.evaluation_id_ != 0 &&
               latest_evaluation_ids_[state.ticker_id_].load(std::memory_order_acquire) == state.evaluation_id_;
    }

    [[nodiscard]] auto buildJevEvaluationState(Common::TickerId ticker_id,
                                                                                            std::uint64_t evaluation_id) const
            -> JevEvaluationState;

    auto setAccountState(const AccountState& account_state) -> void {
        account_state_ = account_state;
    }

    [[nodiscard]] auto clientId() const noexcept -> Common::ClientId {
        return client_id_;
    }

    [[nodiscard]] auto positionKeeper() const noexcept -> const PositionKeeper& {
        return position_keeper_;
    }

    [[nodiscard]] auto orderManager() noexcept -> OrderManager& {
        return order_manager_;
    }

    [[nodiscard]] auto marketOrderBook(Common::TickerId ticker_id) noexcept
            -> MarketOrderBook& {
        return *ticker_order_books_.at(ticker_id);
    }

    [[nodiscard]] auto running() const noexcept -> bool {
        return running_.load(std::memory_order_acquire);
    }

    ClientResponseHandler onClientResponse;
    MarketUpdateHandler onMarketUpdate;
    JevDecisionHandler onJevDecision;

  private:
    static auto defaultRiskLimits() -> RiskLimits;

    auto run() -> void;
    auto processClientResponses() -> bool;
    auto processMarketUpdates() -> bool;
    auto processJevDecisions() -> bool;
    auto scheduleJevEvaluation() -> bool;
    auto handleClientResponse(const Exchange::ClientResponse& response) -> void;
    auto handleMarketUpdate(const Exchange::MarketUpdate& update,
                                                    const MarketOrderBook& book) -> void;
    auto handleJevDecision(const JevDecision& decision) -> void;
    [[gnu::noinline, gnu::cold]] auto recordDecisionDrop(std::string_view event,
                                                         const JevDecision& decision) -> void;
    auto buildJevEvaluationStateInto(JevEvaluationState& state,
                                     Common::TickerId ticker_id,
                                     std::uint64_t evaluation_id,
                                     std::uint64_t now_ns) const -> void;
    auto readVenueSnapshot(AccountState& account, double& multiplier) const noexcept -> void;
    auto finalizeOutgoingRequest(Exchange::ClientRequest* slot) -> void;

    Measurement* measurement_ = nullptr;
    CallgrindProfiler* profiler_ = nullptr;
    std::array<Common::PerformanceTrace, Common::ME_MAX_TICKERS> latest_traces_{};
    Common::PerformanceTrace decision_trace_{};

    const Common::ClientId client_id_ = Common::ClientId_INVALID;
    PositionKeeper position_keeper_;
    RiskManager risk_manager_;
    OrderManager order_manager_;
    AccountState account_state_{};
    std::array<std::atomic<std::uint64_t>, Common::ME_MAX_TICKERS> latest_evaluation_ids_{};
    std::array<FeatureEngine, Common::ME_MAX_TICKERS> feature_engines_{};
    JevEvaluationStateLFQueue* outgoing_jev_evaluations_ = nullptr;
    std::uint64_t jev_evaluation_interval_ns_ = 2000000000ULL;
    std::uint64_t next_jev_evaluation_at_ns_ = 0;
    Common::TickerId jev_ticker_id_ = 0;
    std::uint64_t next_evaluation_id_ = 1;
    Common::Qty decision_order_quantity_ = 1;

    Exchange::ClientRequestLFQueue* outgoing_requests_ = nullptr;
    Exchange::ClientResponseLFQueue* incoming_responses_ = nullptr;
    Exchange::MarketUpdateLFQueue* incoming_market_updates_ = nullptr;
    JevDecisionLFQueue* incoming_jev_decisions_ = nullptr;

    std::array<std::unique_ptr<MarketOrderBook>, Common::ME_MAX_TICKERS>
            ticker_order_books_{};

    std::atomic<bool> running_{false};
    std::jthread worker_;
    std::optional<Common::AsyncLogger::ProducerHandle> log_handle_;
    bool verbose_market_data_ = false;
    bool simex_constraints_ = false;
    bool single_order_venue_ = false;

    // Cross-thread venue mailbox isolated on its own cache line (lock-free SeqLock reads).
    alignas(64) std::atomic<bool> venue_ready_{true};
    std::atomic<std::uint64_t> venue_seq_{0};
    std::atomic<double> venue_available_margin_{0.0};
    std::atomic<double> venue_used_margin_{0.0};
    std::atomic<double> venue_equity_{0.0};
    std::atomic<double> venue_multiplier_{1.0};
    mutable std::mutex venue_write_mutex_;
};

}  // namespace Trading
