#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <vector>

#include "common/lf_queue.h"
#include "common/macros.h"

namespace Common {

/// Cache-friendly 2-level B+tree for one side of a price-aggregated order book.
///
/// Replaces pointer-chasing linked lists and auxiliary price hash tables with
/// contiguous 32-element Structure-of-Arrays (SoA) leaves indexed by a compact
/// root directory of worst prices per leaf.
///
/// Unused leaf slots are padded with a worst-possible sentinel so leaf search
/// compiles to a 5-step straight-line branchless binary search (zero loops,
/// zero conditional branches, zero branch mispredictions).
template <typename PriceT, typename QtyT, std::size_t kMaxLevels, bool kDescending>
class FlatLevelSide final {
  public:
    static constexpr std::size_t kLeafCap = 32;
    static constexpr std::size_t kHalfCap = kLeafCap / 2;
    static constexpr std::size_t kMaxLeaves = (2 * kMaxLevels) / kLeafCap + 8;

    static_assert(std::is_trivially_copyable_v<PriceT> &&
                  std::is_trivially_copyable_v<QtyT>,
                  "FlatLevelSide requires trivially copyable price and quantity types");
    static_assert(kMaxLeaves <= std::numeric_limits<std::uint16_t>::max(),
                  "FlatLevelSide leaf index exceeds uint16_t range");

    static constexpr PriceT kWorstSentinel = []() constexpr {
        if constexpr (std::is_floating_point_v<PriceT>) {
            return kDescending ? -std::numeric_limits<PriceT>::infinity()
                               : std::numeric_limits<PriceT>::infinity();
        } else {
            return kDescending ? std::numeric_limits<PriceT>::min()
                               : std::numeric_limits<PriceT>::max();
        }
    }();

    struct Level {
        PriceT price;
        QtyT qty;
    };

    FlatLevelSide()
            : leaf_pool_(kMaxLeaves), leaf_pool_data_(leaf_pool_.data()) {
        for (std::size_t i = 0; i < kMaxLeaves; ++i) {
            leaf_pool_data_[i].prices.fill(kWorstSentinel);
            free_leaves_[i] = static_cast<std::uint16_t>(kMaxLeaves - 1 - i);
        }
        free_top_ = kMaxLeaves;
    }

    FlatLevelSide(const FlatLevelSide&) = delete;
    FlatLevelSide& operator=(const FlatLevelSide&) = delete;

    [[nodiscard]] auto empty() const noexcept -> bool { return live_levels_ == 0; }
    [[nodiscard]] auto size() const noexcept -> std::size_t { return live_levels_; }

    [[nodiscard]] auto best() const noexcept -> Level {
        const auto& leaf = leaf_pool_data_[leaves_[0]];
        return {leaf.prices[0], leaf.qtys[0]};
    }

    template <typename OutFn>
    auto forEachBest(std::size_t max_out, OutFn&& fn) const noexcept -> void {
        std::size_t emitted = 0;
        for (std::size_t li = 0; li < leaf_count_ && emitted < max_out; ++li) {
            const auto& leaf = leaf_pool_data_[leaves_[li]];
            const std::size_t cnt = leaf.count;
            for (std::size_t i = 0; i < cnt && emitted < max_out; ++i, ++emitted) {
                fn(emitted, leaf.prices[i], leaf.qtys[i]);
            }
        }
    }

    [[nodiscard]] auto contains(PriceT price) const noexcept -> bool {
        if (leaf_count_ == 0) return false;
        const std::size_t li = findLeaf(price);
        if (li == leaf_count_) return false;
        const auto& leaf = leaf_pool_data_[leaves_[li]];
        const std::size_t pos = leafLowerBound(leaf.prices.data(), price);
        return pos < leaf.count && leaf.prices[pos] == price;
    }

    /// Add qty to price level, creating it if absent. Returns false (without
    /// mutating state) if creating a new level would exceed kMaxLevels.
    [[nodiscard]] auto addQty(PriceT price, QtyT qty) noexcept -> bool {
        if (UNLIKELY(leaf_count_ == 0)) {
            return insertFirst(price, qty);
        }

        const std::size_t li = findLeaf(price);
        if (UNLIKELY(li == leaf_count_)) {
            return appendWorst(price, qty);
        }

        auto& leaf = leaf_pool_data_[leaves_[li]];
        const std::size_t pos = leafLowerBound(leaf.prices.data(), price);
        if (LIKELY(pos < leaf.count && leaf.prices[pos] == price)) {
            leaf.qtys[pos] += qty;
            return true;
        }
        if (UNLIKELY(live_levels_ >= kMaxLevels)) return false;
        insertIntoLeaf(li, pos, price, qty);
        ++live_levels_;
        return true;
    }

