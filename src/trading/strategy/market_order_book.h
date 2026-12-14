#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/flat_level_book.h"
#include "common/lf_queue.h"
#include "common/macros.h"
#include "common/types.h"
#include "exchange/market_data/market_update.h"

namespace Trading {

/// Incremental book capacities for one ticker book.
inline constexpr std::size_t kMaxBookOrderSlots = 64 * 1024;
inline constexpr std::size_t kMaxBookLevelSlotsPerSide = 4 * 1024;

inline constexpr std::size_t kMaxSlotLoadFactorNumerator = 3;
inline constexpr std::size_t kMaxSlotLoadFactorDenominator = 4;

inline constexpr std::size_t kMaxLiveOrderEntries =
        kMaxBookOrderSlots * kMaxSlotLoadFactorNumerator /
        kMaxSlotLoadFactorDenominator;
inline constexpr std::size_t kMaxLiveLevelEntriesPerSide =
        kMaxBookLevelSlotsPerSide * kMaxSlotLoadFactorNumerator /
        kMaxSlotLoadFactorDenominator;

struct BBO {
    Common::Price bid_price_ = Common::Price_INVALID;
    Common::Price ask_price_ = Common::Price_INVALID;
    Common::Qty bid_qty_ = Common::Qty_INVALID;
    Common::Qty ask_qty_ = Common::Qty_INVALID;

    auto toString() const -> std::string {
        std::stringstream stream;
        stream << "BBO[bid:" << bid_qty_ << "@" << bid_price_
                      << " ask:" << ask_price_ << "@" << ask_qty_ << "]";
        return stream.str();
    }
};

/// A participant-side local book that accepts both incremental updates and
/// venue-provided depth snapshots.
///
/// Hot fields (mode, bbo, ticker_id, incremental pointer) live together on the
/// first cache line. Incremental state is allocated lazily so depth-snapshot
/// venues do not pay for 8x multi-megabyte order tables or pollute the DTLB.
///
/// Incremental mode stores orders inline in an epoch-stamped open-addressed
/// hash table (eliminating BookOrder pointer indirection and giving O(1) CLEAR)
/// and maintains each side's sorted levels in a cache-friendly 2-level SoA
/// B+tree (FlatLevelSide) with O(1) BBO reads and branchless lookup.
class MarketOrderBook final {
  public:
    enum class BookMode : std::uint8_t {
        UNINITIALIZED = 0,
        INCREMENTAL = 1,
        DEPTH_SNAPSHOT = 2,
    };

    explicit MarketOrderBook(Common::TickerId ticker_id) noexcept
            : ticker_id_(ticker_id) {}

    MarketOrderBook(const MarketOrderBook&) = delete;
    MarketOrderBook& operator=(const MarketOrderBook&) = delete;
    MarketOrderBook(MarketOrderBook&&) = delete;
    MarketOrderBook& operator=(MarketOrderBook&&) = delete;

    auto onMarketUpdate(const Exchange::MarketUpdate& update) -> void {
        const auto type = update.type_;
        if (type == Exchange::MarketUpdateType::DEPTH_SNAPSHOT) {
            requireDepthSnapshotMode();
            onDepthSnapshot(update.depth_snapshot_);
            return;
        }
        switch (type) {
            case Exchange::MarketUpdateType::ADD:
                requireIncrementalMode();
                addOrder(update);
                break;
            case Exchange::MarketUpdateType::MODIFY:
                requireIncrementalMode();
                modifyOrder(update);
                break;
            case Exchange::MarketUpdateType::CANCEL:
                requireIncrementalMode();
                cancelOrder(update.order_id_);
                break;
            case Exchange::MarketUpdateType::CLEAR:
                requireIncrementalMode();
                clearIncrementalBook();
                break;
            case Exchange::MarketUpdateType::TRADE:
                requireIncrementalMode();
                return;
            case Exchange::MarketUpdateType::DEPTH_SNAPSHOT:
            case Exchange::MarketUpdateType::INVALID:
            case Exchange::MarketUpdateType::SNAPSHOT_START:
            case Exchange::MarketUpdateType::SNAPSHOT_END:
                return;
        }

        updateBBOFromIncrementalBook();
    }

