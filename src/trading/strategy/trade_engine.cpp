#include "trade_engine.h"

#include <algorithm>
#include <exception>
#include <sstream>
#include <stdexcept>
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

#include "common/macros.h"
#include "common/time_utils.h"

namespace Trading {

TradeEngine::TradeEngine(
        Common::ClientId client_id, RiskLimits risk_limits,
        Exchange::ClientRequestLFQueue* outgoing_requests,
        Exchange::ClientResponseLFQueue* incoming_responses,
        Exchange::MarketUpdateLFQueue* incoming_market_updates,
        JevDecisionLFQueue* incoming_jev_decisions,
        std::optional<Common::AsyncLogger::ProducerHandle> log_handle)
        : client_id_(client_id),
            position_keeper_(),
            risk_manager_(&position_keeper_, risk_limits),
            order_manager_(client_id_, this, &risk_manager_),
            outgoing_requests_(outgoing_requests),
            incoming_responses_(incoming_responses),
            incoming_market_updates_(incoming_market_updates),
            incoming_jev_decisions_(incoming_jev_decisions), log_handle_(std::move(log_handle)) {
    if (outgoing_requests_ == nullptr || incoming_responses_ == nullptr ||
            incoming_market_updates_ == nullptr || incoming_jev_decisions_ == nullptr) {
        throw std::invalid_argument("TradeEngine queues must not be null");
    }

    for (Common::TickerId ticker_id = 0;
              ticker_id < Common::ME_MAX_TICKERS; ++ticker_id) {
        ticker_order_books_[ticker_id] =
                std::make_unique<MarketOrderBook>(ticker_id);
    }
    next_jev_evaluation_at_ = std::chrono::steady_clock::now();
}

TradeEngine::TradeEngine(
        Exchange::ClientRequestLFQueue* outgoing_requests,
        Exchange::ClientResponseLFQueue* incoming_responses,
        Exchange::MarketUpdateLFQueue* incoming_market_updates,
        JevDecisionLFQueue* incoming_jev_decisions)
        : TradeEngine(0, defaultRiskLimits(), outgoing_requests, incoming_responses,
                                    incoming_market_updates, incoming_jev_decisions) {}

auto TradeEngine::defaultRiskLimits() -> RiskLimits {
    return RiskLimits{Common::Qty_INVALID, Common::Qty_INVALID, 0.0};
}

TradeEngine::~TradeEngine() {
    stop();
}

auto TradeEngine::start() -> void {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    worker_ = std::jthread([this] { run(); });
}

auto TradeEngine::stop() -> void {
    running_.store(false, std::memory_order_release);
    if (worker_.joinable()) {
        worker_.join();
    }
}

auto TradeEngine::run() -> void {
    if (log_handle_) {
        log_handle_->bindToCurrentThread();
        log_handle_->logFixed(Common::LogLevel::INFO, [this](auto& out) {
            out.append("event=component_started client_id=").append(client_id_);
        });
    }
    std::uint32_t idle_spins = 0;
    while (running()) {
        // Check queue fronts inline before entering out-of-line handlers so
        // empty spin iterations incur zero call-frame overhead.
        bool processed = false;
        if (UNLIKELY(incoming_responses_->getNextToRead() != nullptr)) {
            processed = processClientResponses() || processed;
        }
        if (UNLIKELY(incoming_market_updates_->getNextToRead() != nullptr)) {
            processed = processMarketUpdates() || processed;
        }
        if (UNLIKELY(incoming_jev_decisions_->getNextToRead() != nullptr)) {
            processed = processJevDecisions() || processed;
        }
        if (UNLIKELY(outgoing_jev_evaluations_ != nullptr)) {
            processed = scheduleJevEvaluation() || processed;
        }
        if (processed) {
            idle_spins = 0;
        } else if (idle_spins < 256U) {
            ++idle_spins;
        } else {
#if defined(__x86_64__) || defined(_M_X64)
            _mm_pause();
#endif
        }
    }
    if (log_handle_) {
        log_handle_->logFixed(Common::LogLevel::INFO, [this](auto& out) {
            out.append("event=component_stopped client_id=").append(client_id_);
        });
    }
}

auto TradeEngine::recordDecisionDrop(std::string_view event,
                                     const JevDecision& decision) -> void {
    if (!log_handle_) return;
    log_handle_->logFixed(Common::LogLevel::WARN, [&](auto& out) {
        out.append("event=").append(event)
                .append(" evaluation_id=").append(decision.evaluation_id_)
                .append(" ticker_id=").append(decision.ticker_id_);
    });
}

auto TradeEngine::processPending() -> bool {
    bool processed = false;
    processed = processClientResponses() || processed;
    processed = processMarketUpdates() || processed;
    processed = processJevDecisions() || processed;
    processed = scheduleJevEvaluation() || processed;
    return processed;
}

auto TradeEngine::processClientResponses() -> bool {
    bool processed = false;
    while (const auto* response = incoming_responses_->getNextToRead()) {
        if (log_handle_) {
            log_handle_->logFixed(Common::LogLevel::INFO,
                                  [&](auto& out) {
                                      out.append("event=client_response_consumed client_id=")
                                              .append(client_id_)
                                              .append(" ticker_id=")
                                              .append(response->ticker_id_);
                                  });
        }
        handleClientResponse(*response);
        incoming_responses_->updateReadIndex();
        processed = true;
    }
    return processed;
}

auto TradeEngine::processMarketUpdates() -> bool {
    bool processed = false;
    while (const auto* update = incoming_market_updates_->getNextToRead()) {
        const auto received_ns = UNLIKELY(measurement_ != nullptr) ? Common::nowSteadyNs() : 0;
        if (UNLIKELY(update->ticker_id_ >= ticker_order_books_.size())) {
            std::terminate();
        }

        auto& book = *ticker_order_books_[update->ticker_id_];
        if (UNLIKELY(log_handle_.has_value() &&
                     (verbose_market_data_ ||
                      update->type_ == Exchange::MarketUpdateType::DEPTH_SNAPSHOT))) {
            log_handle_->logFixed(Common::LogLevel::DEBUG,
                                  [&](auto& out) {
                                      out.append("event=market_update_consumed client_id=")
                                              .append(client_id_)
                                              .append(" ticker_id=")
                                              .append(update->ticker_id_);
                                  });
        }
        if (UNLIKELY(measurement_ != nullptr)) {
            latest_traces_[update->ticker_id_] = update->trace_;
            if (latest_traces_[update->ticker_id_].source_id) {
                latest_traces_[update->ticker_id_].t[3] = received_ns;
            }
        }
        {
            auto scope = UNLIKELY(profiler_ != nullptr) ? profiler_->collectMarket()
                                                        : CallgrindProfiler::Scope(false);
            book.onMarketUpdate(*update);
            handleMarketUpdate(*update, book);
        }
        incoming_market_updates_->updateReadIndex();
        processed = true;
    }
    return processed;
}

auto TradeEngine::processJevDecisions() -> bool {
    bool processed = false;
    while (const auto* decision = incoming_jev_decisions_->getNextToRead()) {
        if (log_handle_) {
            log_handle_->logFixed(Common::LogLevel::INFO,
                                  [&](auto& out) {
                                      out.append("event=decision_consumed client_id=")
                                              .append(client_id_)
                                              .append(" evaluation_id=")
                                              .append(decision->evaluation_id_);
                                  });
        }
        if (UNLIKELY(measurement_ != nullptr)) {
            decision_trace_ = decision->trace_;
        }
        {
            auto scope = UNLIKELY(profiler_ != nullptr) ? profiler_->collectDecision()
                                                        : CallgrindProfiler::Scope(false);
            handleJevDecision(*decision);
        }
        if (UNLIKELY(measurement_ != nullptr)) {
            decision_trace_ = {};
        }
        incoming_jev_decisions_->updateReadIndex();
        processed = true;
    }
    return processed;
}

auto TradeEngine::handleClientResponse(
        const Exchange::ClientResponse& response) -> void {
    if (UNLIKELY(response.ticker_id_ >= Common::ME_MAX_TICKERS)) {
        return;
    }
    if (response.type_ == Exchange::ClientResponseType::FILLED) {
        const auto expected_position =
                static_cast<std::int64_t>(
                        position_keeper_.getPositionInfo(response.ticker_id_).position_) +
                Common::sideToValue(response.side_) *
                        static_cast<std::int64_t>(response.exec_qty_);
        position_keeper_.onClientResponse(response);
        if (simex_constraints_) {
            const auto& position = position_keeper_.getPositionInfo(response.ticker_id_);
            if (UNLIKELY(position.position_ != expected_position ||
                         static_cast<std::uint64_t>(position.todayQty()) +
                                         position.yesterdayQty() !=
                                 static_cast<std::uint64_t>(std::abs(expected_position)))) {
                throw std::logic_error("Simex execution and participant position disagree");
            }
        }
    }
    order_manager_.onOrderUpdate(response);
    if (UNLIKELY(static_cast<bool>(onClientResponse))) {
        onClientResponse(response);
    }
}

auto TradeEngine::handleMarketUpdate(const Exchange::MarketUpdate& update,
                                                                          const MarketOrderBook& book) -> void {
    const auto ticker_id = update.ticker_id_;
    position_keeper_.updateBBO(ticker_id, book.getBBO());
    auto& fe = feature_engines_[ticker_id];
    fe.onMarketUpdate(book);
    if (UNLIKELY(!fe.features().valid_)) {
        latest_evaluation_ids_[ticker_id].store(0, std::memory_order_release);
    }
    if (UNLIKELY(static_cast<bool>(onMarketUpdate))) {
        onMarketUpdate(update, book);
    }
}

auto TradeEngine::handleJevDecision(const JevDecision& decision) -> void {
    if (UNLIKELY(single_order_venue_ && !venue_ready_.load(std::memory_order_acquire))) {
        recordDecisionDrop("decision_blocked_not_ready", decision);
        return;
    }
    if (UNLIKELY(decision.ticker_id_ >= latest_evaluation_ids_.size() ||
                 decision.evaluation_id_ == 0 ||
                 decision.evaluation_id_ !=
                         latest_evaluation_ids_[decision.ticker_id_].load(std::memory_order_acquire))) {
        if (log_handle_) {
            log_handle_->logFixed(Common::LogLevel::WARN,
                                  [&](auto& out) {
                                      out.append("event=stale_decision_dropped client_id=")
                                              .append(client_id_)
                                              .append(" evaluation_id=")
                                              .append(decision.evaluation_id_);
                                  });
        }
        recordDecisionDrop("decision_stale_drop", decision);
        return;
    }

    if (UNLIKELY(!feature_engines_[decision.ticker_id_].features().valid_)) {
        recordDecisionDrop("decision_blocked_no_features", decision);
        return;
    }

    if (single_order_venue_) {
        const auto buy_state =
                order_manager_.getOrder(decision.ticker_id_, Common::Side::BUY).order_state_;
        const auto sell_state =
                order_manager_.getOrder(decision.ticker_id_, Common::Side::SELL).order_state_;
        if (UNLIKELY((buy_state != OMOrderState::INVALID && buy_state != OMOrderState::DEAD) ||
                     (sell_state != OMOrderState::INVALID && sell_state != OMOrderState::DEAD))) {
            recordDecisionDrop("decision_blocked_order_working", decision);
            return;
        }
        if (UNLIKELY(decision.intent_ == JevIntent::OPEN &&
                     position_keeper_.getPositionInfo(decision.ticker_id_).position_ != 0)) {
            recordDecisionDrop("decision_blocked_position_open", decision);
            return;
        }
    }

    const auto& book = *ticker_order_books_[decision.ticker_id_];
    const auto* bbo = book.getBBO();
    if (decision.intent_ == JevIntent::OPEN) {
        const auto side = decision.bias_ == JevBias::LONG ? Common::Side::BUY
                                                                                                              : Common::Side::SELL;
        if (simex_constraints_) {
            const auto position = position_keeper_.getPositionInfo(decision.ticker_id_).position_;
            const auto& opposite = order_manager_.getOrder(decision.ticker_id_,
                    side == Common::Side::BUY ? Common::Side::SELL : Common::Side::BUY);
            const bool outstanding = opposite.order_state_ != OMOrderState::INVALID &&
                                     opposite.order_state_ != OMOrderState::DEAD &&
                                     opposite.offset_ == Common::OrderOffset::OPEN;
            if (UNLIKELY((position > 0 && side == Common::Side::SELL) ||
                         (position < 0 && side == Common::Side::BUY) || outstanding)) {
                if (log_handle_) log_handle_->log(Common::LogLevel::WARN, "event=opposite_open_blocked");
                recordDecisionDrop("decision_blocked_opposite_open", decision);
                if (UNLIKELY(static_cast<bool>(onJevDecision))) {
                    onJevDecision(decision);
                }
                return;
            }
        }
        // TODO(simex-counterparty): After observing replenishment and fills, decide
        // whether simex orders should keep crossing at the current best quote or
        // rest passively, and define their reprice/cancel lifetime. Keep the current
        // LIMIT behavior until that execution policy is agreed; Jev still owns intent.
        const auto price = side == Common::Side::BUY ? bbo->ask_price_
                                                                                                    : bbo->bid_price_;
        if (LIKELY(price != Common::Price_INVALID)) {
            order_manager_.moveOpenOrder(decision.ticker_id_, price, side,
                                                                      decision_order_quantity_);
        }
    } else if (decision.intent_ == JevIntent::CLOSE) {
        const auto& position = position_keeper_.getPositionInfo(decision.ticker_id_);
        if (position.position_ != 0) {
            const auto side = position.position_ > 0 ? Common::Side::SELL
                                                                                                : Common::Side::BUY;
            const auto price = side == Common::Side::BUY ? bbo->ask_price_
                                                                                                        : bbo->bid_price_;
            if (LIKELY(price != Common::Price_INVALID)) {
                order_manager_.moveCloseOrder(decision.ticker_id_, price, side,
                                                                            decision_order_quantity_);
            }
        }
    }
    if (UNLIKELY(static_cast<bool>(onJevDecision))) {
        onJevDecision(decision);
    }
}

auto TradeEngine::registerEvaluation(Common::TickerId ticker_id,
                                                                          std::uint64_t evaluation_id) -> void {
    if (ticker_id >= latest_evaluation_ids_.size() || evaluation_id == 0) {
        throw std::invalid_argument("Invalid Jev evaluation registration");
    }
    latest_evaluation_ids_[ticker_id].store(evaluation_id, std::memory_order_release);
}

auto TradeEngine::attachJevEvaluationQueue(
        JevEvaluationStateLFQueue* evaluations,
        std::chrono::milliseconds interval, Common::TickerId ticker_id) -> void {
    if (evaluations == nullptr || interval.count() < 0 ||
            ticker_id >= ticker_order_books_.size()) {
        throw std::invalid_argument("Invalid Jev evaluation queue configuration");
    }
    outgoing_jev_evaluations_ = evaluations;
    jev_evaluation_interval_ = interval;
    jev_ticker_id_ = ticker_id;
    next_jev_evaluation_at_ = std::chrono::steady_clock::now();
}

auto TradeEngine::readVenueSnapshot(AccountState& account,
                                    double& multiplier) const noexcept -> void {
    for (;;) {
        const auto seq1 = venue_seq_.load(std::memory_order_acquire);
        if (UNLIKELY((seq1 & 1U) != 0U)) {
#if defined(__x86_64__) || defined(_M_X64)
            _mm_pause();
#endif
            continue;
        }
        account.available_margin_ = venue_available_margin_.load(std::memory_order_relaxed);
        account.used_margin_ = venue_used_margin_.load(std::memory_order_relaxed);
        account.equity_ = venue_equity_.load(std::memory_order_relaxed);
        multiplier = venue_multiplier_.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (LIKELY(venue_seq_.load(std::memory_order_relaxed) == seq1)) {
            return;
        }
    }
}

auto TradeEngine::scheduleJevEvaluation() -> bool {
    if (single_order_venue_ && !venue_ready_.load(std::memory_order_acquire)) {
        return false;
    }
    if (outgoing_jev_evaluations_ == nullptr ||
            !feature_engines_[jev_ticker_id_].features().valid_) {
        return false;
    }

    std::uint64_t now_ns = 0;
    std::chrono::steady_clock::time_point now{};
    const bool check_interval = jev_evaluation_interval_.count() > 0;
    if (check_interval) {
        now = std::chrono::steady_clock::now();
        if (now < next_jev_evaluation_at_) {
            return false;
        }
        if (UNLIKELY(measurement_ != nullptr)) {
            now_ns = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                            now.time_since_epoch())
                            .count());
        }
    } else if (UNLIKELY(measurement_ != nullptr)) {
        now_ns = Common::nowSteadyNs();
    }

    auto* slot = outgoing_jev_evaluations_->tryGetNextToWriteTo();
    if (UNLIKELY(slot == nullptr)) {
        std::terminate();
    }
    const auto evaluation_id = next_evaluation_id_++;
    buildJevEvaluationStateInto(*slot, jev_ticker_id_, evaluation_id, now_ns);
    latest_evaluation_ids_[jev_ticker_id_].store(evaluation_id, std::memory_order_release);
    outgoing_jev_evaluations_->updateWriteIndex();
    if (log_handle_) {
        log_handle_->logFixed(Common::LogLevel::INFO,
                              [&](auto& out) {
                                  out.append("event=evaluation_enqueued client_id=")
                                          .append(client_id_)
                                          .append(" evaluation_id=")
                                          .append(evaluation_id)
                                          .append(" ticker_id=")
                                          .append(jev_ticker_id_);
                              });
    }
    if (check_interval) {
        next_jev_evaluation_at_ = now + jev_evaluation_interval_;
    }
    return true;
}

