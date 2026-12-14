#include "order_gateway.h"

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

OrderGateway::~OrderGateway() {
    stop();
}

auto OrderGateway::start() -> void {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true,
                                                                                std::memory_order_acq_rel)) {
        return;
    }
    try {
        worker_ = std::jthread([this] { run(); });
    } catch (...) {
        running_.store(false, std::memory_order_release);
        throw;
    }
}

auto OrderGateway::stop() -> void {
    running_.store(false, std::memory_order_release);
    if (worker_.joinable()) {
        worker_.join();
    }
}

auto OrderGateway::run() -> void {
    if (log_handle_) {
        log_handle_->bindToCurrentThread();
        log_handle_->logFixed(Common::LogLevel::INFO, [this](auto& out) {
            out.append("event=component_started client_id=").append(client_id_);
        });
    }
    std::uint32_t idle_spins = 0;
    while (running()) {
        // Keep venue callback polling before outgoing request dispatch so fills
        // and venue state updates are observed before submitting new orders.
        const auto resp_before = next_exp_seq_num_;
        if (LIKELY(poll_fn_ != nullptr)) {
            poll_fn_(poll_ctx_);
        } else if (poll_handler_) {
            poll_handler_();
        }
        const bool sent =
                UNLIKELY(outgoing_requests_ != nullptr &&
                         outgoing_requests_->getNextToReadMutable() != nullptr) &&
                processPending();
        if (sent || next_exp_seq_num_ != resp_before) {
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

auto OrderGateway::processPending() -> bool {
    if (UNLIKELY(outgoing_requests_ == nullptr)) {
        throw std::logic_error("OrderGateway request queue is null");
    }

    bool processed = false;
    while (auto* request = outgoing_requests_->getNextToReadMutable()) {
        const bool traced = UNLIKELY(request->trace_.t[4] != 0);
        if (traced) {
            request->trace_.t[5] = Common::nowSteadyNs();
        }
        const auto sequence = next_outgoing_seq_num_++;
        if (LIKELY(request_fn_ != nullptr)) {
            if (traced) {
                request->trace_.t[6] = Common::nowSteadyNs();
            }
            request_fn_(request_ctx_, sequence, *request);
        } else if (request_handler_) {
            if (traced) {
                request->trace_.t[6] = Common::nowSteadyNs();
            }
            request_handler_(sequence, *request);
        }
        outgoing_requests_->updateReadIndex();
        if (log_handle_) {
            log_handle_->logFixed(Common::LogLevel::INFO,
                                  [&](auto& out) {
                                      out.append("event=client_request_consumed client_id=")
                                              .append(client_id_)
                                              .append(" sequence=")
                                              .append(sequence);
                                  });
        }
        processed = true;
    }
    return processed;
}

auto OrderGateway::publishClientResponse(
        std::size_t seq_num, const Exchange::ClientResponse& response) -> void {
    if (incoming_responses_ == nullptr) {
        throw std::logic_error("OrderGateway response queue is null");
    }
    if (response.client_id_ != client_id_) {
        throw std::logic_error("OrderGateway response client id mismatch");
    }
    if (seq_num != next_exp_seq_num_) {
        if (log_handle_) {
            log_handle_->logFixed(Common::LogLevel::ERROR,
                                  [&](auto& out) {
                                      out.append("event=response_sequence_gap client_id=")
                                              .append(client_id_)
                                              .append(" expected=")
                                              .append(next_exp_seq_num_)
                                              .append(" actual=")
                                              .append(seq_num);
                                  });
        }
        throw std::logic_error("OrderGateway response sequence gap");
    }

    auto* slot = incoming_responses_->tryGetNextToWriteTo();
    if (slot == nullptr) {
        std::terminate();
    }
    *slot = response;
    incoming_responses_->updateWriteIndex();
    ++next_exp_seq_num_;
    if (log_handle_) {
        log_handle_->logFixed(Common::LogLevel::INFO,
                              [&](auto& out) {
                                  out.append("event=client_response_published client_id=")
                                          .append(client_id_)
                                          .append(" sequence=")
                                          .append(seq_num);
                              });
    }
}

}  // namespace Trading
