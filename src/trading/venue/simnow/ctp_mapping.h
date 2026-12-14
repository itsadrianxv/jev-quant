#pragma once
#include "ctp_event.h"
#include "common/macros.h"
#include "common/types.h"
#include <cstring>
#include <stdexcept>
#include <string>

namespace Trading::Ctp {
inline const char* stage(Kind kind) {
    switch(kind) {
    case Kind::Auth: return "authenticate";
    case Kind::Login: return "trader_login";
    case Kind::MarketLogin: return "market_login";
    case Kind::Settlement: return "settlement_confirmation";
    case Kind::Instrument: return "instrument_query";
    case Kind::Account: return "account_query";
    case Kind::Position: return "position_query";
    case Kind::OrderQuery: return "order_query";
    case Kind::Subscription: return "market_subscription";
    default: return "unknown";
    }
}
template<std::size_t N> void put(char (&out)[N], const std::string& value) {
    if (value.size() >= N) throw std::invalid_argument("CTP field exceeds SDK width");
    std::memcpy(out,value.c_str(),value.size()+1);
}

inline Common::Price price(double value) noexcept {
    constexpr double kScale = 100000000.0;
    constexpr double kMaxValidPrice = static_cast<double>(Common::Price_INVALID) / kScale;
    // Bitwise '&' collapses the two range checks into one branch while rejecting
    // NaN, +/-inf, <= 0, and >= kMaxValidPrice without calling libm isfinite/lround.
    if (UNLIKELY(!((value > 0.0) & (value < kMaxValidPrice)))) {
        return Common::Price_INVALID;
    }
    const auto rounded = static_cast<Common::Price>(value * kScale + 0.5);
    return UNLIKELY(rounded <= 0) ? Common::Price_INVALID : rounded;
}

inline double decimal(Common::Price value) noexcept {
    return static_cast<double>(value) / 100000000.0;
}
}  // namespace Trading::Ctp
