#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <thread>
#include <utility>
#include <optional>

#include "common/async_logger.h"
#include "common/lf_queue.h"
#include "common/types.h"
#include "exchange/order_server/client_request.h"
#include "exchange/order_server/client_response.h"

namespace Trading {

/// Queue-facing participant-side order boundary.
///
/// Transport-specific code installs a request handler and calls
/// publishClientResponse() after decoding a venue response. Sequence numbers
/// retain the OrderGateway contract from the reference implementation.
class OrderGateway final {
  public:
    using RequestHandler =
            std::function<void(std::size_t, const Exchange::ClientRequest&)>;

    /// Transfer unbound handles; the owning logger must outlive this component.
    OrderGateway(Common::ClientId client_id,
                              Exchange::ClientRequestLFQueue* client_requests,
                              Exchange::ClientResponseLFQueue* client_responses,
                              std::optional<Common::AsyncLogger::ProducerHandle> log_handle = std::nullopt)
            : client_id_(client_id),
                outgoing_requests_(client_requests),
                incoming_responses_(client_responses), log_handle_(std::move(log_handle)) {}

    ~OrderGateway();

    OrderGateway(const OrderGateway&) = delete;
    OrderGateway& operator=(const OrderGateway&) = delete;
    OrderGateway(OrderGateway&&) = delete;
    OrderGateway& operator=(OrderGateway&&) = delete;

    auto start() -> void;
    auto stop() -> void;
    auto processPending() -> bool;

    auto publishClientResponse(std::size_t seq_num,
                                                        const Exchange::ClientResponse& response) -> void;

    void setRequestHandler(RequestHandler handler) {
        request_fn_ = nullptr;
        request_ctx_ = nullptr;
        request_handler_ = std::move(handler);
    }

    /// Low-overhead raw function pointer alternative to setRequestHandler().
    /// Receives a mutable reference to the queue slot exclusively owned by the
    /// gateway thread until processPending() advances the read index.
    void setRequestCallback(void (*fn)(void*, std::size_t, Exchange::ClientRequest&),
                            void* ctx) noexcept {
        request_handler_ = {};
        request_fn_ = fn;
        request_ctx_ = ctx;
    }

    // Optional transport work owned by the gateway thread. Install before start.
    void setPollHandler(std::function<void()> handler) {
        poll_fn_ = nullptr;
        poll_ctx_ = nullptr;
        poll_handler_ = std::move(handler);
    }

    /// Low-overhead raw function pointer alternative to setPollHandler().
    void setPollCallback(void (*fn)(void*), void* ctx) noexcept {
        poll_handler_ = {};
        poll_fn_ = fn;
        poll_ctx_ = ctx;
    }

    [[nodiscard]] auto running() const noexcept -> bool {
        return running_.load(std::memory_order_acquire);
    }

    [[nodiscard]] auto clientId() const noexcept -> Common::ClientId {
        return client_id_;
    }

    [[nodiscard]] auto nextOutgoingSequence() const noexcept -> std::size_t {
        return next_outgoing_seq_num_;
    }

    [[nodiscard]] auto nextExpectedResponseSequence() const noexcept
            -> std::size_t {
        return next_exp_seq_num_;
    }

  private:
    auto run() -> void;

    const Common::ClientId client_id_ = Common::ClientId_INVALID;
    Exchange::ClientRequestLFQueue* outgoing_requests_ = nullptr;
    Exchange::ClientResponseLFQueue* incoming_responses_ = nullptr;
    RequestHandler request_handler_;
    void (*request_fn_)(void*, std::size_t, Exchange::ClientRequest&) = nullptr;
    void* request_ctx_ = nullptr;
    std::function<void()> poll_handler_;
    void (*poll_fn_)(void*) = nullptr;
    void* poll_ctx_ = nullptr;
    std::atomic<bool> running_{false};
    std::jthread worker_;
    std::optional<Common::AsyncLogger::ProducerHandle> log_handle_;
    std::size_t next_outgoing_seq_num_ = 1;
    std::size_t next_exp_seq_num_ = 1;
};

}  // namespace Trading
