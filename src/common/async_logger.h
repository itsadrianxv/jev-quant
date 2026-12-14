#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <charconv>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/lf_queue.h"
#include "common/macros.h"

namespace Common {

enum class LogLevel : std::uint8_t {
    DEBUG,
    INFO,
    WARN,
    ERROR,
};

[[nodiscard]] inline auto logLevelName(LogLevel level) noexcept
        -> std::string_view {
    switch (level) {
        case LogLevel::DEBUG:
            return "DEBUG";
        case LogLevel::INFO:
            return "INFO";
        case LogLevel::WARN:
            return "WARN";
        case LogLevel::ERROR:
            return "ERROR";
    }
    return "UNKNOWN";
}

class AsyncLogger final {
  public:
    static constexpr std::size_t kComponentCapacity = 64;
    static constexpr std::size_t kMessageCapacity = 1024;

    struct LogRecord {
        std::int64_t timestamp_us = 0;
        std::uint16_t message_len = 0;
        LogLevel level = LogLevel::INFO;
        alignas(16) std::array<char, kMessageCapacity> message{};
    };

  private:
    struct ProducerState {
        ProducerState(std::string component_name, std::filesystem::path path,
                                    std::size_t queue_capacity)
                : component(std::move(component_name)), queue(queue_capacity) {
            if (component.empty() || component.size() >= kComponentCapacity) {
                throw std::invalid_argument("Invalid logger component name");
            }
            file.open(path, std::ios::out | std::ios::trunc);
            if (!file.is_open()) {
                throw std::runtime_error("Could not open logger output file: " +
                                                                  path.string());
            }
        }

        std::string component;
        LFQueue<LogRecord> queue;
        std::ofstream file;
        std::atomic<bool> bound{false};
    };

  public:
    class ProducerHandle final {
      public:
        ProducerHandle() = delete;
        ProducerHandle(const ProducerHandle&) = delete;
        ProducerHandle& operator=(const ProducerHandle&) = delete;
        ProducerHandle(ProducerHandle&& other) noexcept
                : state_(std::exchange(other.state_, nullptr)),
                    owner_token_(std::exchange(other.owner_token_, 0)),
                    owner_logger_(std::exchange(other.owner_logger_, nullptr)) {}
        ProducerHandle& operator=(ProducerHandle&& other) noexcept {
            if (this != &other) {
                state_ = std::exchange(other.state_, nullptr);
                owner_token_ = std::exchange(other.owner_token_, 0);
                owner_logger_ = std::exchange(other.owner_logger_, nullptr);
            }
            return *this;
        }

        /// A formatting cursor that appends text into fixed-capacity
        /// character storage without heap allocation. Appends past the
        /// capacity are dropped, so a formatted line is at most truncated,
        /// never overrun. Nonempty storage is kept NUL-terminated after
        /// every append; zero capacity never accesses storage.
        /// A MessageBuilder is created locally per logFixed() call; its
        /// storage pointer, capacity, and cursor live here, not in the
        /// ProducerHandle.
        class MessageBuilder final {
          public:
            MessageBuilder(char* storage, std::size_t capacity) noexcept
                    : start_(storage),
                      ptr_(capacity != 0 ? storage : nullptr),
                      end_(capacity != 0 ? storage + capacity - 1 : nullptr) {
                if (LIKELY(ptr_ != nullptr)) {
                    *ptr_ = '\0';
                }
            }

            auto append(std::string_view text) noexcept -> MessageBuilder& {
                if (UNLIKELY(ptr_ == nullptr)) {
                    return *this;
                }
                const auto remaining = static_cast<std::size_t>(end_ - ptr_);
                const auto len = text.size();
                if (UNLIKELY(len > remaining)) {
                    return appendTruncated(text);
                }
                if (LIKELY(len != 0)) {
                    std::memcpy(ptr_, text.data(), len);
                    ptr_ += len;
                    *ptr_ = '\0';
                }
                return *this;
            }

