#include "order_preparation.h"

#include <iostream>
#include <limits>

int main() {
  int failures = 0;

  const auto check = [&failures](bool passed, const char *name) {
    if (!passed) {
      ++failures;
      std::cerr << "失败：" << name << '\n';
    }
  };

  // 初始账户：现金 10000 元（money_scale = 10000，1 元 = 10000 个最小计价单位）
  const AccountState account{
      // 现金余额（含已预留部分），10000 元
      .cash = 10000 * money_scale,
      // 为活动买单预留的现金，初始没有挂单，为 0
      .reserved_cash = 0,
      // 总持仓量，1000 股
      .position = 1000,
      // 其中可用于新卖单的数量，800 股（另 200 股不在可卖范围）
      .available_position = 800,
      // 已为活动卖单预留的数量，初始没有挂单，为 0
      .reserved_position = 0,
  };

  // 下单约束：单笔数量、持仓上限、数量步长、报价单位、费用预留
  const OrderLimits limits{
      // 单笔下单数量上限，1000 股
      .max_order_quantity = 1000,
      // 买入成交后的总持仓上限，2000 股
      .max_position = 2000,
      // 买入数量必须是 100 股的整数倍
      .buy_quantity_step = 100,
      // 价格必须是 0.01 元（100 个最小计价单位）的整数倍
      .price_tick = 100,
      // 每笔订单额外预留的手续费，10 元
      .fee_reserve = 10 * money_scale,
  };

  // 1. 买入只预留现金，不能提前扣款或增加持仓。
  const auto buy =
      prepare_order(account, limits, 1, Side::Buy, 100, 20 * money_scale);

  check(buy.error == PrepareError::None, "合法买单通过");

  check(buy.account.cash == account.cash &&
            buy.account.reserved_cash == 2010 * money_scale &&
            buy.account.position == account.position &&
            buy.account.available_position == account.available_position &&
            buy.account.reserved_position == 0 && buy.account.valid(),
        "买入准备只增加现金预留");

  // 2. 可卖数量已经扣除了已有预留，不能再扣一次。
  auto sell_account = account;
  sell_account.available_position = 700;
  sell_account.reserved_position = 100;

  const auto sell =
      prepare_order(sell_account, limits, 2, Side::Sell, 700, 20 * money_scale);

  check(sell.error == PrepareError::None && sell.account.position == 1000 &&
            sell.account.available_position == 0 &&
            sell.account.reserved_position == 800 &&
            sell.account.cash == account.cash &&
            sell.account.reserved_cash == 10 * money_scale &&
            sell.account.valid(),
        "卖出正确转移可卖数量并预留费用");

  // 3. 现金刚好足够时允许；少一个最小金额单位时拒绝。
  auto exact_cash = account;
  exact_cash.cash = 2010 * money_scale;

  check(prepare_order(exact_cash, limits, 3, Side::Buy, 100, 20 * money_scale)
                .error == PrepareError::None,
        "可用现金刚好足够");

  exact_cash.reserved_cash = 1;

  check(prepare_order(exact_cash, limits, 3, Side::Buy, 100, 20 * money_scale)
                .error == PrepareError::InsufficientCash,
        "已有现金预留必须影响购买能力");

  // 4. 基础交易约束。
  check(prepare_order(account, limits, 4, Side::Buy, 101, 20 * money_scale)
                .error == PrepareError::QuantityStep,
        "买入数量不符合步长时拒绝");

  check(prepare_order(account, limits, 4, Side::Buy, 100, 20 * money_scale + 1)
                .error == PrepareError::PriceTick,
        "价格不符合报价单位时拒绝");

  check(prepare_order(account, limits, 4, Side::Sell, 900, 20 * money_scale)
                .error == PrepareError::InsufficientPosition,
        "不能卖出尚不可卖的持仓");

  auto position_limits = limits;
  position_limits.max_position = account.position;

  check(prepare_order(account, position_limits, 4, Side::Buy, 100,
                      20 * money_scale)
                .error == PrepareError::PositionLimit,
        "达到持仓上限后不能继续买入");

  // 5. 同时覆盖乘法溢出和加费用时的溢出。
  constexpr auto max_amount = std::numeric_limits<std::int64_t>::max();

  const AccountState large_account{.cash = max_amount};

  OrderLimits large_limits{
      .max_order_quantity = 2,
      .max_position = 2,
      .buy_quantity_step = 1,
      .price_tick = 1,
      .fee_reserve = 0,
  };

  check(prepare_order(large_account, large_limits, 5, Side::Buy, 2, max_amount)
                .error == PrepareError::AmountOverflow,
        "数量乘价格溢出时拒绝");

  large_limits.fee_reserve = 1;

  check(prepare_order(large_account, large_limits, 5, Side::Buy, 1, max_amount)
                .error == PrepareError::AmountOverflow,
        "订单金额加费用溢出时拒绝");

  if (failures != 0) {
    std::cerr << failures << " 项检查失败\n";
    return 1;
  }

  std::cout << "下单准备检查全部通过\n";
  return 0;
}