    /// Set qty for price level (upsert), creating it if absent. Returns false
    /// without mutating state if creating a new level would exceed kMaxLevels.
    [[nodiscard]] auto setQty(PriceT price, QtyT qty) noexcept -> bool {
        if (UNLIKELY(leaf_count_ == 0)) {
            return insertFirst(price, qty);
        }

        const std::size_t li = findLeaf(price);
        if (UNLIKELY(li == leaf_count_)) {
            return appendWorst(price, qty);
        }

        auto& leaf = leaf_pool_data_[leaves_[li]];
        const std::size_t pos = leafLowerBound(leaf.prices.data(), price);
        if (LIKELY(pos < leaf.count && leaf.prices[pos] == price)) {
            leaf.qtys[pos] = qty;
            return true;
        }
        if (UNLIKELY(live_levels_ >= kMaxLevels)) return false;
        insertIntoLeaf(li, pos, price, qty);
        ++live_levels_;
        return true;
    }

    /// Subtract qty from price level, erasing it if remaining qty <= 0.
    auto subQty(PriceT price, QtyT qty) noexcept -> void {
        if (UNLIKELY(leaf_count_ == 0)) return;
        const std::size_t li = findLeaf(price);
        if (UNLIKELY(li == leaf_count_)) return;
        auto& leaf = leaf_pool_data_[leaves_[li]];
        const std::size_t pos = leafLowerBound(leaf.prices.data(), price);
        if (UNLIKELY(pos >= leaf.count || leaf.prices[pos] != price)) return;
        if (leaf.qtys[pos] <= qty) {
            eraseFromLeaf(li, pos);
        } else {
            leaf.qtys[pos] -= qty;
        }
    }

    /// Erase price level if present.
    auto erase(PriceT price) noexcept -> void {
        if (UNLIKELY(leaf_count_ == 0)) return;
        const std::size_t li = findLeaf(price);
        if (li == leaf_count_) return;
        auto& leaf = leaf_pool_data_[leaves_[li]];
        const std::size_t pos = leafLowerBound(leaf.prices.data(), price);
        if (pos >= leaf.count || leaf.prices[pos] != price) return;
        eraseFromLeaf(li, pos);
    }

    auto clear() noexcept -> void {
        for (std::size_t i = 0; i < leaf_count_; ++i) {
            auto& leaf = leaf_pool_data_[leaves_[i]];
            for (std::size_t j = 0; j < leaf.count; ++j) {
                leaf.prices[j] = kWorstSentinel;
            }
            leaf.count = 0;
            free_leaves_[free_top_++] = leaves_[i];
        }
        leaf_count_ = 0;
        live_levels_ = 0;
    }

  private:
    struct alignas(kCacheLineSize) Leaf {
        std::array<PriceT, kLeafCap> prices{};
        std::array<QtyT, kLeafCap> qtys{};
        std::uint16_t count = 0;
    };

    static constexpr auto isBetter(PriceT a, PriceT b) noexcept -> bool {
        if constexpr (kDescending) {
            return a > b;
        } else {
            return a < b;
        }
    }

    /// 5-step straight-line branchless binary search on a 32-element sentinel-padded
    /// leaf. Emits 5 compare+cmov steps with zero loop or branch mispredictions.
    [[gnu::always_inline]] static auto leafLowerBound(const PriceT* arr,
                                                      PriceT target) noexcept
            -> std::size_t {
        std::size_t lo = 0;
        lo += isBetter(arr[lo + 15], target) ? 16 : 0;
        lo += isBetter(arr[lo + 7], target) ? 8 : 0;
        lo += isBetter(arr[lo + 3], target) ? 4 : 0;
        lo += isBetter(arr[lo + 1], target) ? 2 : 0;
        lo += isBetter(arr[lo], target) ? 1 : 0;
        return lo;
    }

    static auto dirLowerBound(const PriceT* arr, std::size_t n,
                              PriceT target) noexcept -> std::size_t {
        std::size_t lo = 0;
        std::size_t len = n;
        while (len > 1) {
            const std::size_t half = len >> 1;
            const std::size_t mid = lo + half;
            lo = isBetter(arr[mid - 1], target) ? mid : lo;
            len -= half;
        }
        if (len == 1 && isBetter(arr[lo], target)) {
            ++lo;
        }
        return lo;
    }