            template <typename Integral>
                requires std::is_integral_v<Integral>
            auto append(Integral value) noexcept -> MessageBuilder& {
                if (UNLIKELY(ptr_ == nullptr)) {
                    return *this;
                }
                if constexpr (std::is_same_v<Integral, bool>) {
                    if (LIKELY(ptr_ < end_)) {
                        *ptr_++ = value ? '1' : '0';
                        *ptr_ = '\0';
                    }
                    return *this;
                } else {
                    using Unsigned = std::make_unsigned_t<Integral>;
                    bool negative = false;
                    Unsigned u = 0;
                    if constexpr (std::is_signed_v<Integral>) {
                        if (value < 0) {
                            negative = true;
                            u = static_cast<Unsigned>(0) - static_cast<Unsigned>(value);
                        } else {
                            u = static_cast<Unsigned>(value);
                        }
                    } else {
                        u = value;
                    }
                    if (LIKELY(u < 10 && !negative && ptr_ < end_)) {
                        *ptr_++ = static_cast<char>('0' + u);
                        *ptr_ = '\0';
                        return *this;
                    }
                    // 24 bytes for digits plus 24 zero-initialized slack bytes so
                    // fixed-width 8/16/24-byte copies from p never read out-of-bounds
                    // or uninitialized memory and never call glibc memcpy.
                    char buf[48];
                    std::memset(buf + 24, 0, 24);
                    char* const buf_end = buf + 24;
                    char* p = buf_end;
                    while (u >= 100) {
                        const auto idx = static_cast<std::size_t>((u % 100) * 2);
                        u /= 100;
                        p -= 2;
                        p[0] = kDigits200[idx];
                        p[1] = kDigits200[idx + 1];
                    }
                    if (u >= 10) {
                        const auto idx = static_cast<std::size_t>(u * 2);
                        p -= 2;
                        p[0] = kDigits200[idx];
                        p[1] = kDigits200[idx + 1];
                    } else {
                        *--p = static_cast<char>('0' + u);
                    }
                    if (negative) {
                        *--p = '-';
                    }
                    const auto len = static_cast<std::size_t>(buf_end - p);
                    const auto remaining = static_cast<std::size_t>(end_ - ptr_);
                    if (LIKELY(remaining >= 24)) {
                        if (LIKELY(len <= 8)) {
                            std::memcpy(ptr_, p, 8);
                        } else {
                            std::memcpy(ptr_, p, 16);
                            if (UNLIKELY(len > 16)) {
                                std::memcpy(ptr_ + 16, p + 16, 8);
                            }
                        }
                        ptr_ += len;
                        *ptr_ = '\0';
                        return *this;
                    }
                    return append(std::string_view(p, len));
                }
            }

            [[nodiscard]] auto length() const noexcept -> std::size_t {
                return ptr_ != nullptr ? static_cast<std::size_t>(ptr_ - start_) : 0;
            }

          private:
            [[gnu::noinline, gnu::cold]] auto appendTruncated(
                    std::string_view text) noexcept -> MessageBuilder& {
                const auto remaining = static_cast<std::size_t>(end_ - ptr_);
                if (remaining != 0) {
                    std::memcpy(ptr_, text.data(), remaining);
                    ptr_ += remaining;
                    *ptr_ = '\0';
                }
                return *this;
            }

            static constexpr char kDigits200[201] =
                    "0001020304050607080910111213141516171819"
                    "2021222324252627282930313233343536373839"
                    "4041424344454647484950515253545556575859"
                    "6061626364656667686970717273747576777879"
                    "8081828384858687888990919293949596979899";

            char* start_;
            char* ptr_;
            char* end_;
        };