    auto onDepthSnapshot(const Exchange::DepthSnapshot& snapshot) -> void {
        if (UNLIKELY(mode_ == BookMode::INCREMENTAL)) {
            throw std::logic_error(
                    "MarketOrderBook cannot mix incremental and depth snapshot updates");
        }
        depth_snapshot_ = snapshot;
        mode_ = BookMode::DEPTH_SNAPSHOT;
        updateBBOFromDepthSnapshot();
    }

    [[nodiscard]] auto getBBO() const noexcept -> const BBO* {
        return &bbo_;
    }

    [[nodiscard]] auto getDepthSnapshot() const noexcept
            -> const Exchange::DepthSnapshot* {
        return &depth_snapshot_;
    }

    [[nodiscard]] auto tickerId() const noexcept -> Common::TickerId {
        return ticker_id_;
    }

    [[nodiscard]] auto mode() const noexcept -> BookMode {
        return mode_;
    }

    [[nodiscard]] auto toString() const -> std::string {
        std::stringstream stream;
        stream << "MarketOrderBook[ticker:" << ticker_id_
                      << " mode:" << modeToString(mode_)
                      << " " << bbo_.toString() << "]";
        return stream.str();
    }

  private:
    /// Inline resting-order slot in the open-addressed table (32 bytes = 2 per
    /// cache line). Epoch stamping enables O(1) CLEAR without zeroing 2 MB.
    struct OrderSlot {
        Common::OrderId order_id_ = 0;
        Common::Price price_ = 0;
        Common::Qty qty_ = 0;
        std::uint32_t epoch_ = 0;
        Common::Side side_ = Common::Side::INVALID;
    };

    static_assert(sizeof(OrderSlot) == 32,
                  "OrderSlot should pack cleanly to 32 bytes (2 per cache line)");

    class OrderTable final {
        static_assert((kMaxBookOrderSlots & (kMaxBookOrderSlots - 1)) == 0,
                      "Slot count must be a power of two");

      public:
        static constexpr std::size_t kMask = kMaxBookOrderSlots - 1;

        OrderTable() : entries_(kMaxBookOrderSlots), data_(entries_.data()) {}

        [[nodiscard]] auto find(Common::OrderId key) noexcept -> OrderSlot* {
            const auto ep = current_epoch_;
            auto index = indexOf(key);
            while (data_[index].epoch_ == ep) {
                if (data_[index].order_id_ == key) {
                    return data_ + index;
                }
                index = (index + 1) & kMask;
            }
            return nullptr;
        }

        /// Single-probe lookup returning the slot index where key either lives
        /// (found == true) or can be inserted directly (found == false).
        [[nodiscard]] auto probe(Common::OrderId key, bool& found) noexcept
                -> std::size_t {
            const auto ep = current_epoch_;
            auto index = indexOf(key);
            while (data_[index].epoch_ == ep) {
                if (data_[index].order_id_ == key) {
                    found = true;
                    return index;
                }
                index = (index + 1) & kMask;
            }
            found = false;
            return index;
        }

        auto slotAt(std::size_t index) noexcept -> OrderSlot& {
            return data_[index];
        }

        auto commitInsertAt(std::size_t index, Common::OrderId order_id,
                            Common::Price price, Common::Qty qty,
                            Common::Side side) noexcept -> void {
            auto& slot = data_[index];
            slot.order_id_ = order_id;
            slot.price_ = price;
            slot.qty_ = qty;
            slot.epoch_ = current_epoch_;
            slot.side_ = side;
            ++live_count_;
        }

        auto erase(Common::OrderId key, OrderSlot& removed_out) noexcept -> bool {
            const auto ep = current_epoch_;
            auto index = indexOf(key);
            while (data_[index].epoch_ == ep && data_[index].order_id_ != key) {
                index = (index + 1) & kMask;
            }
            if (data_[index].epoch_ != ep) {
                return false;
            }

            removed_out = data_[index];
            data_[index].epoch_ = 0;
            auto hole = index;
            auto probe_idx = index;
            while (true) {
                probe_idx = (probe_idx + 1) & kMask;
                if (data_[probe_idx].epoch_ != ep) {
                    break;
                }
                const auto home = indexOf(data_[probe_idx].order_id_);
                if (((home - hole - 1) & kMask) >= ((probe_idx - hole) & kMask)) {
                    data_[hole] = data_[probe_idx];
                    data_[probe_idx].epoch_ = 0;
                    hole = probe_idx;
                }
            }
            --live_count_;
            return true;
        }

