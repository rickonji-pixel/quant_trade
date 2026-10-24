#pragma once

#include <cstdint>
#include <limits>

#include "account.h"
#include "order.h"

struct OrderLimits {
  std::int64_t max_order_quantity{0}; // 单笔最大数量
  std::int64_t max_position{0};       // 买入后的最大持仓
  std::int64_t buy_quantity_step{0};  // 买入数量必须是它的整数倍
  std::int64_t price_tick{0};         // 最小报价单位
  std::int64_t fee_reserve{-1};       // 本次订单需要[额外]预留的费用

  [[nodiscard]] bool valid() const noexcept {
    return max_order_quantity > 0 && max_position >= 0 &&
           buy_quantity_step > 0 && price_tick > 0 && fee_reserve >= 0;
  }
};

enum class PrepareError : std::uint8_t {
  None,
  InvalidLimits,        // 下单约束配置无效
  InvalidAccount,       // 账户状态不满足内部约束
  InvalidOrder,         // 编号、方向、数量或价格无效
  QuantityLimit,        // 超过单笔数量上限
  QuantityStep,         // 买入数量不符合数量步长
  PriceTick,            // 价格不符合最小报价单位
  PositionLimit,        // 买入后超过持仓上限
  InsufficientCash,     // 可用现金不足
  InsufficientPosition, // 可卖持仓不足
  AmountOverflow,       // 金额无法用当前整数类型表示
};

struct PrepareResult {
  PrepareError error{PrepareError::InvalidOrder};
  AccountState account{};
  Order order{};
};

// 下单准备
[[nodiscard]] PrepareResult prepare_order(const AccountState &account,
                                          const OrderLimits &limits,
                                          std::int64_t id, Side side,
                                          std::int64_t quantity,
                                          std::int64_t limit_price) noexcept;
