#pragma once

#include <cstdint>

#include "common/macros.h"
#include "trading/strategy/market_order_book.h"

namespace Trading {

struct MarketFeatures {
    double mid_price_ = 0.0;
    double relative_spread_bps_ = 0.0;
    std::uint64_t top_of_book_total_qty_ = 0;
    double top_of_book_qty_imbalance_ = 0.0;
    bool valid_ = false;
};

class FeatureEngine final {
  public:
    auto onMarketUpdate(const MarketOrderBook& book) noexcept -> void {
        const auto* bbo = book.getBBO();
        if (UNLIKELY(bbo == nullptr)) {
            features_ = {};
            return;
        }

        const auto bid_price = bbo->bid_price_;
        const auto ask_price = bbo->ask_price_;
        const auto bid_qty_u = bbo->bid_qty_;
        const auto ask_qty_u = bbo->ask_qty_;
        constexpr Common::Qty kMaxValidQtyMinusOne = Common::Qty_INVALID - 1U;
        // Collapse all nine validity predicates into a single branch.
        // Because Price_INVALID == INT64_MAX, (bid_price > 0 && ask_price > bid_price &&
        // ask_price != Price_INVALID) implies bid_price != Price_INVALID and guarantees
        // finite mid_price > 0 and finite spread without redundant std::isfinite() checks.
        const bool invalid =
                (bid_price <= 0) |
                (ask_price <= bid_price) |
                (ask_price == Common::Price_INVALID) |
                ((bid_qty_u - 1U) >= kMaxValidQtyMinusOne) |
                ((ask_qty_u - 1U) >= kMaxValidQtyMinusOne);
        if (UNLIKELY(invalid)) {
            features_ = {};
            return;
        }

        const auto bid_qty = static_cast<double>(bid_qty_u);
        const auto ask_qty = static_cast<double>(ask_qty_u);
        const auto total_qty = bid_qty + ask_qty;
        const auto mid_price =
                (static_cast<double>(bid_price) + static_cast<double>(ask_price)) * 0.5;

        features_.mid_price_ = mid_price;
        features_.relative_spread_bps_ =
                (static_cast<double>(ask_price - bid_price) / mid_price) * 10000.0;
        features_.top_of_book_total_qty_ =
                static_cast<std::uint64_t>(bid_qty_u) + ask_qty_u;
        features_.top_of_book_qty_imbalance_ = (bid_qty - ask_qty) / total_qty;
        features_.valid_ = true;
    }

    [[nodiscard]] auto features() const noexcept -> const MarketFeatures& { return features_; }

  private:
    // TODO: Add freshness tracking when market timestamp semantics are defined.
    MarketFeatures features_{};
};

}  // namespace Trading