        /// Copy a message into a queue slot in place, without building an
        /// intermediate record on the stack.
        auto log(LogLevel level, std::string_view message) noexcept -> void {
            if (UNLIKELY(state_ == nullptr)) {
                return;
            }
            const auto tid = currentThreadToken();
            if (UNLIKELY(owner_token_ != tid)) {
                if (owner_token_ != 0) {
                    return;
                }
                bindToCurrentThread();
                if (UNLIKELY(owner_token_ != tid)) {
                    return;
                }
            }
            auto* slot = state_->queue.tryGetNextToWriteTo();
            if (UNLIKELY(slot == nullptr)) {
                return;
            }

            slot->timestamp_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                        std::chrono::system_clock::now().time_since_epoch())
                                        .count();
            slot->level = level;
            const auto count =
                    message.size() < kMessageCapacity - 1 ? message.size() : kMessageCapacity - 1;
            if (LIKELY(count != 0)) {
                std::memcpy(slot->message.data(), message.data(), count);
            }
            slot->message[count] = '\0';
            slot->message_len = static_cast<std::uint16_t>(count);
            state_->queue.updateWriteIndex();
        }

        /// Format a message directly into the fixed record storage. Unlike
        /// log(), the formatter builds the text with a MessageBuilder
        /// instead of a std::string, so the call performs no heap
        /// allocation. The formatter runs synchronously on the calling
        /// thread and must not retain the builder.
        template <typename Formatter>
        auto logFixed(LogLevel level, Formatter&& formatter) noexcept -> void {
            if (UNLIKELY(state_ == nullptr)) {
                return;
            }
            const auto tid = currentThreadToken();
            if (UNLIKELY(owner_token_ != tid)) {
                if (owner_token_ != 0) {
                    return;
                }
                bindToCurrentThread();
                if (UNLIKELY(owner_token_ != tid)) {
                    return;
                }
            }
            auto* slot = state_->queue.tryGetNextToWriteTo();
            if (UNLIKELY(slot == nullptr)) {
                return;
            }

            slot->timestamp_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                        std::chrono::system_clock::now().time_since_epoch())
                                        .count();
            slot->level = level;
            MessageBuilder builder(slot->message.data(), kMessageCapacity);
            formatter(builder);
            slot->message_len = static_cast<std::uint16_t>(builder.length());
            state_->queue.updateWriteIndex();
        }

        auto bindToCurrentThread() noexcept -> void {
            if (state_ == nullptr || owner_token_ != 0) {
                return;
            }
            owner_token_ = currentThreadToken();
            if (owner_logger_ != nullptr) {
                std::scoped_lock lock(owner_logger_->mutex_);
                state_->bound.store(true, std::memory_order_release);
                owner_logger_->binding_cv_.notify_all();
            } else {
                state_->bound.store(true, std::memory_order_release);
            }
        }

      private:
        friend class AsyncLogger;

        explicit ProducerHandle(ProducerState* state, AsyncLogger* owner_logger)
                : state_(state), owner_logger_(owner_logger) {}

        static auto currentThreadToken() noexcept -> std::uint64_t {
            static std::atomic<std::uint64_t> next_token{1};
            thread_local const std::uint64_t token =
                    next_token.fetch_add(1, std::memory_order_relaxed);
            return token;
        }

