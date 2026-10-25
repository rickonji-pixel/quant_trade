# 多订单成交回报：记账、保存与终态回收

## 分工与验证范围

本单元的配套已写入源码：累计回报接口、每单预留检查、重复判断、金额溢出检查、保存队列背压、保存回执分流、终态回收辅助函数，以及测试。
`src/order_report.cpp` 的 `apply_report_accounting`、`src/engine.cpp` 的 `publish_order_update` 和 `on_order_report_storage_confirmed` 已由你亲写完成。
之前已经写好的准备订单、准备保存确认、提交券商三个核心函数保留。
CMake 继续由你修改，具体三处见本文末尾。

下方参考此前在临时副本中通过 Debug 与地址/未定义行为检测，各11个测试程序。
本次命名调整后，使用你当前写入的函数体，在临时构建副本中补齐 CMake 登记，Debug 的11个测试程序全部通过，包括真实 SQLite 存储线程；没有替换核心函数体。正式 CMake 仍由你按文末步骤调整。
普通 C++ new/delete 的监测覆盖了准备、部分成交、终态和迟到重复处理，不覆盖 SQLite、真实券商 SDK 或全部分配接口，也不是延迟基准。

## 命名约定

| 含义 | 类型和变量 | 流向 |
| --- | --- | --- |
| 券商给出的订单累计回报 | `BrokerOrderReport broker_report` | 券商 → 交易线程 |
| 本地记账后的账户与本单状态快照 | `StorageSnapshot storage_snapshot` | 交易线程 → 存储线程 |
| 保存成功或失败的确认回执 | `StorageAck ack` | 存储线程 → 交易线程 |

`snapshot` 就是快照，即某个时刻的状态副本。一次快照包含账户和本次涉及的一笔订单，不是全部活动订单的清单。
`confirmed_snapshot_` 表示已收到保存成功确认的快照；`StoragePurpose::ReportAccounting` 表示这次保存的是回报记账结果。

## 先对齐几个字段

仍是一个账户、一个标的，允许同时有多笔买卖订单。

- `BrokerOrderReport` 是适配层整理好的累计回报：`cumulative_filled_quantity` 为累计成交数量，`cumulative_filled_amount` 为累计成交额（不含费用），`cumulative_fee` 为累计费用。
- `done=true` 表示订单已结束，并且最终成交和费用都完整。无成交拒单、部分成交后撤单、全部成交，都可以结束；数量全成而费用还没齐，不能提前设为 true。
- `cash` 是现金余额，包含预留部分。可用现金是 `cash - reserved_cash`。
- `position` 是实际总持仓；`available_position` 是当前可卖数量；卖单准备时已经把数量从可卖转入预留。
- `OrderEntry.reserved_cash/reserved_position` 是本单的预留；`AccountState` 中同名字段是所有单的合计。

现在不支持终态后的成交更正和费用修正自动记账；累计值倒退、超量或费用超预算都会保留回报并暂停核对。适配层需保证每单有序累计值，乱序/逐笔成交不能直接当作本接口输入。
金额在代码里都是 `money_scale` 对应的整数单位；下面表格为了阅读用元。

## 1. 计算本次回报造成的变化

文件：`src/order_report.cpp`，替换 `apply_report_accounting` 的占位体。
包装函数 `prepare_order_update` 已经做好检查并计算 `ReportDelta`：

```cpp
// “新累计值 - 已记录累计值”，得到本次才需要入账的量。
delta.filled_quantity = broker_report.cumulative_filled_quantity - entry.order.filled_quantity;
delta.filled_amount   = broker_report.cumulative_filled_amount   - entry.order.filled_amount;
delta.fee             = broker_report.cumulative_fee             - entry.order.fee;
```

`delta.remaining_fee_reserve` 是这次扣费之前本单尚余的费用预算。
买单：本单现金预留减去“剩余未成交数量 × 限价”；卖单：现金预留本来就只有费用预算。
这里的 `next_*` 都是副本，尚未修改 Engine。

