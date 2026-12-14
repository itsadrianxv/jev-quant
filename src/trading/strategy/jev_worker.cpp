#include "jev_worker.h"

#include <exception>
#include <stdexcept>
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

#include "common/macros.h"
#include "common/time_utils.h"

namespace Trading {

namespace {
constexpr std::uint32_t kSpinBeforeYield = 1024;
}

JevWorker::~JevWorker() {
    stop();
}

auto JevWorker::start() -> void {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true,
                                                                                std::memory_order_acq_rel)) {
        return;
    }
    worker_ = std::jthread([this] { run(); });
}

auto JevWorker::stop() -> void {
    running_.store(false, std::memory_order_release);
    if (worker_.joinable()) {
        worker_.join();
    }
}

auto JevWorker::run() -> void {
    if (log_handle_) {
        log_handle_->bindToCurrentThread();
        log_handle_->log(Common::LogLevel::INFO, "event=component_started");
    }
    std::uint32_t idle_spins = 0;
    while (running()) {
        if (processPending()) {
            idle_spins = 0;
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
        log_handle_->log(Common::LogLevel::INFO, "event=component_stopped");
    }
}

auto JevWorker::processPending() -> bool {
    if (UNLIKELY(incoming_states_ == nullptr || outgoing_decisions_ == nullptr ||
                 provider_ == nullptr)) {
        throw std::logic_error("JevWorker dependencies must not be null");
    }

    const JevEvaluationState* newest = nullptr;
    JevEvaluationState latest;
    std::size_t drained = 0;
    while (const auto* state = incoming_states_->getNextToRead()) {
        ++drained;
        // Producer only advances write_idx_, so size() > 1 guarantees another newer
        // element is already published behind this slot; skip copying stale states.
        if (incoming_states_->size() > 1) {
            incoming_states_->updateReadIndex();
            continue;
        }
        latest = *state;
        newest = &latest;
        incoming_states_->updateReadIndex();
    }
    if (newest == nullptr) return false;
    if (evaluation_filter_ && !evaluation_filter_(*newest)) return true;
    if (log_handle_) {
        log_handle_->logFixed(Common::LogLevel::INFO, [&](auto& out) {
            out.append("event=evaluation_batch_drained count=")
                    .append(drained)
                    .append(" latest_evaluation_id=")
                    .append(newest->evaluation_id_);
        });
    }

    try {
        auto decision = provider_->evaluate(*newest);
        if (decision.evaluation_id_ == 0) {
            decision.evaluation_id_ = newest->evaluation_id_;
        }
        if (decision.ticker_id_ == Common::TickerId_INVALID) {
            decision.ticker_id_ = newest->ticker_id_;
        }

        auto* slot = outgoing_decisions_->tryGetNextToWriteTo();
        if (UNLIKELY(slot == nullptr)) {
            std::terminate();
        }
        *slot = decision;
        // Correlation comes from the selected input, never from provider output.
        slot->trace_ = decision.evaluation_id_ == newest->evaluation_id_ &&
                       decision.ticker_id_ == newest->ticker_id_ ? newest->trace_ : Common::PerformanceTrace{};
        outgoing_decisions_->updateWriteIndex();
        if (log_handle_) {
            log_handle_->logFixed(Common::LogLevel::INFO, [&](auto& out) {
                out.append("event=decision_enqueued evaluation_id=")
                        .append(decision.evaluation_id_);
            });
        }
    } catch (const std::exception&) {
        failure_count_.fetch_add(1, std::memory_order_acq_rel);
        if (log_handle_) {
            log_handle_->log(Common::LogLevel::ERROR, "event=provider_failure");
        }
    }
    return true;
}

}  // namespace Trading
