> 本文保留单订单阶段的学习记录。当前准备/提交见 [多订单实践](04-multiple-orders.md)，成交回报以 [多订单回报实践](05-order-reports.md) 为准。本文是旧单订单示例，不要覆盖当前接口或源码。

# 第二段：按累计回报计算订单与账户的新状态

## 当前分工与完成状态

- 接口 `include/order_report.h` 和测试 `test/order_report_test.cpp` 已准备。
- 使用者亲写 `src/order_report.cpp`，并修改项目的 `CMakeLists.txt`。
- 下方参考实现在临时副本中验证；不表示正式项目已接入此模块。
- 本单元只计算候选状态。Engine 接收回报、候选状态保存、保存成功后释放订单槽位，是下一步连接工作。

## 从一个例子理解本次计算

初始现金 10000 元，持仓 1000 股，其中可卖 800 股。
买入订单为 100 股、限价 20 元，预留费用 10 元，总共预留 2010 元现金。
这里选择“买入后等待结算才可卖”的配置。

| 时刻 | 现金余额 | 预留现金 | 总持仓 | 可卖持仓 |
| --- | ---: | ---: | ---: | ---: |
| 准备完成 | 10000 | 2010 | 1000 | 800 |
| 累计成交40股，金额780元，费用2元 | 9218 | 1208 | 1040 | 800 |
| 再收到同一份回报 | 9218 | 1208 | 1040 | 800 |
| 累计成交100股，金额1980元，费用5元，结束 | 8015 | 0 | 1100 | 800 |

`cash` 是现金余额，含被预留的部分；可用现金为 `cash - reserved_cash`。
第二次有效成交回报只新增 60 股、1200 元成交额、3 元费用。
第一笔成交实际扣 780 元本金，但释放 800 元限价本金预留，20 元价差重新可用。

卖出则注意：下单准备时已经把数量从可卖转入预留。成交时减少总持仓和预留，不能再次扣可卖。
部分成交后撤单，只把尚未成交的预留数量还给可卖持仓，已经成交的部分不能还回去。

## 这个函数接受的协议

`BrokerOrderReport` 是券商适配层归一化的累计快照，包含订单号、累计成交数量、累计成交金额、累计费用和结束标志。
金额不含手续费，使用项目现有的整数金额单位 `money_scale`，不要从累计均价反推成交金额。

- 当前只支持一个活动订单，账户中的全部预留必须属于这一张订单。多活动订单需要独立记录各自预留，不能直接复用本算法清零账户总预留。
- `done=true` 必须表示成交与费用均已完整的最终回报。原始接口若先报结束、后报费用，需要由适配层另行归一化；这里没有实现那种适配。
- 累计数量达到订单数量，不自动代表结束：费用尚未最终确认时仍可 `done=false`，继续保留费用预留；无成交的拒单或撤单也可 `done=true`。
- 与当前状态完全相同的回报返回 `Duplicate`。历史旧回报导致累计值倒退时返回 `CumulativeRegression`，由调用方查询核对，而不是猜它是旧消息还是成交更正。
- 订单结束后出现不同数据、费用超过预留、违反限价等，返回错误。真实成交不会因为函数报错而消失，调用者必须保留回报并暂停核对。
- 买入后能否立刻卖出，由 `BoughtPositionAvailability` 显式传入。`AfterSettlement` 仅表示本函数不增加可卖量；实际结算与释放流程尚未实现。

函数不修改输入、不分配堆内存、不加锁、不访问数据库；只返回候选账户和订单。
`None` 表示候选状态可交给存储，`Duplicate` 表示无须再次记账。它们都不表示已保存。

## 你亲写的实现

在 `src/order_report.cpp` 写入以下完整内容。建议先看新增数量/金额/费用三个差值，再看买卖分支，最后回头看入口校验。