auto TradeEngine::buildJevEvaluationStateInto(
        JevEvaluationState& state, Common::TickerId ticker_id,
        std::uint64_t evaluation_id, std::uint64_t now_ns) const -> void {
    const auto& features = feature_engines_[ticker_id].features();
    if (UNLIKELY(!features.valid_)) {
        throw std::logic_error("Cannot build Jev evaluation state without valid market features");
    }

    double pnl_factor = 1.0;
    if (single_order_venue_) {
        double multiplier = 1.0;
        readVenueSnapshot(state.account_, multiplier);
        state.price_scale_ = 100000000.0;
        state.pnl_before_fees_ = true;
        pnl_factor = multiplier / 100000000.0;
    } else {
        state.price_scale_ = 1.0;
        state.pnl_before_fees_ = false;
        state.account_ = account_state_;
    }
    state.evaluation_id_ = evaluation_id;
    state.ticker_id_ = ticker_id;
    if (UNLIKELY(measurement_ != nullptr)) {
        if (measurement_->isWithinAdmissionWindow(now_ns)) {
            state.trace_ = latest_traces_[ticker_id];
            state.trace_.evaluation_id = evaluation_id;
        } else {
            state.trace_ = {};
        }
    } else if (UNLIKELY(state.trace_.source_id != 0 || state.trace_.evaluation_id != 0)) {
        state.trace_ = {};
    }
    state.depth_snapshot_ = *ticker_order_books_[ticker_id]->getDepthSnapshot();
    state.market_features_ = features;

    const auto& position = position_keeper_.getPositionInfo(ticker_id);
    state.position_.net_position_ = position.position_;
    state.position_.today_qty_ = position.todayQty();
    state.position_.yesterday_qty_ = position.yesterdayQty();
    state.position_.average_entry_price_ = position.averageEntryPrice();
    state.position_.realized_pnl_ = position.realized_pnl_ * pnl_factor;
    state.position_.unrealized_pnl_ = position.unrealized_pnl_ * pnl_factor;

    const auto& bid_order = order_manager_.getOrder(ticker_id, Common::Side::BUY);
    const auto& ask_order = order_manager_.getOrder(ticker_id, Common::Side::SELL);
    const auto fillWorkingOrder = [](WorkingOrderState& dst, const OMOrder& order) noexcept {
        dst.order_id_ = order.order_id_;
        dst.price_ = order.price_;
        dst.qty_ = order.qty_;
        dst.side_ = order.side_;
        dst.order_type_ = order.order_type_;
        dst.offset_ = order.offset_;
        dst.state_ = order.order_state_;
    };
    fillWorkingOrder(state.working_orders_[0], bid_order);
    fillWorkingOrder(state.working_orders_[1], ask_order);
    const auto& limits = risk_manager_.limits();
    state.risk_.max_order_size_ = limits.max_order_size_;
    state.risk_.max_position_ = limits.max_position_;
    state.risk_.max_loss_ = limits.max_loss_;
}

