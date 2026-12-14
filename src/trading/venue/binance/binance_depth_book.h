#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include <nlohmann/json.hpp>

#include "common/flat_level_book.h"
#include "common/types.h"
#include "exchange/market_data/market_update.h"

namespace Trading {

/// Local Binance depth book backed by a cache-friendly 2-level SoA B+tree
/// (FlatLevelSide) per side.
///
/// Replaces pointer-chasing linked lists and tombstone hash arrays with
/// contiguous 32-level leaf blocks and branchless binary search, while keeping
/// exact order-book semantics, bounded capacity (4096 levels per side), O(1)
/// top-of-book access, and the 512-event pre-snapshot ring.
class BinanceDepthBook final {
  public:
    /// Maximum price levels per side; exhaustion fails fast.
    static constexpr std::size_t kMaxPriceLevelsPerSide = 4096;

    /// Bounded ring for depth events buffered before the snapshot install.
    static constexpr std::size_t kPendingEventCapacity = 512;

    struct LevelView {
        double price = 0.0;
        double qty = 0.0;
    };

    BinanceDepthBook();

    BinanceDepthBook(const BinanceDepthBook&) = delete;
    BinanceDepthBook& operator=(const BinanceDepthBook&) = delete;

    auto onDepthEvent(const nlohmann::json& message) -> void;
    auto installSnapshot(const nlohmann::json& depth) -> void;

    [[nodiscard]] auto buildMarketUpdate(Common::TickerId ticker_id) const
            -> Exchange::MarketUpdate;

    [[nodiscard]] auto snapshotReady() const noexcept -> bool {
        return snapshot_ready_;
    }

    [[nodiscard]] auto lastUpdateId() const noexcept -> std::uint64_t {
        return last_update_id_;
    }

    [[nodiscard]] auto pendingCount() const noexcept -> std::size_t {
        return pending_size_;
    }

    [[nodiscard]] auto bestBid() const noexcept -> std::optional<LevelView>;
    [[nodiscard]] auto bestAsk() const noexcept -> std::optional<LevelView>;

    [[nodiscard]] auto bidCount() const noexcept -> std::size_t {
        return bids_.size();
    }
    [[nodiscard]] auto askCount() const noexcept -> std::size_t {
        return asks_.size();
    }

  private:
    static_assert((kPendingEventCapacity & (kPendingEventCapacity - 1)) == 0,
                  "Pending event ring capacity must be a power of two");

    using BidSide = Common::FlatLevelSide<double, double, kMaxPriceLevelsPerSide, true>;
    using AskSide = Common::FlatLevelSide<double, double, kMaxPriceLevelsPerSide, false>;

    auto applyDepthEvent(const nlohmann::json& message) -> void;
    auto drainPendingEvents() -> void;

    BidSide bids_;
    AskSide asks_;
    std::uint64_t last_update_id_ = 0;
    bool snapshot_ready_ = false;
    std::array<nlohmann::json, kPendingEventCapacity> pending_events_{};
    std::size_t pending_head_ = 0;
    std::size_t pending_size_ = 0;
};

}  // namespace Trading