```cpp
#include "order_report.h"

#include <limits>

ReportUpdateResult prepare_order_update(
    const AccountState &account, const Order &order, const BrokerOrderReport &broker_report,
    BoughtPositionAvailability bought_position_availability) noexcept {
  using Error = ReportUpdateError;
  constexpr auto maximum = std::numeric_limits<std::int64_t>::max();

  // 先校验原状态和消息，再做减法，避免负数或异常累计值参与记账。
  if (!account.valid()) return {Error::InvalidAccount};
  if (order.id <= 0 || order.quantity <= 0 || order.limit_price <= 0 ||
      (order.side != Side::Buy && order.side != Side::Sell) ||
      order.filled_quantity < 0 || order.filled_quantity > order.quantity ||
      order.filled_amount < 0 || order.fee < 0 ||
      (order.filled_quantity == 0 && order.filled_amount != 0) ||
      (order.filled_quantity > 0 && order.filled_amount == 0)) {
    return {Error::InvalidOrder};
  }
  if (order.limit_price > maximum / order.quantity)
    return {Error::ArithmeticOverflow};
  if (bought_position_availability != BoughtPositionAvailability::ImmediatelySellable &&
      bought_position_availability != BoughtPositionAvailability::AfterSettlement)
    return {Error::InvalidAvailability};
  if (broker_report.order_id != order.id) return {Error::OrderIdMismatch};
  if (broker_report.cumulative_filled_quantity < 0 ||
      broker_report.cumulative_filled_quantity > order.quantity ||
      broker_report.cumulative_filled_amount < 0 || broker_report.cumulative_fee < 0 ||
      (broker_report.cumulative_filled_quantity == 0 && broker_report.cumulative_filled_amount != 0) ||
      (broker_report.cumulative_filled_quantity > 0 && broker_report.cumulative_filled_amount == 0)) {
    return {Error::InvalidReport};
  }

  const auto previous_limit_amount = order.filled_quantity * order.limit_price;
  if ((order.side == Side::Buy && order.filled_amount > previous_limit_amount) ||
      (order.side == Side::Sell && order.filled_amount < previous_limit_amount))
    return {Error::InvalidOrder};

  // 完全重复的终态也要忽略，所以重复检查放在“订单已结束”检查前。
  if (broker_report.cumulative_filled_quantity == order.filled_quantity &&
      broker_report.cumulative_filled_amount == order.filled_amount &&
      broker_report.cumulative_fee == order.fee && broker_report.done == order.done)
    return {Error::Duplicate, account, order};
  if (order.done) return {Error::OrderAlreadyDone};
  if (broker_report.cumulative_filled_quantity < order.filled_quantity ||
      broker_report.cumulative_filled_amount < order.filled_amount ||
      broker_report.cumulative_fee < order.fee)
    return {Error::CumulativeRegression};

  const auto added_quantity = broker_report.cumulative_filled_quantity - order.filled_quantity;
  const auto added_amount = broker_report.cumulative_filled_amount - order.filled_amount;
  const auto added_fee = broker_report.cumulative_fee - order.fee;
  // 允许单独补报费用；没有新增成交量时，成交金额不能凭空增加。
  if ((added_quantity == 0 && added_amount != 0) ||
      (added_quantity > 0 && added_amount == 0)) return {Error::InvalidReport};
  const auto added_limit_amount = added_quantity * order.limit_price;
  if ((order.side == Side::Buy && added_amount > added_limit_amount) ||
      (order.side == Side::Sell && added_amount < added_limit_amount))
    return {Error::LimitPriceViolation};

  const auto unfilled_quantity = order.quantity - order.filled_quantity;
  auto remaining_fee_reserve = account.reserved_cash;
  if (order.side == Side::Buy) {
    const auto unfilled_limit_amount = unfilled_quantity * order.limit_price;
    if (account.reserved_position != 0 || account.reserved_cash < unfilled_limit_amount)
      return {Error::ReservationMismatch};
    remaining_fee_reserve -= unfilled_limit_amount;
  } else if (account.reserved_position != unfilled_quantity) {
    return {Error::ReservationMismatch};
  }
  if (added_fee > remaining_fee_reserve) return {Error::FeeReserveExceeded};

  ReportUpdateResult result{Error::None, account, order};
  auto &next_account = result.next_account;
  auto &next_order = result.next_order;

  if (order.side == Side::Buy) {
    if (added_quantity > maximum - account.position)
      return {Error::ArithmeticOverflow};
    // 前面的限价和费用检查保证扣款不超过预留，且预留不超过现金。
    next_account.cash -= added_amount;
    next_account.cash -= added_fee;
    next_account.position += added_quantity;
    if (bought_position_availability == BoughtPositionAvailability::ImmediatelySellable)
      next_account.available_position += added_quantity;

    // 现金按实际成交额扣；预留按限价释放，价差因此重新成为可用现金。
    next_account.reserved_cash -= added_limit_amount;
    next_account.reserved_cash -= added_fee;
  } else {
    // 先算净现金变化，避免“先加卖出收入再减费用”的中间值溢出。
    if (added_amount >= added_fee) {
      const auto cash_increase = added_amount - added_fee;
      if (cash_increase > maximum - account.cash) return {Error::ArithmeticOverflow};
      next_account.cash += cash_increase;
    } else {
      next_account.cash -= added_fee - added_amount;
    }
    next_account.position -= added_quantity;
    next_account.reserved_position -= added_quantity;
    next_account.reserved_cash -= added_fee;
    // 卖出准备时已扣可卖数量，成交时不能再扣一次。
  }

  if (broker_report.done) {
    // 全成、撤单或拒单结束订单后，释放没有用掉的预留。
    next_account.reserved_cash = 0;
    if (order.side == Side::Sell) {
      next_account.available_position += next_account.reserved_position;
      next_account.reserved_position = 0;
    }
  }
  next_order.filled_quantity = broker_report.cumulative_filled_quantity;
  next_order.filled_amount = broker_report.cumulative_filled_amount;
  next_order.fee = broker_report.cumulative_fee;
  next_order.done = broker_report.done;

  if (!next_account.valid()) return {Error::ReservationMismatch};
  return result;
}
```