auto TradeEngine::buildJevEvaluationState(
        Common::TickerId ticker_id, std::uint64_t evaluation_id) const
        -> JevEvaluationState {
    if (ticker_id >= ticker_order_books_.size() || evaluation_id == 0) {
        throw std::invalid_argument("Invalid Jev evaluation state request");
    }
    JevEvaluationState state;
    const auto now_ns = UNLIKELY(measurement_ != nullptr) ? Common::nowSteadyNs() : 0;
    buildJevEvaluationStateInto(state, ticker_id, evaluation_id, now_ns);
    return state;
}

auto TradeEngine::finalizeOutgoingRequest(Exchange::ClientRequest* slot) -> void {
    if (UNLIKELY(measurement_ != nullptr)) {
        // Copy decision_trace_ before capturing t[4] so the 80-byte trace copy
        // does not inflate the measured engine->gateway handoff (t[5] - t[4]).
        if (slot->type_ == Exchange::ClientRequestType::NEW && decision_trace_.source_id != 0) {
            slot->trace_ = decision_trace_;
            const auto now = Common::nowSteadyNs();
            if (LIKELY(measurement_->isWithinCollectionWindow(now))) {
                slot->trace_.t[4] = now;
            } else {
                slot->trace_ = {};
            }
        } else {
            slot->trace_ = {};
            if (slot->type_ == Exchange::ClientRequestType::CANCEL) {
                const auto now = Common::nowSteadyNs();
                if (measurement_->isWithinAdmissionWindow(now)) {
                    slot->trace_.t[4] = now;
                }
            }
        }
    } else if (UNLIKELY(slot->trace_.source_id != 0 || slot->trace_.t[4] != 0)) {
        slot->trace_ = {};
    }
    const auto ticker_id = slot->ticker_id_;
    outgoing_requests_->updateWriteIndex();
    if (log_handle_) {
        log_handle_->logFixed(Common::LogLevel::INFO,
                              [&](auto& out) {
                                  out.append("event=client_request_enqueued client_id=")
                                          .append(client_id_)
                                          .append(" ticker_id=")
                                          .append(ticker_id);
                              });
    }
}

