#pragma once

#include <chrono>
#include <cstdint>
#if defined(__linux__) && (defined(__x86_64__) || defined(_M_X64))
#include <cerrno>
#include <cpuid.h>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>
#include <utility>
#include <x86intrin.h>
#endif

#include "common/macros.h"

namespace Common {

#if defined(__linux__) && (defined(__x86_64__) || defined(_M_X64))
namespace detail {

__extension__ using uint128_t = unsigned __int128;

[[nodiscard]] inline auto clockMonotonicNs() noexcept -> std::uint64_t {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL +
           static_cast<std::uint64_t>(ts.tv_nsec);
}

[[nodiscard]] inline auto readTscOrdered() noexcept -> std::uint64_t {
    // LFENCE serializes all prior loads/instructions before RDTSC so boundary
    // timestamps cannot be hoisted ahead of queue loads or measured work.
    _mm_lfence();
    return __rdtsc();
}

[[nodiscard]] inline auto isLinuxClocksourceTsc() noexcept -> bool {
    const int fd = ::open(
            "/sys/devices/system/clocksource/clocksource0/current_clocksource",
            O_RDONLY);
    if (fd < 0) return false;
    char buf[32]{};
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0) return false;
    std::size_t len = static_cast<std::size_t>(n);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' ')) {
        --len;
    }
    return len == 3 && std::memcmp(buf, "tsc", 3) == 0;
}

inline auto sleepUninterrupted(long ns) noexcept -> void {
    struct timespec req{0, ns};
    struct timespec rem{};
    while (::nanosleep(&req, &rem) == -1 && errno == EINTR) {
        req = rem;
    }
}

// Calibrated invariant-TSC monotonic clock anchored to CLOCK_MONOTONIC.
// Falls back to std::chrono::steady_clock when invariant TSC or the Linux
// tsc clocksource is unavailable.
struct TscClock {
    std::uint64_t base_tsc = 0;
    std::uint64_t base_ns = 0;
    std::uint64_t mult = 0;  // Fixed-point (ns / tick) * 2^32.
    bool enabled = false;

    TscClock() noexcept {
        const unsigned int max_ext = __get_cpuid_max(0x80000000U, nullptr);
        if (max_ext < 0x80000007U) return;
        unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
        __get_cpuid(0x80000007U, &eax, &ebx, &ecx, &edx);
        if ((edx & (1U << 8)) == 0U) return;  // Invariant TSC required.

        if (!isLinuxClocksourceTsc()) return;

        auto samplePair = []() noexcept {
            std::uint64_t best_gap = ~std::uint64_t{0};
            std::uint64_t best_tsc = 0;
            std::uint64_t best_ns = 0;
            for (int i = 0; i < 8; ++i) {
                const auto t0 = readTscOrdered();
                const auto ns = clockMonotonicNs();
                const auto t1 = readTscOrdered();
                const auto gap = t1 - t0;
                if (gap < best_gap) {
                    best_gap = gap;
                    best_tsc = t0 + (gap >> 1);
                    best_ns = ns;
                }
            }
            return std::pair<std::uint64_t, std::uint64_t>{best_tsc, best_ns};
        };

        const auto [tsc0, ns0] = samplePair();
        sleepUninterrupted(5000000);  // 5 ms calibration window.
        const auto [tsc1, ns1] = samplePair();
        if (tsc1 <= tsc0 || ns1 <= ns0) return;

        const std::uint64_t dt_tsc = tsc1 - tsc0;
        const std::uint64_t dt_ns = ns1 - ns0;
        const double ghz = static_cast<double>(dt_tsc) / static_cast<double>(dt_ns);
        if (ghz < 0.1 || ghz > 20.0) return;

        const auto scaled = (static_cast<uint128_t>(dt_ns) << 32) / dt_tsc;
        if (scaled == 0 || scaled > static_cast<uint128_t>(~std::uint64_t{0})) return;

        base_tsc = tsc0;
        base_ns = ns0;
        mult = static_cast<std::uint64_t>(scaled);
        enabled = true;
    }

    [[nodiscard]] auto nowNs() const noexcept -> std::uint64_t {
        const auto tsc = readTscOrdered();
        if (UNLIKELY(tsc < base_tsc)) return base_ns;
        const auto delta = tsc - base_tsc;
        return base_ns +
               static_cast<std::uint64_t>((static_cast<uint128_t>(delta) * mult) >> 32);
    }
};

inline const TscClock kTscClock{};

}  // namespace detail
#endif

/// Name of the active monotonic clock backend recorded in capture metadata.
[[nodiscard]] inline auto steadyClockName() noexcept -> const char* {
#if defined(__linux__) && (defined(__x86_64__) || defined(_M_X64))
    if (detail::kTscClock.enabled) {
        return "calibrated_tsc_nanoseconds";
    }
#endif
    return "steady_clock_nanoseconds";
}

/// Monotonic nanosecond timestamp source for latency measurement.
///
/// Uses a serialized, calibrated invariant-TSC clock anchored to CLOCK_MONOTONIC
/// on Linux x86-64 hosts whose active kernel clocksource is `tsc`, and falls back
/// to std::chrono::steady_clock elsewhere. Never uses a wall clock.
[[nodiscard]] inline auto nowSteadyNs() noexcept -> std::uint64_t {
#if defined(__linux__) && (defined(__x86_64__) || defined(_M_X64))
    if (LIKELY(detail::kTscClock.enabled)) {
        return detail::kTscClock.nowNs();
    }
#endif
    return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
}

}  // namespace Common
