#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

inline constexpr std::int64_t money_scale = 10000;

enum class Side : std::uint8_t {
  Buy,
  Sell,
};

struct Order {
  std::int64_t id{0};
  std::int64_t quantity{0};    // 订单数量
  std::int64_t limit_price{0}; // 限价单价格

  std::int64_t filled_quantity{0}; // 已成交数量
  std::int64_t filled_amount{0};   // 已成交金额
  std::int64_t fee{0};             // 成交手续费
  Side side{Side::Buy};

  bool done{false};
};

static_assert(std::is_trivially_copyable_v<Order>);