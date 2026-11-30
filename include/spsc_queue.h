#pragma once

#include <sys/socket.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

template <class Message, std::size_t SlotCount>
class SpscQueue {
    static_assert(SlotCount > 1);
    static_assert(std::is_trivially_copyable_v<Message>);
    static_assert(std::atomic<std::size_t>::is_always_lock_free);
    static_assert((SlotCount & (SlotCount - 1)) == 0, "slot cnt must be power of two");

    static constexpr std::size_t cache_line_size = 128;
    static constexpr std::size_t slot_mask = SlotCount - 1;

    std::array<Message, SlotCount> items_{};
    alignas(cache_line_size) std::atomic<std::size_t> write_index_{0};
    alignas(cache_line_size) std::atomic<std::size_t> read_index_{0};

   public:
    // bool push(const Message &msg) {
    //   auto write = write_index_.load(std::memory_order_relaxed);
    //   const auto next = (write + 1) & slot_mask;

    //   if (next == read_index_.load(std::memory_order_acquire)) {
    //     return false;
    //   }

    //   items_[write] = msg;
    //   write_index_.store(next, std::memory_order_release);
    //   return true;
    // }

    bool push(const Message& msg) {
        auto write = write_index_.load(std::memory_order_relaxed);
        auto read = read_index_.load(std::memory_order_acquire);
        // 队列已满
        if (write - read >= SlotCount) {
            return false;
        }

        items_[write & slot_mask] = msg;
        write_index_.store(write + 1, std::memory_order_release);
        return true;
    }

    // bool pop(Message &msg) {
    //   const auto read = read_index_.load(std::memory_order_relaxed);
    //   auto next = (read + 1) & slot_mask;

    //   if (read == write_index_.load(std::memory_order_acquire)) {
    //     return false;
    //   }

    //   msg = items_[read];
    //   read_index_.store(next, std::memory_order_release);
    //   return true;
    // }

    bool pop(Message& msg) {
        const auto read = read_index_.load(std::memory_order_relaxed);
        auto write = write_index_.load(std::memory_order_acquire);
        // 队列为空
        if (read == write) {
            return false;
        }

        msg = items_[read & slot_mask];
        read_index_.store(read + 1, std::memory_order_release);
        return true;
    }
};

template <class Message, std::size_t Capacity>
class MpscQueue1 {
    static_assert((Capacity & (Capacity - 1) == 0), "power of 2");

   public:
    MpscQueue1() : buf_(Capacity), ready_index_(Capacity) {}

    MpscQueue1(const MpscQueue1& other) = delete;
    MpscQueue1(MpscQueue1&& other) = delete;
    MpscQueue1& operator=(const MpscQueue1& other) = delete;
    MpscQueue1& operator=(MpscQueue1&& other) = delete;

    bool push(const Message& msg) {
        std::uint64_t write;
        for (;;) {
            write = write_index_.load(std::memory_order_relaxed);
            auto read = read_index_.load(std::memory_order_acquire);
            if (write - read >= Capacity) {
                return false;
            }
            bool succ = write_index_.compare_exchange_weak(
                write, write + 1, std::memory_order_relaxed, std::memory_order_relaxed
            );
            if (succ) {
                break;
            }
        }

        buf_[write & mask] = msg;
        ready_index_[write & mask].store(true, std::memory_order_relaxed);
        return true;
    }

    bool pop(Message& msg) {
        auto read = read_index_.load(std::memory_order_relaxed);

        auto pos = read & mask;
        if (!ready_index_[pos].load(std::memory_order_acquire)) {
            return false;
        }

        msg = buf_[pos];
        read_index_.store(read + 1, std::memory_order_release);
        ready_index_[pos].store(false, std::memory_order_release);
        return true;
    }

   private:
    std::size_t mask = Capacity - 1;
    alignas(64) std::atomic<std::uint64_t> write_index_{0};
    alignas(64) std::atomic<std::uint64_t> read_index_{0};
    std::vector<std::atomic<bool>> ready_index_;

    std::vector<Message> buf_;
};

template <class Msg, std::size_t Capacity>
class SpscQueue2 {
    static_assert((Capacity & (Capacity - 1)) == 0, "power of 2");

   public:
    SpscQueue2() = default;

    SpscQueue2(const SpscQueue2&) = delete;

   public:
    bool push(const Msg& msg) {
        auto write = write_index_.load(std::memory_order_relaxed);
        auto read = read_index_.load(std::memory_order_acquire);

        if (write - read >= Capacity) {
            return false;
        }

        buf_[write & mask] = msg;
        write_index_.store(write + 1, std::memory_order_release);
        return true;
    }

    bool pop(Msg& msg) {
        auto read = read_index_.load(std::memory_order_relaxed);
        auto write = write_index_.load(std::memory_order_acquire);

        if (read == write) {
            return false;
        }

        msg = buf_[read & mask];
        read_index_.store(read + 1, std::memory_order_release);
        return true;
    }

   private:
    std::size_t mask = Capacity - 1;
    std::array<Msg, Capacity> buf_;
    alignas(128) std::atomic<std::uint64_t> read_index_;
    alignas(128) std::atomic<std::uint64_t> write_index_;
};

template <class Msg, std::size_t Capacity>
class Spsc3 {
    static_assert(Capacity & (Capacity - 1) == 0, "power of 2");

    std::size_t mask = Capacity - 1;
    std::atomic<std::size_t> write_idx_{0};
    std::atomic<std::size_t> read_idx_{0};
    std::array<Msg, Capacity> buf_;

   public:
    Spsc3() = default;
    Spsc3(const Spsc3& o) = delete;

    bool push(const Msg& msg) {
        auto write = write_idx_.load(std::memory_order_relaxed);
        auto read = read_idx_.load(std::memory_order_acquire);

        if (write - read >= Capacity) {
            return false;
        }

        buf_[write & mask] = msg;
        write_idx_.store(write + 1, std::memory_order_release);
        return true;
    }

    bool pop(Msg& msg) {
        auto read = read_idx_.load(std::memory_order_relaxed);
        auto write = write_idx_.load(std::memory_order_acquire);

        if (write == read) {
            return false;
        }

        msg = buf_[read & mask];
        read_idx_.store(read + 1, std::memory_order_release);
        return true;
    }
};