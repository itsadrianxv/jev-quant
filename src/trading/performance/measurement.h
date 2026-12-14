#pragma once
#include <atomic>
#include <cstddef>
#include <string>
#include <vector>
#include "common/macros.h"
#include "common/performance_trace.h"
#include "common/time_utils.h"
#include "exchange/order_server/client_request.h"

namespace Trading {
// One run, armed once by main after venue readiness. Source IDs belong to the
// CTP market callback; sample storage belongs exclusively to the gateway worker.
// Read/export only after both workers have joined.
class Measurement final {
public:
    struct Sample {
        Common::PerformanceTrace trace;
        Common::OrderId order_id;
        Common::TickerId ticker_id;
        Exchange::ClientRequestType type;
        Common::OrderOffset offset;
    };
    Measurement(std::size_t capacity, std::uint64_t window_ns,
                std::uint64_t grace_ns);
    void startCapture(std::uint64_t now = Common::nowSteadyNs());
    void stopCapture(std::uint64_t now = Common::nowSteadyNs()) noexcept {
        end_.store(now, std::memory_order_release);
    }

    // Check whether the timestamp falls within the new-sample window and before any explicit stop.
    [[nodiscard]] bool isWithinAdmissionWindow(std::uint64_t now) const noexcept {
        const auto start = start_.load(std::memory_order_acquire);
        const auto end = end_.load(std::memory_order_acquire);
        return start && (!end || now < end) && now >= start && now - start < window_ns_;
    }

    // Check whether the timestamp falls within the capture window plus grace period and before any explicit stop.
    [[nodiscard]] bool isWithinCollectionWindow(std::uint64_t now) const noexcept {
        const auto start = start_.load(std::memory_order_acquire);
        const auto end = end_.load(std::memory_order_acquire);
        return start && (!end || now < end) && now >= start && now - start < window_plus_grace_ns_;
    }

    // Assign t1 and a source ID to an admitted market event, or return an empty trace.
    [[nodiscard]] Common::PerformanceTrace createTrace(std::uint64_t now) noexcept {
        Common::PerformanceTrace trace{};
        if (LIKELY(isWithinAdmissionWindow(now))) {
            trace.t[0] = now;
            trace.source_id = ++next_source_;
        }
        return trace;
    }

    // Validate and store a successful submission's trace, counting overflow when storage is full.
    void recordTrace(const Exchange::ClientRequest& request,
                     const Common::PerformanceTrace& trace,
                     int result) noexcept {
        if (UNLIKELY(result != 0 || !isWithinCollectionWindow(trace.t[7]))) return;
        const bool cancel = request.type_ == Exchange::ClientRequestType::CANCEL;
        if (UNLIKELY(!cancel &&
                     (request.type_ != Exchange::ClientRequestType::NEW ||
                      !trace.source_id || !trace.evaluation_id ||
                      !isWithinAdmissionWindow(trace.t[0])))) {
            return;
        }
        const std::size_t first = cancel ? 4 : 0;
        if (UNLIKELY(cancel && !isWithinAdmissionWindow(trace.t[4]))) return;
        for (std::size_t i = first; i < 8; ++i) {
            if (UNLIKELY(!trace.t[i] || (i > first && trace.t[i] < trace.t[i - 1]))) return;
        }
        if (UNLIKELY(size_ == samples_.size())) {
            ++overflow_;
            return;
        }
        samples_[size_++] = {trace, request.order_id_, request.ticker_id_,
                             request.type_, request.offset_};
    }

    void recordTrace(const Exchange::ClientRequest& request, int result) noexcept {
        recordTrace(request, request.trace_, result);
    }
    void exportTrace(const std::string& directory, bool healthy,
               std::uint64_t provider_failures) const;
    std::size_t size() const noexcept { return size_; }
    std::size_t overflow() const noexcept { return overflow_; }
    const Sample& sample(std::size_t i) const { return samples_.at(i); }
private:
    static constexpr std::size_t kCacheLineBytes = 64;

    // Read-mostly capture bounds shared across MD, TradeEngine, and OrderGateway threads.
    alignas(kCacheLineBytes) const std::uint64_t window_ns_;
    const std::uint64_t grace_ns_;
    const std::uint64_t window_plus_grace_ns_;
    std::atomic<std::uint64_t> start_{0};
    std::atomic<std::uint64_t> end_{0};

    // Exclusive to the CTP market-data callback thread (avoids false sharing with gateway writes).
    alignas(kCacheLineBytes) std::uint64_t next_source_ = 0;

    // Exclusive to the OrderGateway worker thread during capture.
    alignas(kCacheLineBytes) std::vector<Sample> samples_;
    std::size_t size_ = 0;
    std::size_t overflow_ = 0;
};
}
