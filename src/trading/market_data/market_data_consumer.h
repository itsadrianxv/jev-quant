#pragma once

#include <atomic>
#include <cstddef>
#include <exception>
#include <functional>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

#include "common/async_logger.h"
#include "common/lf_queue.h"
#include "common/macros.h"
#include "common/time_utils.h"
#include "common/types.h"
#include "exchange/market_data/market_update.h"

namespace Trading {

/// Owns the market worker; adapters supply poll callbacks with bounded work and waits.
/// Publishing and sequence access belong to that worker, or to one synchronous
/// caller when no worker is started. Do not mix synchronous and worker use.
class MarketDataConsumer final {
  public:
    /// Transfer unbound handles; the owning logger must outlive this component.
    MarketDataConsumer(Common::ClientId client_id,
                                          Exchange::MarketUpdateLFQueue* market_updates,
                                          std::optional<Common::AsyncLogger::ProducerHandle> log_handle = std::nullopt,
                                          bool verbose_market_data = false)
            : client_id_(client_id), market_updates_(market_updates), log_handle_(std::move(log_handle)),
              verbose_market_data_(verbose_market_data) {}

    ~MarketDataConsumer();

    MarketDataConsumer(const MarketDataConsumer&) = delete;
    MarketDataConsumer& operator=(const MarketDataConsumer&) = delete;
    MarketDataConsumer(MarketDataConsumer&&) = delete;
    MarketDataConsumer& operator=(MarketDataConsumer&&) = delete;

    /// Lifecycle calls are serialized by the owner. A stopped worker cannot restart.
    auto start() -> void;
    auto stop() noexcept -> void;
    /// Configure before start, or clear after stop, on the lifecycle owner thread.
    auto setPollHandler(std::function<void()> handler) -> void;
    /// Low-overhead raw function pointer alternative to setPollHandler().
    auto setPollCallback(void (*fn)(void*), void* ctx) -> void;

    auto publishMarketUpdate(const Exchange::MarketUpdate& update) -> void;

    /// Populate and publish a MarketUpdate directly inside the outgoing LFQueue slot,
    /// avoiding a 320-byte stack construction and copy on every depth tick.
    template <typename PopulateFn>
    auto publishMarketUpdateInPlace(PopulateFn&& populate) -> void {
        if (UNLIKELY(market_updates_ == nullptr)) {
            throw std::logic_error("MarketDataConsumer queue is null");
        }
        if (UNLIKELY(log_handle_.has_value() && !logging_started_)) {
            ensureLoggingStarted();
        }
        auto* slot = market_updates_->tryGetNextToWriteTo();
        if (UNLIKELY(slot == nullptr)) {
            std::terminate();
        }
        populate(*slot);
        if (UNLIKELY(slot->trace_.source_id != 0)) {
            slot->trace_.t[2] = Common::nowSteadyNs();
        }
        const auto ticker_id = slot->ticker_id_;
        market_updates_->updateWriteIndex();
        ++local_receive_seq_num_;
        if (UNLIKELY(log_handle_.has_value() && verbose_market_data_)) {
            log_handle_->logFixed(Common::LogLevel::DEBUG,
                                  [&](auto& out) {
                                      out.append("event=market_update_published client_id=")
                                              .append(client_id_)
                                              .append(" ticker_id=")
                                              .append(ticker_id);
                                  });
        }
    }

    /// Accept a venue sequence when the transport supplies one.
    auto publishSequencedMarketUpdate(std::size_t seq_num,
                                                                        const Exchange::MarketUpdate& update)
            -> void;

    [[nodiscard]] auto running() const noexcept -> bool {
        return running_.load(std::memory_order_acquire);
    }

    [[nodiscard]] auto clientId() const noexcept -> Common::ClientId {
        return client_id_;
    }

    [[nodiscard]] auto localReceiveSequence() const noexcept -> std::size_t {
        return local_receive_seq_num_;
    }

    [[nodiscard]] auto nextExpectedVenueSequence() const noexcept -> std::size_t {
        return next_expected_venue_seq_num_;
    }

  private:
    auto run() -> void;
    auto ensureLoggingStarted() -> void;
    bool logging_started_ = false;
    const Common::ClientId client_id_ = Common::ClientId_INVALID;
    Exchange::MarketUpdateLFQueue* market_updates_ = nullptr;
    std::atomic<bool> running_{false};
    bool started_ = false;
    std::function<void()> poll_handler_;
    void (*poll_fn_)(void*) = nullptr;
    void* poll_ctx_ = nullptr;
    std::size_t local_receive_seq_num_ = 0;
    std::size_t next_expected_venue_seq_num_ = 1;
    std::optional<Common::AsyncLogger::ProducerHandle> log_handle_;
    bool verbose_market_data_ = false;
    std::jthread worker_;
};

}  // namespace Trading