        ProducerState* state_ = nullptr;
        std::uint64_t owner_token_ = 0;
        AsyncLogger* owner_logger_ = nullptr;
    };

    AsyncLogger(std::filesystem::path output_directory,
                            std::size_t queue_capacity,
                            std::chrono::milliseconds poll_interval)
            : output_directory_(std::move(output_directory)),
                queue_capacity_(queue_capacity),
                poll_interval_(poll_interval) {
        if (queue_capacity_ == 0 || poll_interval_.count() < 0) {
            throw std::invalid_argument("Invalid logger configuration");
        }
        std::filesystem::create_directories(output_directory_);
    }

    ~AsyncLogger() { stop(); }

    AsyncLogger() = delete;
    AsyncLogger(const AsyncLogger&) = delete;
    AsyncLogger& operator=(const AsyncLogger&) = delete;

    auto registerProducer(std::string component, std::string file_name)
            -> ProducerHandle {
        std::scoped_lock lock(mutex_);
        if (stopped_) {
            throw std::logic_error("Cannot register logger producer after stop");
        }
        auto path = output_directory_ / std::move(file_name);
        auto state = std::make_unique<ProducerState>(
                std::move(component), std::move(path), queue_capacity_);
        auto* state_ptr = state.get();
        producers_.push_back(std::move(state));
        return ProducerHandle(state_ptr, this);
    }

    auto waitForProducerBindings(std::size_t expected_producers,
                                 std::chrono::milliseconds timeout) -> void {
        // TODO: Return binding completion status so callers can detect timeouts.
        std::unique_lock lock(mutex_);
        binding_cv_.wait_for(lock, timeout, [this, expected_producers] {
            if (producers_.size() != expected_producers) {
                return false;
            }
            for (const auto& producer : producers_) {
                if (!producer->bound.load(std::memory_order_acquire)) {
                    return false;
                }
            }
            return true;
        });
    }

    /// Start once. Calls while running are no-ops; calls after stop throw.
    auto start() -> void {
        std::scoped_lock lock(mutex_);
        if (stopped_) {
            throw std::logic_error("Cannot restart logger after stop");
        }
        if (started_) {
            return;
        }
        started_ = true;
        running_.store(true, std::memory_order_release);
        worker_ = std::jthread([this] { run(); });
    }

    auto stop() noexcept -> void {
        {
            std::scoped_lock lock(mutex_);
            if (!started_ || stopped_) {
                return;
            }
            stopped_ = true;
            running_.store(false, std::memory_order_release);
        }
        if (worker_.joinable()) {
            worker_.join();
        }
        for (auto& producer : producers_) {
            producer->file.close();
        }
        started_ = false;
    }

  private:
    auto run() noexcept -> void {
        while (running_.load(std::memory_order_acquire)) {
            drain();
            std::this_thread::sleep_for(poll_interval_);
        }
        do {
            drain();
        } while (hasPendingRecords());
    }

    auto drain() noexcept -> void {
        std::scoped_lock lock(mutex_);
        char line_buf[kComponentCapacity + kMessageCapacity + 64];
        for (auto& producer : producers_) {
            bool drained = false;
            const auto& component = producer->component;
            while (const auto* record = producer->queue.getNextToRead()) {
                char* p = line_buf;
                const auto ts = std::to_chars(p, line_buf + 32, record->timestamp_us);
                p = ts.ptr;
                *p++ = ' ';
                *p++ = '[';
                const auto lvl = logLevelName(record->level);
                std::memcpy(p, lvl.data(), lvl.size());
                p += lvl.size();
                *p++ = ']';
                *p++ = ' ';
                *p++ = '[';
                std::memcpy(p, component.data(), component.size());
                p += component.size();
                *p++ = ']';
                *p++ = ' ';
                const auto msg_len = record->message_len;
                if (msg_len != 0) {
                    std::memcpy(p, record->message.data(), msg_len);
                    p += msg_len;
                }
                *p++ = '\n';
                producer->file.write(line_buf, static_cast<std::streamsize>(p - line_buf));
                producer->queue.updateReadIndex();
                drained = true;
            }
            if (drained) {
                producer->file.flush();
            }
        }
    }

    [[nodiscard]] auto hasPendingRecords() const noexcept -> bool {
        std::scoped_lock lock(mutex_);
        for (const auto& producer : producers_) {
            if (producer->queue.size() != 0) {
                return true;
            }
        }
        return false;
    }

    std::filesystem::path output_directory_;
    std::size_t queue_capacity_;
    std::chrono::milliseconds poll_interval_;
    std::vector<std::unique_ptr<ProducerState>> producers_;
    std::jthread worker_;
    std::atomic<bool> running_{false};
    mutable std::mutex mutex_;
    std::condition_variable binding_cv_;
    bool started_ = false;
    bool stopped_ = false;
};

}  // namespace Common