```cpp
ReportUpdateResult apply_report_accounting(
    const AccountState& account, const OrderEntry& entry,
    const BrokerOrderReport& broker_report, const ReportDelta& delta,
    BoughtPositionAvailability availability) noexcept {
  ReportUpdateResult result{ ReportUpdateError::None, account, entry };
  auto& next_account = result.next_account;
  auto& next_entry = result.next_entry;
  const auto& order = entry.order;

  if (order.side == Side::Buy) {
    next_account.cash -= delta.filled_amount + delta.fee;
    next_account.position += delta.filled_quantity;
    if (availability == BoughtPositionAvailability::ImmediatelySellable) {
      next_account.available_position += delta.filled_quantity;
    }
    const auto remaining_quantity = order.quantity - broker_report.cumulative_filled_quantity;
    next_entry.reserved_cash = remaining_quantity * order.limit_price
        + (delta.remaining_fee_reserve - delta.fee);
  } else {
    next_account.cash += delta.filled_amount - delta.fee;
    next_account.position -= delta.filled_quantity;
    next_entry.reserved_cash -= delta.fee;
    next_entry.reserved_position -= delta.filled_quantity;
  }

  if (broker_report.done) {
    // 卖单结束：剩余未成交数量重新成为可卖数量。
    if (order.side == Side::Sell) {
      next_account.available_position += next_entry.reserved_position;
    }
    next_entry.reserved_cash = 0;
    next_entry.reserved_position = 0;
  }
  // 只减去本单消耗/释放的部分，保留其他活动订单的预留。
  next_account.reserved_cash -= entry.reserved_cash - next_entry.reserved_cash;
  next_account.reserved_position -= entry.reserved_position - next_entry.reserved_position;
  next_entry.order.filled_quantity = broker_report.cumulative_filled_quantity;
  next_entry.order.filled_amount = broker_report.cumulative_filled_amount;
  next_entry.order.fee = broker_report.cumulative_fee;
  next_entry.order.done = broker_report.done;
  return result;
}
```

顺着函数读：

1. 复制账户与本单，修改结果副本。输入保持不动，后续保存入队失败时就不会半改账。
2. 买单用本次实际成交额加费用扣现金，按本次成交量增加总持仓。配置为立即可卖才同时增加可卖数量；`AfterSettlement` 这里只表示暂不加可卖，完整结算流程尚未实现。
3. 买单重新算剩余现金预留：剩余未成交数量按限价留钱，再加剩余费用。价格改善所省下的钱可以释放。
4. 卖单增加净收入、减少总持仓、消耗本单预留。可卖数量在准备时已经减过，这里不能再减。
5. 如果结束，卖单把尚未成交的预留数量归还可卖，然后清零本单预留。买单不向 `cash` 加回预留：准备时只是冻结，并没有真的扣走这笔现金。
6. 账户合计只减“本单旧预留 - 本单新预留”。不能把整个账户的预留清零，否则会误放出其他单占用的资源。
7. 最后保存本单最新累计值，下一条回报才能继续做差。

例如 A、B 都买100股、限价20元、费用各预留10元，初始现金10000元、持仓1000股：

| 时刻 | 现金余额 | A预留 | B预留 | 合计预留 | 总持仓 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 两单准备完成 | 10000 | 2010 | 2010 | 4020 | 1000 |
| A累计40股，780元，费用2元 | 9218 | 1208 | 2010 | 3218 | 1040 |
| A剩余60股撤单，费用无变化 | 9218 | 0 | 2010 | 2010 | 1040 |

第一条成交实际扣782元，但 A 的预留减少802元：原本按20元预留的40股本金是800元，实际只花780元，省下的20元也解除预留。
如果下一条是累计100股、1980元、费用5元，则增量为60股、1200元、费用3元，而不是再扣一次1985元。

卖单100股中成交40股后撤单，只归还60股可卖；已经卖掉的40股不能恢复。

## 2. 发布保存请求，再推进工作状态

文件：`src/engine.cpp`，替换 `publish_order_update`。

```cpp
bool Engine::publish_order_update(const ReportUpdateResult& updated,
                                  OrderHandle handle, Clock::time_point now) noexcept {
  const StorageSnapshot storage_snapshot{
    .sequence = last_requested_sequence_ + 1,
    .account = updated.next_account,
    .order = updated.next_entry.order,
    .purpose = StoragePurpose::ReportAccounting,
  };
  if (!enqueue_order_update(storage_snapshot, handle, now)) {
    return false;
  }

  auto& entry = *order_pool_.get(handle);
  if (entry.order.side == Side::Buy) {
    const auto old_remaining = entry.order.quantity - entry.order.filled_quantity;
    const auto& next_order = updated.next_entry.order;
    const auto new_remaining = next_order.done ? 0
        : next_order.quantity - next_order.filled_quantity;
    pending_buy_quantity_ -= old_remaining - new_remaining;
  }
  working_account_ = updated.next_account;
  entry = updated.next_entry;
  if (entry.order.done) {
    entry.phase = OrderPhase::AwaitingFinalStorage;
  }
  last_requested_sequence_ = storage_snapshot.sequence;
  return true;
}
```

顺着函数读：

