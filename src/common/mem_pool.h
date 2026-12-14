#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/lf_queue.h"
#include "common/macros.h"

namespace Common {

/// A fixed-capacity single-threaded object pool with O(1) allocation and
/// deallocation.
///
/// Storage is pre-allocated once on a cache-line-aligned contiguous buffer.
/// allocate() placement-news into either the next recycled block (FIFO free
/// ring, preserving cache warmth and deterministic reuse order) or the next
/// virgin slot (sequential bump pointer). deallocate() pushes the block's
/// index into the free ring without invoking ~T(), so T must be trivially
/// destructible. Exhaustion terminates in every build mode.
template <typename T>
class MemPool final {
    static_assert(std::is_trivially_destructible_v<T>,
                  "MemPool never calls destructors; T must be trivially destructible");

  public:
    explicit MemPool(std::size_t num_elems)
            : capacity_(num_elems) {
        if (num_elems == 0) {
            throw std::invalid_argument("MemPool capacity must be greater than zero");
        }
        if (num_elems > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()) / 2) {
            throw std::bad_alloc();
        }
        store_.resize(num_elems);
        data_ = store_.data();
        const std::size_t ring_size = std::bit_ceil(num_elems);
        free_ring_.resize(ring_size, 0);
        free_ring_data_ = free_ring_.data();
        free_mask_ = ring_size - 1;
        in_use_.assign(num_elems, 0);
        in_use_data_ = in_use_.data();
    }

    /// Allocate a new object of type T in O(1) time via placement new.
    template <typename... Args>
    T* allocate(Args&&... args) noexcept {
        std::size_t index = 0;
        if (free_head_ != free_tail_) {
            index = free_ring_data_[free_head_ & free_mask_];
            ++free_head_;
        } else if (LIKELY(virgin_next_ < capacity_)) {
            index = virgin_next_++;
        } else {
            FATAL("Memory pool out of space.");
        }
        ASSERT(in_use_data_[index] == 0,
               "Expected free ObjectBlock at index:" + std::to_string(index));
        in_use_data_[index] = 1;
        return new (data_ + index) T(std::forward<Args>(args)...);
    }

    /// Return the object back to the pool in O(1) time. The destructor is not
    /// called for the object.
    auto deallocate(T* elem) noexcept -> void {
        const auto diff = elem - data_;
        ASSERT(diff >= 0 && static_cast<std::size_t>(diff) < capacity_,
               "Element being deallocated does not belong to this memory pool.");
        const auto elem_index = static_cast<std::size_t>(diff);
        ASSERT(in_use_data_[elem_index] != 0,
               "Expected in-use ObjectBlock at index:" + std::to_string(elem_index));
        in_use_data_[elem_index] = 0;
        free_ring_data_[free_tail_ & free_mask_] = static_cast<std::uint32_t>(elem_index);
        ++free_tail_;
    }

    /// Reset all pool slots to virgin state in O(1) time without touching block
    /// storage. Valid only when the caller has discarded all live pointers.
    auto reset() noexcept -> void {
        if (virgin_next_ > 0) {
            std::fill_n(in_use_data_, virgin_next_, std::uint8_t{0});
        }
        virgin_next_ = 0;
        free_head_ = 0;
        free_tail_ = 0;
    }

    MemPool() = delete;
    MemPool(const MemPool&) = delete;
    MemPool(MemPool&&) = delete;
    MemPool& operator=(const MemPool&) = delete;
    MemPool& operator=(MemPool&&) = delete;

  private:
    std::vector<T, CacheLineAlignedAllocator<T>> store_;
    T* data_ = nullptr;
    std::size_t capacity_ = 0;
    std::size_t virgin_next_ = 0;

    std::vector<std::uint32_t, CacheLineAlignedAllocator<std::uint32_t>> free_ring_;
    std::uint32_t* free_ring_data_ = nullptr;
    std::size_t free_mask_ = 0;
    std::size_t free_head_ = 0;
    std::size_t free_tail_ = 0;

    std::vector<std::uint8_t> in_use_;
    std::uint8_t* in_use_data_ = nullptr;
};

}  // namespace Common