    [[nodiscard]] auto findLeaf(PriceT price) const noexcept -> std::size_t {
        if (!isBetter(dir_worst_[0], price)) {
            return 0;
        }
        return dirLowerBound(dir_worst_.data(), leaf_count_, price);
    }

    auto allocLeaf() noexcept -> std::uint16_t {
        ASSERT(free_top_ > 0, "FlatLevelSide leaf pool exhausted");
        return free_leaves_[--free_top_];
    }

    auto freeLeaf(std::uint16_t idx) noexcept -> void {
        free_leaves_[free_top_++] = idx;
    }

    auto insertFirst(PriceT price, QtyT qty) noexcept -> bool {
        if (UNLIKELY(kMaxLevels == 0)) return false;
        const auto idx = allocLeaf();
        auto& leaf = leaf_pool_data_[idx];
        leaf.prices[0] = price;
        leaf.qtys[0] = qty;
        leaf.count = 1;
        leaves_[0] = idx;
        dir_worst_[0] = price;
        leaf_count_ = 1;
        live_levels_ = 1;
        return true;
    }

    auto appendWorst(PriceT price, QtyT qty) noexcept -> bool {
        if (UNLIKELY(live_levels_ >= kMaxLevels)) return false;
        std::size_t li = leaf_count_ - 1;
        auto* leaf = &leaf_pool_data_[leaves_[li]];
        if (UNLIKELY(leaf->count == kLeafCap)) {
            splitLeaf(li);
            ++li;
            leaf = &leaf_pool_data_[leaves_[li]];
        }
        const std::size_t pos = leaf->count;
        leaf->prices[pos] = price;
        leaf->qtys[pos] = qty;
        ++leaf->count;
        dir_worst_[li] = price;
        ++live_levels_;
        return true;
    }

    [[gnu::noinline]] auto splitLeaf(std::size_t li) noexcept -> void {
        const auto right_idx = allocLeaf();
        auto& left = leaf_pool_data_[leaves_[li]];
        auto& right = leaf_pool_data_[right_idx];

        std::memcpy(right.prices.data(), left.prices.data() + kHalfCap,
                    kHalfCap * sizeof(PriceT));
        std::memcpy(right.qtys.data(), left.qtys.data() + kHalfCap,
                    kHalfCap * sizeof(QtyT));
        for (std::size_t i = kHalfCap; i < kLeafCap; ++i) {
            left.prices[i] = kWorstSentinel;
        }
        left.count = kHalfCap;
        right.count = kHalfCap;

        const std::size_t tail = leaf_count_ - (li + 1);
        if (tail > 0) {
            std::memmove(leaves_.data() + li + 2, leaves_.data() + li + 1,
                         tail * sizeof(std::uint16_t));
            std::memmove(dir_worst_.data() + li + 2, dir_worst_.data() + li + 1,
                         tail * sizeof(PriceT));
        }
        leaves_[li + 1] = right_idx;
        dir_worst_[li] = left.prices[kHalfCap - 1];
        dir_worst_[li + 1] = right.prices[kHalfCap - 1];
        ++leaf_count_;
    }

    auto insertIntoLeaf(std::size_t li, std::size_t pos, PriceT price,
                        QtyT qty) noexcept -> void {
        auto* leaf = &leaf_pool_data_[leaves_[li]];
        if (UNLIKELY(leaf->count == kLeafCap)) {
            splitLeaf(li);
            if (pos > kHalfCap) {
                ++li;
                pos -= kHalfCap;
            }
            leaf = &leaf_pool_data_[leaves_[li]];
        }
        const std::size_t tail = leaf->count - pos;
        if (tail > 0) {
            std::memmove(leaf->prices.data() + pos + 1, leaf->prices.data() + pos,
                         tail * sizeof(PriceT));
            std::memmove(leaf->qtys.data() + pos + 1, leaf->qtys.data() + pos,
                         tail * sizeof(QtyT));
        }
        leaf->prices[pos] = price;
        leaf->qtys[pos] = qty;
        ++leaf->count;
        if (pos + 1 == leaf->count) {
            dir_worst_[li] = price;
        }
    }

    auto removeLeafEntry(std::size_t li) noexcept -> void {
        freeLeaf(leaves_[li]);
        const std::size_t tail = leaf_count_ - (li + 1);
        if (tail > 0) {
            std::memmove(leaves_.data() + li, leaves_.data() + li + 1,
                         tail * sizeof(std::uint16_t));
            std::memmove(dir_worst_.data() + li, dir_worst_.data() + li + 1,
                         tail * sizeof(PriceT));
        }
        --leaf_count_;
    }

