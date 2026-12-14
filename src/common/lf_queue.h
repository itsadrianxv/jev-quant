#pragma once

#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <exception>
#include <new>
#include <stdexcept>
#include <utility>
#include <vector>

#include "common/macros.h"

namespace Common {

inline constexpr std::size_t kCacheLineSize = 64;

/// Cache-line aligned allocator for contiguous buffers (avoids split cache-line
/// accesses and false sharing across heap neighbors).
template <typename T>
struct CacheLineAlignedAllocator {
    using value_type = T;
    static constexpr std::size_t kAlignment =
            alignof(T) > kCacheLineSize ? alignof(T) : kCacheLineSize;

    CacheLineAlignedAllocator() noexcept = default;
    template <typename U>
    constexpr CacheLineAlignedAllocator(const CacheLineAlignedAllocator<U>&) noexcept {}

    [[nodiscard]] T* allocate(std::size_t count) {
        if (count > static_cast<std::size_t>(-1) / sizeof(T)) {
            throw std::bad_array_new_length();
        }
        return static_cast<T*>(
                ::operator new(count * sizeof(T), std::align_val_t{kAlignment}));
    }

    void deallocate(T* ptr, std::size_t) noexcept {
        ::operator delete(ptr, std::align_val_t{kAlignment});
    }

    template <typename U>
    bool operator==(const CacheLineAlignedAllocator<U>&) const noexcept {
        return true;
    }
    template <typename U>
    bool operator!=(const CacheLineAlignedAllocator<U>&) const noexcept {
        return false;
    }
};

/// A bounded single-producer/single-consumer ring queue.
///
/// The producer owns the write side and the consumer owns the read side. The
/// queue pre-allocates a 64-byte-aligned power-of-two backing ring at
/// construction time while enforcing the exact user-requested capacity.
///
/// Producer and consumer indices live on separate cache lines with local shadow
/// copies of the peer index, eliminating both false sharing and the shared
/// fetch_add/fetch_sub counter bounce on every operation.
template <typename T>
class LFQueue final {
  public:
    explicit LFQueue(std::size_t num_elems) {
        if (num_elems == 0) {
            throw std::invalid_argument("LFQueue capacity must be greater than zero");
        }
        if (num_elems > (std::size_t{1} << 62)) {
            throw std::bad_alloc();
        }
        const std::size_t ring_size = std::bit_ceil(num_elems);
        store_.resize(ring_size);
        data_ = store_.data();
        mask_ = ring_size - 1;
        capacity_ = num_elems;
    }

    LFQueue() = delete;
    LFQueue(const LFQueue&) = delete;
    LFQueue& operator=(const LFQueue&) = delete;
    LFQueue(LFQueue&&) = delete;
    LFQueue& operator=(LFQueue&&) = delete;

    /// Return the next writable slot, or nullptr when the queue is full.
    T* tryGetNextToWriteTo() noexcept {
        const auto write_idx = write_idx_.load(std::memory_order_relaxed);
        if (UNLIKELY(write_idx - cached_read_idx_ == capacity_)) {
            cached_read_idx_ = read_idx_.load(std::memory_order_acquire);
            if (UNLIKELY(write_idx - cached_read_idx_ == capacity_)) {
                return nullptr;
            }
        }
        return data_ + (write_idx & mask_);
    }

    /// Return the next writable slot. The caller must have capacity available.
    T* getNextToWriteTo() noexcept {
        auto* slot = tryGetNextToWriteTo();
        if (UNLIKELY(slot == nullptr)) {
            std::terminate();
        }
        return slot;
    }

    auto updateWriteIndex() noexcept -> void {
        const auto write_idx = write_idx_.load(std::memory_order_relaxed);
        if (UNLIKELY(write_idx - cached_read_idx_ == capacity_)) {
            cached_read_idx_ = read_idx_.load(std::memory_order_acquire);
            if (UNLIKELY(write_idx - cached_read_idx_ == capacity_)) {
                std::terminate();
            }
        }
        write_idx_.store(write_idx + 1, std::memory_order_release);
    }

    /// Return the next readable slot, or nullptr when the queue is empty.
    const T* getNextToRead() const noexcept {
        const auto read_idx = read_idx_.load(std::memory_order_relaxed);
        if (read_idx == cached_write_idx_) {
            cached_write_idx_ = write_idx_.load(std::memory_order_acquire);
            if (read_idx == cached_write_idx_) {
                return nullptr;
            }
        }
        return data_ + (read_idx & mask_);
    }

    /// Mutable access to the front slot owned exclusively by the single consumer
    /// until updateReadIndex() is called. Avoids copying large queue elements
    /// solely to stamp consumer-side trace timestamps.
    T* getNextToReadMutable() noexcept {
        const auto read_idx = read_idx_.load(std::memory_order_relaxed);
        if (read_idx == cached_write_idx_) {
            cached_write_idx_ = write_idx_.load(std::memory_order_acquire);
            if (read_idx == cached_write_idx_) {
                return nullptr;
            }
        }
        return data_ + (read_idx & mask_);
    }

    auto updateReadIndex() noexcept -> void {
        const auto read_idx = read_idx_.load(std::memory_order_relaxed);
        if (UNLIKELY(read_idx == cached_write_idx_)) {
            cached_write_idx_ = write_idx_.load(std::memory_order_acquire);
            if (UNLIKELY(read_idx == cached_write_idx_)) {
                std::terminate();
            }
        }
        read_idx_.store(read_idx + 1, std::memory_order_release);
    }

    [[nodiscard]] auto size() const noexcept -> std::size_t {
        const auto r = read_idx_.load(std::memory_order_acquire);
        const auto w = write_idx_.load(std::memory_order_acquire);
        const auto diff = w - r;
        return diff > capacity_ ? capacity_ : diff;
    }

    [[nodiscard]] auto capacity() const noexcept -> std::size_t {
        return capacity_;
    }

    [[nodiscard]] auto isFull() const noexcept -> bool {
        return size() == capacity_;
    }

  private:
    // Read-mostly metadata isolated from producer/consumer write lines.
    alignas(kCacheLineSize) T* data_ = nullptr;
    std::size_t mask_ = 0;
    std::size_t capacity_ = 0;
    std::vector<T, CacheLineAlignedAllocator<T>> store_;

    // Producer-owned cache line.
    alignas(kCacheLineSize) std::atomic<std::size_t> write_idx_{0};
    std::size_t cached_read_idx_ = 0;

    // Consumer-owned cache line.
    alignas(kCacheLineSize) std::atomic<std::size_t> read_idx_{0};
    mutable std::size_t cached_write_idx_ = 0;
};

}  // namespace Common