        auto clear() noexcept -> void {
            ++current_epoch_;
            if (UNLIKELY(current_epoch_ == 0)) {
                std::fill(entries_.begin(), entries_.end(), OrderSlot{});
                current_epoch_ = 1;
            }
            live_count_ = 0;
        }

        [[nodiscard]] auto liveCount() const noexcept -> std::size_t {
            return live_count_;
        }

      private:
        static auto indexOf(Common::OrderId key) noexcept -> std::size_t {
            return static_cast<std::size_t>(key) & kMask;
        }

        std::vector<OrderSlot, Common::CacheLineAlignedAllocator<OrderSlot>> entries_;
        OrderSlot* data_ = nullptr;
        std::size_t live_count_ = 0;
        std::uint32_t current_epoch_ = 1;
    };

    using BidLevels = Common::FlatLevelSide<Common::Price, Common::Qty,
                                            kMaxLiveLevelEntriesPerSide, true>;
    using AskLevels = Common::FlatLevelSide<Common::Price, Common::Qty,
                                            kMaxLiveLevelEntriesPerSide, false>;

    struct IncrementalState {
        BidLevels bids;
        AskLevels asks;
        OrderTable orders;
    };

    [[gnu::noinline, gnu::cold]] auto allocateIncrementalState() -> void {
        inc_ = std::make_unique<IncrementalState>();
    }

    [[gnu::noinline, gnu::cold]] static auto throwLevelExhausted() -> void {
        throw std::runtime_error("MarketOrderBook price level slot capacity exhausted");
    }

    [[gnu::noinline, gnu::cold]] static auto throwOrderExhausted() -> void {
        throw std::runtime_error("MarketOrderBook order slot capacity exhausted");
    }

    auto hasLevelCapacity(Common::Side side, Common::Price price) const noexcept
            -> bool {
        if (side == Common::Side::BUY) {
            return inc_->bids.size() < kMaxLiveLevelEntriesPerSide ||
                   inc_->bids.contains(price);
        }
        return inc_->asks.size() < kMaxLiveLevelEntriesPerSide ||
               inc_->asks.contains(price);
    }

    auto addToLevelChecked(Common::Side side, Common::Price price,
                           Common::Qty qty) -> void {
        const bool ok = side == Common::Side::BUY
                                ? inc_->bids.addQty(price, qty)
                                : inc_->asks.addQty(price, qty);
        if (UNLIKELY(!ok)) {
            throwLevelExhausted();
        }
    }

    auto removeFromLevel(Common::Side side, Common::Price price,
                         Common::Qty qty) noexcept -> void {
        if (side == Common::Side::BUY) {
            inc_->bids.subQty(price, qty);
        } else {
            inc_->asks.subQty(price, qty);
        }
    }

    auto addOrder(const Exchange::MarketUpdate& update) -> void {
        auto& table = inc_->orders;
        bool exists = false;
        const auto slot_idx = table.probe(update.order_id_, exists);
        if (UNLIKELY(exists)) {
            auto& existing = table.slotAt(slot_idx);
            if (existing.side_ == update.side_ && existing.price_ == update.price_) {
                if (update.qty_ >= existing.qty_) {
                    addToLevelChecked(existing.side_, existing.price_,
                                      update.qty_ - existing.qty_);
                } else {
                    removeFromLevel(existing.side_, existing.price_,
                                    existing.qty_ - update.qty_);
                }
                existing.qty_ = update.qty_;
                return;
            }
            // Replacing an existing order at a different price/side: check level
            // capacity after considering old-level removal (or via atomic check).
            removeFromLevel(existing.side_, existing.price_, existing.qty_);
            if (UNLIKELY(!hasLevelCapacity(update.side_, update.price_))) {
                // Rollback: keep consistent with cancelOrder + requireLevelCapacity
                // semantics (in original addOrder, cancelOrder ran first!).
                OrderSlot dummy;
                table.erase(update.order_id_, dummy);
                throwLevelExhausted();
            }
            existing.side_ = update.side_;
            existing.price_ = update.price_;
            existing.qty_ = update.qty_;
            addToLevelChecked(update.side_, update.price_, update.qty_);
            return;
        }

        if (UNLIKELY(table.liveCount() >= kMaxLiveOrderEntries)) {
            throwOrderExhausted();
        }
        addToLevelChecked(update.side_, update.price_, update.qty_);
        table.commitInsertAt(slot_idx, update.order_id_, update.price_,
                             update.qty_, update.side_);
    }

