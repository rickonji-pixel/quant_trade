> 本文保留单订单阶段的学习记录。当前多订单模型以 [多订单实践](04-multiple-orders.md) 为准，旧成员和示例不要直接覆盖当前代码。

# 第一段完整链路：准备订单、保存、确认、允许发单

本单元只讨论 Engine 如何处理保存回执和超时。两个函数已由使用者实现，纳入默认测试。

## 已有代码如何衔接

`Engine::place()` 已经生成候选账户和订单，并向请求队列写入 `StorageSnapshot`。
已确认记录 `confirmed_snapshot_` 尚未改变。`active_order_` 指向订单池中仍被占用的订单。

`pending_record_` 是等待保存确认的候选记录；`awaiting_storage_ack_` 表示是否正在等回执。
`on_storage_ack` 表示“处理存储回执”，Ack 是 acknowledgement（确认回执）的缩写。
它由交易线程调用，收到的回执既可能成功，也可能失败。

新加的 `SqliteStorage` 是同步磁盘组件，只在存储线程使用：

```text
交易线程：place → StorageRequestsQueue
存储线程：pop → SqliteStorage::save → StorageAcksQueue
交易线程：poll → pop → on_storage_ack → 设置待发标记 → poll 直接调用券商接口
```

当前双队列、长期运行的存储线程和数据库的组合已经在测试里真实运行。
券商真实实现及主程序事件循环尚未接入，不能把测试替身当成券商联调。

数据库为 SQLite 3.37+，使用 WAL 日志和 FULL 同步。初始账户必须由调用者显式
保存为序号 0，不能在恢复失败时自动填一笔资金。每条快照包含账户和订单，
事务提交成功后才返回成功回执。同序号同内容可重复确认，同序号不同内容拒绝。
磁盘保存失败后停止继续写入；不自动重试未知结果。

## 两个函数的职责

声明在 `include/engine.h`，实现在 `src/engine.cpp`：

```cpp
StorageAckError Engine::on_storage_ack(
    const StorageAck &ack, Clock::time_point now) noexcept;
bool Engine::on_storage_timeout(std::int64_t sequence) noexcept;
```

`on_storage_ack` 只返回处理结果码；成功后在同一个 Engine 内设置 `awaiting_broker_submission_`。
不再把订单副本交给外层类。实际提交由 `poll()` 直接调用券商接口；这两个确认/超时函数不调用数据库或券商，也不休眠。
`now` 有默认值 `Clock::now()`，测试可注入时间；调用时仍须处于同一交易线程。

执行窗口应在调用 `place()` 前检查；保存确认成功后即可标记本次订单待发，无需再等下一个窗口。
订单号递增只约束订单编号，不能替代交易计划的去重或有效期判断。

### on_storage_ack 的分支顺序

1. 已暂停、时间倒退或已超时：返回 `StorageAckError::Halted`，什么都不提交，也不发单。
2. 回执序号为负：暂停，返回 `UnexpectedAck`。
3. 非负回执序号不大于 `confirmed_snapshot_.sequence`：返回 `StaleAck`，忽略旧回执。
4. 没在等待，或回执序号不等于 `pending_record_.sequence`：暂停，返回 `UnexpectedAck`。
5. 匹配的回执 `error_code != 0`：暂停，返回 `StorageFailed`。
6. 检查内部状态：`active_order_` 非空、订单编号与候选记录一致；本阶段的候选记录
   应是 `PrepareSubmit`、订单未结束且账户有效。异常时暂停，返回 `InvalidState`。
7. 成功：让 `confirmed_snapshot_` 接收 `pending_record_`；使池内订单与已提交订单一致；结束等待；
   清空候选记录和保存计时；设置 `awaiting_broker_submission_`，开始提交等待计时，返回 `StorageAckError::None`。

第 2、4、5、6 步的暂停，都保留候选记录、活动订单和等待状态，用来后续核对。
不要归还订单池，也不要直接把候选记录当作没有发生过。

第 7 步也不要归还订单池：保存成功只表示订单现在可以提交，订单还没有结束。
之后 `poll()` 提交的是仍占用槽位的活动订单，避免清空候选记录后再从里面读取。

### on_storage_timeout 的职责

实际时间由事件循环用 `steady_clock` 判断。这个函数只接收已到期的请求序号。
只有“尚未暂停、正在等待、序号等于 pending_record_.sequence”时，将唯一暂停原因设置为 `EngineHaltReason::StorageTimeout` 并返回 true。
其他情况返回 false。保留现场，不提交账户，不释放订单，不触发发单。

为什么暂停后迟到的成功不能自动发单：系统已经转入核对流程，不能让一个
迟到事件悄悄恢复执行权限。

## 验收

现有七个测试程序均属于默认构建。`engine_storage_ack_test` 验收这两个函数，
CTest 中对应的测试名称是 `engine_storage_ack`。

在项目根目录执行：

```sh
cmake -S . -B build/debug -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build/debug
ctest --test-dir build/debug --output-on-failure

# 只运行本单元：
ctest --test-dir build/debug -R '^engine_storage_ack$' --output-on-failure
```

测试覆盖买卖成功、候选账户提交、重复/旧回执、序号错配、存储失败、
超时、迟到成功、订单槽位仍被占用等分支。读测试时先看中文断言，
它们就是函数应该满足的行为约定。

## 调试时观察的三个现场

1. 在成功回执前后，观察 `confirmed_snapshot_` 的资金预留从 0 变为 2010 元。
2. 连续调用两次 `on_storage_ack({1, 0})`，观察第一次返回 None 并标记待发，第二次返回 StaleAck，不重新提交状态或重置计时。
3. 先 `on_storage_timeout(1)`，再 `on_storage_ack({1, 0})`，观察始终不自动发单。

```sh
lldb ./build/debug/engine_storage_ack_test
```

```text
breakpoint set --name 'Engine::on_storage_ack'
run
frame variable ack
expression -- this->confirmed_snapshot_
expression -- this->pending_record_
next
```

## 验证边界

本地数据库测试覆盖正常重开、提交后不析构直接退出、真实写锁竞争、
事务中止、重复保存、内容冲突、非法字段和版本拒绝，以及双线程队列通信。
“提交后进程退出”不是物理断电测试；尚未模拟磁盘硬件不遵守同步保证的情况。
本地恢复出 PrepareSubmit 记录不代表可以重发，后续必须结合券商查询核对。
