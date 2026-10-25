#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

#include "order_pool.h"

// 交易线程独占的编号索引；与 OrderPool 分工：这里只保存编号与句柄的关联。
// 最大活动项数为 Capacity，桶数为其两倍，插入/查询/删除均不分配堆内存。
template <std::size_t Capacity>
class OrderIndex {
  static_assert(Capacity > 0);
  static_assert((Capacity & (Capacity - 1)) == 0);
  static_assert(Capacity <= std::numeric_limits<std::size_t>::max() / 2);

  struct Entry {
    std::int64_t order_id{ 0 };  // 业务编号必须为正，0 表示空桶。
    OrderHandle handle{};
  };

 public:
  static constexpr std::size_t capacity = Capacity;
  static constexpr std::size_t bucket_count = Capacity * 2;

  // 重复编号、非法句柄或达到容量时拒绝，已有关联保持不变。
  [[nodiscard]] bool insert(std::int64_t order_id,
                            OrderHandle handle) noexcept {
    if (order_id <= 0 || handle.index >= Capacity || handle.generation == 0 ||
        size_ == Capacity) {
      return false;
    }

    auto bucket = get_bucket(order_id);
    for (std::size_t probed = 0; probed < bucket_count; ++probed) {
      auto& entry = entries_[bucket];
      if (entry.order_id == order_id) {
        return false;
      }
      if (entry.order_id == 0) {
        entry = { order_id, handle };
        ++size_;
        return true;
      }
      bucket = (bucket + 1) & bucket_mask;
    }
    return false;
  }

  [[nodiscard]] std::optional<OrderHandle> get_handle(
      std::int64_t order_id) const noexcept {
    const auto bucket = get_entry_index(order_id);
    return bucket ? std::optional<OrderHandle>{ entries_[*bucket].handle }
                  : std::nullopt;
  }

  // 额外校验句柄，防止旧订单的删除动作误删同编号的新关联。
  [[nodiscard]] bool erase(std::int64_t order_id,
                           OrderHandle expected_handle) noexcept {
    const auto bucket = get_entry_index(order_id);
    if (!bucket || entries_[*bucket].handle != expected_handle) {
      return false;
    }

    // 回填删除留下的空位；只移动查找路径经过该空位的元素。
    // 不留下永久删除标记，避免反复撤回订单后探测路径越来越长。
    //
    // 背景：线性探测的查找遇到空桶就停止。如果删除后留个洞，
    // 那些当初"探过这个洞才落座"的元素就再也查不到了，
    // 所以要把探测路径穿过此洞的元素向前搬，填掉洞。
    auto hole = *bucket;
    auto next = (hole + 1) & bucket_mask;
    // 从空位后一个开始逐个检查后续元素，能搬就搬，不能搬就原地不动。
    while (entries_[next].order_id != 0) {
      // home：这个元素的理想桶号，即它当年插入时的探测起点。
      const auto home = get_bucket(entries_[next].order_id);
      // 下面两个距离 = 从 home 沿探测方向走了多少步才到当前位置。
      // 减法结果可能为负，但 & bucket_mask 把回绕情形也算成正确步数
      // （桶号取模回绕与距离取模回绕同步，无符号运算天然处理）。
      const auto distance_to_hole = (hole - home) & bucket_mask;
      const auto distance_to_next = (next - home) & bucket_mask;
      // 判据：空位比元素当前位置更靠近 home，说明空位正好落在
      // 该元素 home→next 的探测路径上——它当年必然探过这个空位，
      // 搬进空位后查找链依然连续，可以搬。
      // 反之空位不在它的探测路径上，搬走会让它自己查不到，只能留在原地。
      if (distance_to_hole < distance_to_next) {
        entries_[hole] = entries_[next];
        hole = next;  // 洞顺移到元素腾出的位置，继续向后处理
      }
      next = (next + 1) & bucket_mask;
    }
    // 扫描停在第一个空桶：后面的元素都不依赖前面的空位，收尾清掉最后一个洞。
    entries_[hole] = {};
    --size_;
    return true;
  }

  [[nodiscard]] std::size_t get_size() const noexcept { return size_; }

 private:
  static constexpr std::size_t bucket_mask = bucket_count - 1;
  std::array<Entry, bucket_count> entries_{};
  std::size_t size_{ 0 };

  // 混合编号的高低位，避免某些固定编号间隔集中落入同一桶。
  [[nodiscard]] static std::size_t get_bucket(std::int64_t order_id) noexcept {
    auto value = static_cast<std::uint64_t>(order_id);
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    value ^= value >> 31;
    return static_cast<std::size_t>(value) & bucket_mask;
  }

  [[nodiscard]] std::optional<std::size_t> get_entry_index(
      std::int64_t order_id) const noexcept {
    if (order_id <= 0) {
      return std::nullopt;
    }

    auto bucket = get_bucket(order_id);
    for (std::size_t probed = 0; probed < bucket_count; ++probed) {
      const auto& entry = entries_[bucket];
      if (entry.order_id == 0) {
        return std::nullopt;
      }
      if (entry.order_id == order_id) {
        return bucket;
      }
      bucket = (bucket + 1) & bucket_mask;
    }
    return std::nullopt;
  }
};