## 你亲写的两处 CMake 配置

第一处：把新实现编进交易核心静态库。

```cmake
add_library(trader_core STATIC
    src/order_preparation.cpp
    src/order_report.cpp
    src/engine.cpp
)
```

`trader_core` 是构建目标名，`STATIC` 表示静态库。源文件里的实现先编译，再供测试和主程序链接。
只写头文件声明不够：如果没有把新 `.cpp` 编进来，调用它的测试会在链接时找不到定义。
参见 [CMake add_library 官方说明](https://cmake.org/cmake/help/latest/command/add_library.html)。

第二处：现有测试循环的列表中加入 `order_report`，保留循环体。

```cmake
foreach(quant_test IN ITEMS order_preparation engine_prepare engine_storage_ack order_report order_pool spsc_queue)
```

这个循环已有四步：`add_executable` 编译测试程序，`target_link_libraries` 链接交易核心，
`add_test` 注册给 CTest，`set_tests_properties` 限制运行超时。
因此加入 `order_report` 后，会使用 `test/order_report_test.cpp` 生成 `order_report_test`，并注册名为 `order_report` 的测试。
`add_test` 负责注册测试，构建测试程序由前面的 `add_executable` 声明，不能把两者混为一谈。
参见 [CMake add_test 官方说明](https://cmake.org/cmake/help/latest/command/add_test.html)。

在项目根目录执行：

```sh
cmake -S . -B build/debug -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build/debug
ctest --test-dir build/debug -R '^order_report$' --output-on-failure
```

第一行让 CMake 读取配置、生成 Ninja 构建文件；第二行调用构建工具编译链接；第三行运行本单元测试。

## 测试与验证范围

参考实现有 440 项检查，其中 396 项覆盖买/卖、两种可卖规则、99 种成交拆分点，以及每批重复送达后最终结果不变。
其余覆盖具体金额、部分成交、撤单、拒单、费用追加、异常回报、超预留、限价和整数溢出。
结果记录：2026-10-24，macOS ARM64 / Apple Clang 21，临时副本的优化构建与地址/未定义行为检测构建通过。
这些测试验证的是本单元的参考实现；使用者亲写后，还要重新编译并验收正式项目。

## 本单元完成后的连接位置

```text
券商累计回报
  → prepare_order_update（本单元，计算候选状态）
  → 保存 StateUpdate 记录（待连接）
  → on_storage_ack 成功后提交正式状态（待扩展）
  → 若订单结束，再归还订单槽位（待连接）
```

订单回报与保存确认之间的连续消息、排队、失败和超时，需要在 Engine 接入时一起处理；当前函数本身不承担这些调度职责。
