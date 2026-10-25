#pragma once

#include "order_state.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

// 句柄由槽位编号和代际编号组成；只能交回产生它的那个订单池。
struct OrderHandle {
  std::size_t index{std::numeric_limits<std::size_t>::max()};
  std::uint64_t generation{0};
  bool operator==(const OrderHandle &) const = default;
};

// 用户手写的固定容量订单池：数组槽位 + 空闲编号栈。
// 要求：固定容量、不覆盖活动订单、复用时旧句柄失效。
// 订单编号是否合法、是否重复及编号查找由 Engine 负责。
// 只由一个交易线程访问；运行中不为每次申请/归还分配堆内存。
// 模板实现需放在这个头文件中，或放在由本文件包含的实现文件中。
template <std::size_t Capacity> class BasicOrderPool {
  static_assert(Capacity > 0);

  struct Slot {
    OrderEntry entry{};
    std::uint64_t generation{1};
    // 被占用的
    bool occupied{false};
  };

public:
  static constexpr std::size_t capacity = Capacity;

  BasicOrderPool() noexcept {
    for (std::size_t i = 0; i < Capacity; ++i) {
      free_slots_[i] = Capacity - i - 1;
    }
  };

  BasicOrderPool(const BasicOrderPool &) = delete;
  BasicOrderPool &operator=(const BasicOrderPool &) = delete;
  BasicOrderPool(BasicOrderPool &&) = delete;
  BasicOrderPool &operator=(BasicOrderPool &&) = delete;

  // 容量不足时返回 nullopt；只负责存放订单，不检查业务编号。
  [[nodiscard]] std::optional<OrderHandle> acquire(const Order &order) {
    if (free_count_ == 0)
      return std::nullopt;
    const auto index = free_slots_[--free_count_];
    auto &slot = slots_[index];

    slot.entry = OrderEntry{.order = order};
    slot.occupied = true;
    ++active_count_;

    return OrderHandle{index, slot.generation};
  }

  // 校验槽位与代际编号；非法、已归还或已复用的句柄返回 nullptr
  [[nodiscard]] OrderEntry *get(OrderHandle handle) {
    if (handle.index >= Capacity)
      return nullptr;

    auto &slot = slots_[handle.index];
    if (!slot.occupied || slot.generation != handle.generation) {
      return nullptr;
    }

    return &slot.entry;
  }

  [[nodiscard]]
  const OrderEntry *get(OrderHandle handle) const noexcept {
    if (handle.index >= Capacity)
      return nullptr;

    const auto &slot = slots_[handle.index];
    if (!slot.occupied || slot.generation != handle.generation) {
      return nullptr;
    }

    return &slot.entry;
  }

  // 只归还当前有效句柄；重复归还或旧句柄不能伤及其他订单。
  [[nodiscard]] bool release(OrderHandle handle) {
    if (!get(handle))
      return false;

    auto &slot = slots_[handle.index];
    slot.occupied = false;
    --active_count_;

    if (slot.generation == std::numeric_limits<std::uint64_t>::max()) {
      return true;
    }

    ++slot.generation;

    free_slots_[free_count_++] = handle.index;
    return true;
  };

  [[nodiscard]]
  std::size_t get_size() const noexcept {
    return active_count_;
  }

  [[nodiscard]]
  std::size_t get_free_count() const noexcept {
    return free_count_;
  }

private:
  std::array<Slot, Capacity> slots_{};
  std::array<std::size_t, Capacity> free_slots_{};

  std::size_t free_count_{Capacity};
  std::size_t active_count_{0};
};

using OrderPool = BasicOrderPool<64>;