auto TradeEngine::sendClientRequest(const Exchange::ClientRequest& request)
        -> void {
    auto* slot = outgoing_requests_->tryGetNextToWriteTo();
    if (UNLIKELY(slot == nullptr)) {
        std::terminate();
    }
    slot->order_id_ = request.order_id_;
    slot->price_ = request.price_;
    slot->client_id_ = request.client_id_;
    slot->ticker_id_ = request.ticker_id_;
    slot->qty_ = request.qty_;
    slot->type_ = request.type_;
    slot->side_ = request.side_;
    slot->order_type_ = request.order_type_;
    slot->offset_ = request.offset_;
    finalizeOutgoingRequest(slot);
}

auto TradeEngine::sendOrderRequest(Exchange::ClientRequestType type,
                                   Common::ClientId client_id,
                                   Common::TickerId ticker_id,
                                   Common::OrderId order_id,
                                   Common::Side side,
                                   Common::Price price,
                                   Common::Qty qty,
                                   Common::OrderType order_type,
                                   Common::OrderOffset offset) -> void {
    auto* slot = outgoing_requests_->tryGetNextToWriteTo();
    if (UNLIKELY(slot == nullptr)) {
        std::terminate();
    }
    slot->order_id_ = order_id;
    slot->price_ = price;
    slot->client_id_ = client_id;
    slot->ticker_id_ = ticker_id;
    slot->qty_ = qty;
    slot->type_ = type;
    slot->side_ = side;
    slot->order_type_ = order_type;
    slot->offset_ = offset;
    finalizeOutgoingRequest(slot);
}

}  // namespace Trading
