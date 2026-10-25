#pragma once

#include <array>
#include <cstddef>
#include <type_traits>

// 用户手写的固定容量环形队列；容量必须是正的 2 的幂。
// 交易线程内部使用，不跨线程，不需要原子变量。
// 满时拒绝写入；空时不能弹出；get_front 的指针不能在弹出该元素后继续使用。
template <class T, std::size_t Capacity>
class LocalQueue {
  static_assert(Capacity > 0);
  static_assert(std::is_nothrow_copy_assignable_v<T>);
  static_assert((Capacity & (Capacity - 1)) == 0,
                "Capacity must be a power of two");

 public:
  [[nodiscard]] bool push(const T& value) {
    if (get_full()) {
      return false;
    }

    const auto write = (head_idx_ + size_) & (Capacity - 1);
    items_[write] = value;
    size_++;
    return true;
  };

  [[nodiscard]] T* get_front() noexcept {
    return size_ == 0 ? nullptr : &items_[head_idx_];
  }

  [[nodiscard]] const T* get_front() const noexcept {
    return size_ == 0 ? nullptr : &items_[head_idx_];
  }

  bool pop_front() noexcept {
    if (size_ >= 1) {
      head_idx_ = (head_idx_ + 1) % Capacity;
      size_--;
      return true;
    }

    return false;
  }

  // 取消最新加入的一项，供保存请求未能发布时撤回本次登记。
  [[nodiscard]] bool pop_back() noexcept {
    if (size_ >= 1) {
      size_--;
      return true;
    }
    return false;
  }

  [[nodiscard]] std::size_t get_size() const noexcept { return size_; }

  [[nodiscard]] bool get_full() const noexcept { return size_ == Capacity; }

 private:
  std::array<T, Capacity> items_{};
  std::size_t head_idx_{ 0 };
  std::size_t size_{ 0 };
};
