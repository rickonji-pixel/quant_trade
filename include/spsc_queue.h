#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <type_traits>

template <class Message, std::size_t SlotCount> class SpscQueue {
  static_assert(SlotCount > 1);
  static_assert(std::is_trivially_copyable_v<Message>);
  static_assert(std::atomic<std::size_t>::is_always_lock_free);
  static_assert((SlotCount & (SlotCount - 1)) == 0,
                "slot cnt must be power of two");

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

  bool push(const Message &msg) {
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

  bool pop(Message &msg) {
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