    auto modifyOrder(const Exchange::MarketUpdate& update) -> void {
        OrderSlot* order = inc_->orders.find(update.order_id_);
        if (UNLIKELY(order == nullptr)) {
            return;
        }

        if (order->side_ != update.side_ || order->price_ != update.price_) {
            if (UNLIKELY(!hasLevelCapacity(update.side_, update.price_))) {
                throwLevelExhausted();
            }
            removeFromLevel(order->side_, order->price_, order->qty_);
            order->side_ = update.side_;
            order->price_ = update.price_;
            addToLevelChecked(order->side_, order->price_, update.qty_);
        } else {
            if (update.qty_ >= order->qty_) {
                addToLevelChecked(order->side_, order->price_,
                                  update.qty_ - order->qty_);
            } else {
                removeFromLevel(order->side_, order->price_,
                                order->qty_ - update.qty_);
            }
        }
        order->qty_ = update.qty_;
    }

    auto cancelOrder(Common::OrderId order_id) noexcept -> void {
        OrderSlot removed;
        if (!inc_->orders.erase(order_id, removed)) {
            return;
        }
        removeFromLevel(removed.side_, removed.price_, removed.qty_);
    }

    auto clearIncrementalBook() noexcept -> void {
        inc_->orders.clear();
        inc_->bids.clear();
        inc_->asks.clear();
        bbo_ = BBO{};
    }

    auto updateBBOFromIncrementalBook() noexcept -> void {
        if (!inc_->bids.empty()) {
            const auto best = inc_->bids.best();
            bbo_.bid_price_ = best.price;
            bbo_.bid_qty_ = best.qty;
        } else {
            bbo_.bid_price_ = Common::Price_INVALID;
            bbo_.bid_qty_ = Common::Qty_INVALID;
        }
        if (!inc_->asks.empty()) {
            const auto best = inc_->asks.best();
            bbo_.ask_price_ = best.price;
            bbo_.ask_qty_ = best.qty;
        } else {
            bbo_.ask_price_ = Common::Price_INVALID;
            bbo_.ask_qty_ = Common::Qty_INVALID;
        }
    }

    auto updateBBOFromDepthSnapshot() noexcept -> void {
        const auto& bid = depth_snapshot_.bids_.front();
        const auto& ask = depth_snapshot_.asks_.front();
        bbo_.bid_price_ = bid.price_;
        bbo_.bid_qty_ = bid.qty_;
        bbo_.ask_price_ = ask.price_;
        bbo_.ask_qty_ = ask.qty_;
    }

    static auto modeToString(BookMode mode) -> const char* {
        switch (mode) {
            case BookMode::UNINITIALIZED:
                return "UNINITIALIZED";
            case BookMode::INCREMENTAL:
                return "INCREMENTAL";
            case BookMode::DEPTH_SNAPSHOT:
                return "DEPTH_SNAPSHOT";
        }
        return "UNKNOWN";
    }

    auto requireIncrementalMode() -> void {
        if (UNLIKELY(mode_ != BookMode::INCREMENTAL)) {
            if (mode_ == BookMode::DEPTH_SNAPSHOT) {
                throw std::logic_error(
                        "MarketOrderBook cannot mix depth snapshot and incremental updates");
            }
            if (inc_ == nullptr) {
                allocateIncrementalState();
            }
            mode_ = BookMode::INCREMENTAL;
        }
    }

    auto requireDepthSnapshotMode() -> void {
        if (UNLIKELY(mode_ == BookMode::INCREMENTAL)) {
            throw std::logic_error(
                    "MarketOrderBook cannot mix incremental and depth snapshot updates");
        }
        mode_ = BookMode::DEPTH_SNAPSHOT;
    }

    // Hot first cache line: BBO + mode + ticker_id + incremental state pointer.
    BBO bbo_{};
    std::unique_ptr<IncrementalState> inc_;
    const Common::TickerId ticker_id_;
    BookMode mode_ = BookMode::UNINITIALIZED;

    // Depth snapshot storage (used directly by depth-snapshot venues).
    Exchange::DepthSnapshot depth_snapshot_{};
};

using MarketOrderBookHashMap =
        std::array<MarketOrderBook*, Common::ME_MAX_TICKERS>;

}  // namespace Trading
