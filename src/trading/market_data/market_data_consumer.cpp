#include "market_data_consumer.h"

#include <exception>
#include <stdexcept>
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

#include "common/macros.h"
#include "common/time_utils.h"

namespace Trading {

namespace {
constexpr std::uint32_t kHotSpinLimit = 256;
constexpr std::uint32_t kSpinBeforeYield = 8192;
}

MarketDataConsumer::~MarketDataConsumer() { stop(); }

auto MarketDataConsumer::start() -> void {
    if (running()) return;
    if (started_) throw std::logic_error("MarketDataConsumer cannot be restarted");
    running_.store(true, std::memory_order_release);
    try {
        worker_ = std::jthread([this] { run(); });
        started_ = true;
    } catch (...) {
        running_.store(false, std::memory_order_release);
        throw;
    }
}

auto MarketDataConsumer::stop() noexcept -> void {
    running_.store(false, std::memory_order_release);
    if (worker_.joinable()) worker_.join();
}

auto MarketDataConsumer::setPollHandler(std::function<void()> handler) -> void {
    if (running()) throw std::logic_error("Cannot replace a running market poll handler");
    poll_fn_ = nullptr;
    poll_ctx_ = nullptr;
    poll_handler_ = std::move(handler);
}

auto MarketDataConsumer::setPollCallback(void (*fn)(void*), void* ctx) -> void {
    if (running()) throw std::logic_error("Cannot replace a running market poll handler");
    poll_handler_ = {};
    poll_fn_ = fn;
    poll_ctx_ = ctx;
}

auto MarketDataConsumer::run() -> void {
    ensureLoggingStarted();
    std::uint32_t idle_spins = 0;
    while (running()) {
        const auto seq_before = local_receive_seq_num_;
        if (LIKELY(poll_fn_ != nullptr)) {
            poll_fn_(poll_ctx_);
        } else if (poll_handler_) {
            poll_handler_();
        }
        if (local_receive_seq_num_ != seq_before) {
            idle_spins = 0;
        } else if (idle_spins < kHotSpinLimit) {
            ++idle_spins;
        } else if (idle_spins < kSpinBeforeYield) {
#if defined(__x86_64__) || defined(_M_X64)
            _mm_pause();
#endif
            ++idle_spins;
        } else {
            std::this_thread::yield();
        }
    }
    if (log_handle_) {
        log_handle_->logFixed(Common::LogLevel::INFO, [this](auto& out) {
            out.append("event=component_stopped client_id=").append(client_id_);
        });
    }
}

// start() runs on the lifecycle owner; logging binds on the worker or synchronous publisher.
auto MarketDataConsumer::ensureLoggingStarted() -> void {
    if (log_handle_ && !logging_started_) {
        log_handle_->bindToCurrentThread();
        log_handle_->logFixed(Common::LogLevel::INFO, [this](auto& out) {
            out.append("event=component_started client_id=").append(client_id_);
        });
        logging_started_ = true;
    }
}

auto MarketDataConsumer::publishMarketUpdate(
        const Exchange::MarketUpdate& update) -> void {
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
    *slot = update;
    if (UNLIKELY(slot->trace_.source_id != 0)) {
        slot->trace_.t[2] = Common::nowSteadyNs();
    }
    market_updates_->updateWriteIndex();
    ++local_receive_seq_num_;
    if (UNLIKELY(log_handle_.has_value() && verbose_market_data_)) {
        log_handle_->logFixed(Common::LogLevel::DEBUG,
                              [&](auto& out) {
                                  out.append("event=market_update_published client_id=")
                                          .append(client_id_)
                                          .append(" ticker_id=")
                                          .append(update.ticker_id_);
                              });
    }
}

auto MarketDataConsumer::publishSequencedMarketUpdate(
        std::size_t seq_num, const Exchange::MarketUpdate& update) -> void {
    ensureLoggingStarted();
    if (seq_num != next_expected_venue_seq_num_) {
        if (log_handle_) {
            log_handle_->logFixed(Common::LogLevel::ERROR,
                                  [&](auto& out) {
                                      out.append("event=market_sequence_gap client_id=")
                                              .append(client_id_)
                                              .append(" expected=")
                                              .append(next_expected_venue_seq_num_)
                                              .append(" actual=")
                                              .append(seq_num);
                                  });
        }
        throw std::logic_error("MarketDataConsumer venue sequence gap");
    }
    ++next_expected_venue_seq_num_;
    publishMarketUpdate(update);
}

}  // namespace Trading