    [[gnu::noinline]] auto mergeWithNext(std::size_t li) noexcept -> void {
        auto& left = leaf_pool_data_[leaves_[li]];
        auto& right = leaf_pool_data_[leaves_[li + 1]];
        const std::size_t base = left.count;
        const std::size_t rcnt = right.count;
        std::memcpy(left.prices.data() + base, right.prices.data(),
                    rcnt * sizeof(PriceT));
        std::memcpy(left.qtys.data() + base, right.qtys.data(),
                    rcnt * sizeof(QtyT));
        for (std::size_t i = 0; i < rcnt; ++i) {
            right.prices[i] = kWorstSentinel;
        }
        right.count = 0;
        left.count = static_cast<std::uint16_t>(base + rcnt);
        dir_worst_[li] = left.prices[left.count - 1];
        removeLeafEntry(li + 1);
    }

    [[gnu::noinline]] auto borrowFromRight(std::size_t li) noexcept -> void {
        auto& left = leaf_pool_data_[leaves_[li]];
        auto& right = leaf_pool_data_[leaves_[li + 1]];
        left.prices[left.count] = right.prices[0];
        left.qtys[left.count] = right.qtys[0];
        ++left.count;
        dir_worst_[li] = left.prices[left.count - 1];

        const std::size_t tail = right.count - 1;
        std::memmove(right.prices.data(), right.prices.data() + 1,
                     tail * sizeof(PriceT));
        std::memmove(right.qtys.data(), right.qtys.data() + 1,
                     tail * sizeof(QtyT));
        --right.count;
        right.prices[right.count] = kWorstSentinel;
    }

    [[gnu::noinline]] auto borrowFromLeft(std::size_t li) noexcept -> void {
        auto& left = leaf_pool_data_[leaves_[li - 1]];
        auto& right = leaf_pool_data_[leaves_[li]];
        std::memmove(right.prices.data() + 1, right.prices.data(),
                     right.count * sizeof(PriceT));
        std::memmove(right.qtys.data() + 1, right.qtys.data(),
                     right.count * sizeof(QtyT));
        --left.count;
        right.prices[0] = left.prices[left.count];
        right.qtys[0] = left.qtys[left.count];
        left.prices[left.count] = kWorstSentinel;
        ++right.count;
        dir_worst_[li - 1] = left.prices[left.count - 1];
    }

    auto eraseFromLeaf(std::size_t li, std::size_t pos) noexcept -> void {
        auto& leaf = leaf_pool_data_[leaves_[li]];
        const std::size_t tail = leaf.count - (pos + 1);
        if (tail > 0) {
            std::memmove(leaf.prices.data() + pos, leaf.prices.data() + pos + 1,
                         tail * sizeof(PriceT));
            std::memmove(leaf.qtys.data() + pos, leaf.qtys.data() + pos + 1,
                         tail * sizeof(QtyT));
        }
        --leaf.count;
        leaf.prices[leaf.count] = kWorstSentinel;
        --live_levels_;

        if (UNLIKELY(leaf.count == 0)) {
            removeLeafEntry(li);
            return;
        }
        if (pos == leaf.count) {
            dir_worst_[li] = leaf.prices[leaf.count - 1];
        }
        // Maintain the B+tree minimum-occupancy invariant (count >= kHalfCap
        // whenever leaf_count_ > 1) via merge or single-element borrow so
        // leaf_count_ <= max(1, live_levels_ / kHalfCap) < kMaxLeaves always.
        if (UNLIKELY(leaf.count < kHalfCap && leaf_count_ > 1)) {
            if (li + 1 < leaf_count_) {
                if (leaf.count + leaf_pool_data_[leaves_[li + 1]].count <= kLeafCap) {
                    mergeWithNext(li);
                } else {
                    borrowFromRight(li);
                }
            } else {
                if (leaf_pool_data_[leaves_[li - 1]].count + leaf.count <= kLeafCap) {
                    mergeWithNext(li - 1);
                } else {
                    borrowFromLeft(li);
                }
            }
        }
    }

    alignas(kCacheLineSize) std::array<PriceT, kMaxLeaves> dir_worst_{};
    std::array<std::uint16_t, kMaxLeaves> leaves_{};
    std::size_t leaf_count_ = 0;
    std::size_t live_levels_ = 0;

    std::array<std::uint16_t, kMaxLeaves> free_leaves_{};
    std::size_t free_top_ = 0;
    std::vector<Leaf, CacheLineAlignedAllocator<Leaf>> leaf_pool_;
    Leaf* leaf_pool_data_ = nullptr;
};

}  // namespace Common
