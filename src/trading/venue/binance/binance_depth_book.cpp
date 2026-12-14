#include "trading/venue/binance/binance_depth_book.h"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>

#include "common/macros.h"

namespace Trading {
namespace {

/// Exact powers of 10 representable with zero rounding error in IEEE-754 double.
inline constexpr double kExactPow10[] = {
        1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
        1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
        1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22,
};

[[gnu::noinline, gnu::cold]] auto parseDecimalSlow(const std::string& s) -> double {
    double value = 0.0;
    const char* p = s.data();
    const char* end = p + s.size();
    const auto res = std::from_chars(p, end, value);
    if (UNLIKELY(res.ec != std::errc{} || res.ptr != end)) {
        value = std::stod(s);
    }
    if (UNLIKELY(!std::isfinite(value))) {
        throw std::invalid_argument("Non-finite Binance decimal value: " + s);
    }
    return value;
}

/// Fast IEEE-754 bit-exact decimal parser for Binance price/qty strings.
/// Split into integer and fractional loops to eliminate inner-loop branches and
/// keep the slow fallback outlined in .text.cold so the hot path inlines.
inline auto parseDecimal(const std::string& s) -> double {
    const std::size_t len = s.size();
    if (UNLIKELY(len == 0 || len > 16)) {
        return parseDecimalSlow(s);
    }
    const char* cur = s.data();
    const char* const end = cur + len;
    std::uint64_t mantissa = 0;

    // Integer part.
    while (cur < end) {
        const unsigned d = static_cast<unsigned>(static_cast<unsigned char>(*cur) -
                                                 static_cast<unsigned char>('0'));
        if (d > 9U) break;
        mantissa = mantissa * 10ULL + d;
        ++cur;
    }

    if (cur == end) {
        if (LIKELY(mantissa < (1ULL << 53))) {
            return static_cast<double>(mantissa);
        }
        return parseDecimalSlow(s);
    }

    if (UNLIKELY(*cur != '.')) {
        return parseDecimalSlow(s);
    }
    const char* const frac_start = ++cur;
    while (cur < end) {
        const unsigned d = static_cast<unsigned>(static_cast<unsigned char>(*cur) -
                                                 static_cast<unsigned char>('0'));
        if (UNLIKELY(d > 9U)) {
            return parseDecimalSlow(s);
        }
        mantissa = mantissa * 10ULL + d;
        ++cur;
    }
    const std::size_t frac_digits = static_cast<std::size_t>(cur - frac_start);
    if (UNLIKELY(len == 1 || mantissa >= (1ULL << 53))) {
        return parseDecimalSlow(s);
    }
    const double val = static_cast<double>(mantissa);
    return frac_digits == 0 ? val : (val / kExactPow10[frac_digits]);
}

inline auto levelPrice(const nlohmann::json& level) -> double {
    return parseDecimal(level[0].get_ref<const std::string&>());
}

inline auto levelQuantity(const nlohmann::json& level) -> double {
    return parseDecimal(level[1].get_ref<const std::string&>());
}

}  // namespace

BinanceDepthBook::BinanceDepthBook() = default;

auto BinanceDepthBook::onDepthEvent(const nlohmann::json& message) -> void {
    if (UNLIKELY(!snapshot_ready_)) {
        if (UNLIKELY(pending_size_ == kPendingEventCapacity)) {
            FATAL("Binance pending depth events ring overflow");
        }
        pending_events_[(pending_head_ + pending_size_) &
                        (kPendingEventCapacity - 1)] = message;
        ++pending_size_;
        return;
    }
    applyDepthEvent(message);
}

auto BinanceDepthBook::applyDepthEvent(const nlohmann::json& message) -> void {
    // Single-pass map lookups instead of contains() + at() pairs.
    const auto it_first = message.find("U");
    const auto it_final = message.find("u");
    const auto it_prev = message.find("pu");
    const auto it_bids = message.find("b");
    const auto it_asks = message.find("a");
    const auto end_it = message.end();
    if (UNLIKELY(it_first == end_it || it_final == end_it || it_prev == end_it ||
                 it_bids == end_it || it_asks == end_it)) {
        throw std::runtime_error("Invalid Binance depth event");
    }

    const auto first = it_first->get<std::uint64_t>();
    const auto final = it_final->get<std::uint64_t>();
    const auto previous = it_prev->get<std::uint64_t>();
    if (UNLIKELY(final <= last_update_id_)) return;
    if (UNLIKELY(last_update_id_ != 0 && previous != last_update_id_ &&
                 !(first <= last_update_id_ + 1 && final >= last_update_id_ + 1))) {
        throw std::runtime_error(
                "Binance depth sequence gap: U=" + std::to_string(first) +
                " u=" + std::to_string(final) +
                " pu=" + std::to_string(previous) +
                " last=" + std::to_string(last_update_id_));
    }

    for (const auto& level : *it_bids) {
        const auto price = levelPrice(level);
        const auto quantity = levelQuantity(level);
        if (quantity == 0.0) {
            bids_.erase(price);
        } else if (UNLIKELY(!bids_.setQty(price, quantity))) {
            FATAL("Memory pool out of space.");
        }
    }
    for (const auto& level : *it_asks) {
        const auto price = levelPrice(level);
        const auto quantity = levelQuantity(level);
        if (quantity == 0.0) {
            asks_.erase(price);
        } else if (UNLIKELY(!asks_.setQty(price, quantity))) {
            FATAL("Memory pool out of space.");
        }
    }
    last_update_id_ = final;
}

auto BinanceDepthBook::installSnapshot(const nlohmann::json& depth) -> void {
    bids_.clear();
    asks_.clear();
    for (const auto& level : depth.at("bids")) {
        const auto price = levelPrice(level);
        const auto quantity = levelQuantity(level);
        if (UNLIKELY(!bids_.setQty(price, quantity))) {
            FATAL("Memory pool out of space.");
        }
    }
    for (const auto& level : depth.at("asks")) {
        const auto price = levelPrice(level);
        const auto quantity = levelQuantity(level);
        if (UNLIKELY(!asks_.setQty(price, quantity))) {
            FATAL("Memory pool out of space.");
        }
    }
    last_update_id_ = depth.at("lastUpdateId").get<std::uint64_t>();
    drainPendingEvents();
    snapshot_ready_ = true;
}

auto BinanceDepthBook::drainPendingEvents() -> void {
    while (pending_size_ > 0) {
        auto& event = pending_events_[pending_head_];
        applyDepthEvent(event);
        event = nlohmann::json{};
        pending_head_ = (pending_head_ + 1) & (kPendingEventCapacity - 1);
        --pending_size_;
    }
}

auto BinanceDepthBook::buildMarketUpdate(Common::TickerId ticker_id) const
        -> Exchange::MarketUpdate {
    Exchange::MarketUpdate update;
    update.type_ = Exchange::MarketUpdateType::DEPTH_SNAPSHOT;
    update.ticker_id_ = ticker_id;
    bids_.forEachBest(Common::DEPTH_SNAPSHOT_LEVELS,
                      [&](std::size_t idx, double price, double qty) {
                          update.depth_snapshot_.bids_[idx].price_ =
                                  static_cast<Common::Price>(price * 100000000.0);
                          update.depth_snapshot_.bids_[idx].qty_ =
                                  static_cast<Common::Qty>(qty);
                      });
    asks_.forEachBest(Common::DEPTH_SNAPSHOT_LEVELS,
                      [&](std::size_t idx, double price, double qty) {
                          update.depth_snapshot_.asks_[idx].price_ =
                                  static_cast<Common::Price>(price * 100000000.0);
                          update.depth_snapshot_.asks_[idx].qty_ =
                                  static_cast<Common::Qty>(qty);
                      });
    return update;
}

auto BinanceDepthBook::bestBid() const noexcept -> std::optional<LevelView> {
    if (bids_.empty()) return std::nullopt;
    const auto top = bids_.best();
    return LevelView{top.price, top.qty};
}

auto BinanceDepthBook::bestAsk() const noexcept -> std::optional<LevelView> {
    if (asks_.empty()) return std::nullopt;
    const auto top = asks_.best();
    return LevelView{top.price, top.qty};
}

}  // namespace Trading