1. 新序号加一，把本次账户副本和订单累计状态放进记录。`StoragePurpose::ReportAccounting` 用途与准备发单分开，保存确认后不能误入发单队列。
2. `enqueue_order_update` 先登记本地等待关系，再发布给存储线程；满时回滚本次本地队尾。失败返回时，账户和订单还没有被修改。
3. `pending_buy_quantity_` 是所有活动买单的剩余未成交量。部分成交扣本次成交量；结束扣旧剩余全部数量，因为撤掉的量不会再成交。数量已全成、只补费用时扣零。
4. 推进工作账户和本单，供后续回报和新订单使用；终态先进入 `AwaitingFinalStorage`（等待终态保存），不能立即回收槽位。
5. 仅推进保存序号。订单编号递增记录 `last_accepted_order_id_` 不变，旧订单的成交不能让它倒退。

为什么不用等保存成功才更新工作状态：第二条回报可能先来。若仍拿第一条之前的旧累计值做差，会重复记账。
释放的工作预留可以用于后续准备，但所有记录通过同一存储线程严格按序保存；新的准备记录确认前仍不能发单。

存储队列满时，`process_order_report` 保存一份待处理回报。此时暂停接新单和继续发单，`poll` 继续处理保存确认并重试该回报；不能拿尚未反映这笔成交的旧账户继续交易。

| `on_order_report` 返回 | 谁保留这条回报 | 下一步 |
| --- | --- | --- |
| `None` | 已进入保存流程 | 工作状态已更新，等待保存确认 |
| `Duplicate` | 已有对应状态 | 不重复记账、不增加序号 |
| `Deferred` | Engine 保留了副本 | `poll` 自动重试，调用者不要再投一次 |
| `RetryLater` | 调用者必须保留 | Engine 正在处理前一条，停止消费上游或缓存后重试 |
| `Halted` | 调用者必须保留 | Engine 已暂停，没有接管本条 |
| 其他错误 | Engine 保留到 `get_last_unapplied_broker_report()` | 暂停并核对，不能把错误当作成交没发生 |

此接口只允许交易线程调用。真实券商 SDK 若在自己的线程回调，适配层仍需排队交给交易线程；这次没有接入真实 SDK 或模拟撮合器。

## 3. 保存成功后，确认快照并回收终态订单

文件：`src/engine.cpp`，替换 `on_order_report_storage_confirmed`。

```cpp
bool Engine::on_order_report_storage_confirmed() noexcept {
  const auto* pending = pending_saves_.get_front();
  confirmed_snapshot_ = pending->storage_snapshot;
  if (pending->storage_snapshot.order.done &&
      !retire_completed_order(pending->order_handle)) {
    return false;
  }
  (void)pending_saves_.pop_front();
  return true;
}
```

顺着函数读：

1. 外层已校验保存序号和错误码，队首就是这条确认对应的记录。
2. 推进已确认快照，不能写 `working_account_`：它可能已经含有更晚成交和其他订单的预留。
3. 只有这条已保存记录是终态，才调用 `retire_completed_order`。该辅助函数检查本单预留为零，删除编号索引、归还池槽位，并记录近期终态供重复核对。你原来的 `OrderPool` 和 `OrderIndex` 直接复用。
4. 最后弹出本地等待项。不要在 `pop_front()` 之后继续使用 `pending` 指针。

普通部分成交确认不会把订单重新放入待发队列。终态保存失败或超时，槽位、等待记录和诊断都保留，暂停执行。
同一订单可能有多个回报等待保存；由于全局确认严格按序，终态确认时它更早的部分成交记录必然已经确认。

近期终态缓存只有64笔，查找只在活动索引查不到时发生。已淘汰的旧回报不能自动断言“已处理”，会暂停等待历史查询核对。
新增目的 `StoragePurpose::ReportAccounting=2` 使用现有 SQLite 列，旧目的编码不变。
最新一行即使是终态，也不是完整恢复检查点：可能有其他活动订单，最后结束的订单编号也不一定最大。构造 Engine 不接受这类行，启动恢复与券商核对仍是后续工作。

## CMake 与验收

你继续维护 `CMakeLists.txt`，改三处：

1. 在 `trader_core` 源文件列表中添加 `src/order_report.cpp`。
2. 在现有测试 `foreach(quant_test IN ITEMS ...)` 的列表末尾添加 `order_report engine_order_report`。
3. 在其他存储相关测试的链接语句旁添加：

```cmake
target_link_libraries(engine_order_report_test PRIVATE trader_storage)
```

填入三个核心函数后运行：

```sh
cmake -S . -B build/debug -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build/debug
ctest --test-dir build/debug --output-on-failure
```

共11个测试程序；`order_report` 测纯记账，`engine_order_report` 测累计回报、同单多条待确认、多个买卖单交错、迟到重复与槽位复用、保存拥堵、失败保留、真实 SQLite 线程及普通 C++ new/delete 监测。
三个核心函数现已填入；以后改动后仍需在项目中重新运行测试。
