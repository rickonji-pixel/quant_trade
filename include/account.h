#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

struct AccountState {
  // 可用现金 = cash - reserved_cash
  std::int64_t cash{0};
  std::int64_t reserved_cash{0}; // 为活动订单预留的现金

  std::int64_t position{0};           // 总持仓量
  std::int64_t available_position{0}; // 当前可用于新卖单的股数
  std::int64_t reserved_position{0};  // 已为活动卖单预留的股数

  [[nodiscard]] bool valid() const noexcept {
    return cash >= 0 && reserved_cash >= 0 && reserved_cash <= cash &&
           position >= 0 && available_position >= 0 &&
           available_position <= position && reserved_position >= 0 &&
           reserved_position <= position - available_position;
  }
};

static_assert(std::is_trivially_copyable_v<AccountState>);