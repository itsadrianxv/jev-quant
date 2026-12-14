#pragma once
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

namespace Trading {
// Cross-worker control only. Books, orders, and input queues remain worker-owned.
struct SimNowControl {
    static constexpr std::size_t kCacheLineBytes = 64;

    // Hot lifecycle flags isolated from mutexes and market-readiness flags.
    alignas(kCacheLineBytes) std::atomic<bool> active{false};
    std::atomic<bool> fatal{false};
    std::atomic<bool> stopping{false};
    std::atomic<bool> overflow{false};
    std::atomic<bool> disconnected{false};

    // Lock-free steady-state market readiness shared between MarketDataConsumer and OrderGateway.
    alignas(kCacheLineBytes) std::atomic<bool> market_subscribed{false};
    std::atomic<bool> market_quote_valid{false};
    // Published once on trader login (YYYYMMDD as decimal uint32, 0 while unset).
    std::atomic<std::uint32_t> trading_day_yyyymmdd{0};

    // Cold control state (startup, shutdown, failure, and rare trading-day transitions).
    alignas(kCacheLineBytes) mutable std::mutex mutex;
    std::condition_variable changed;
    std::string error;
    bool stop_done = false;  // Protected by mutex.
    std::mutex market_state_mutex;
    struct MarketState {
        std::string trading_day, market_day;
    } market_state;

    void signalFailure(const std::string& reason);
};
}  // namespace Trading
