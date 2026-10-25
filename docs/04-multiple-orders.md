# 一个账户、多笔活动订单：准备、保存、提交

本单元仍为一个账户、一个标的、只做多且不借钱，但移除“只能一笔活动订单”的限制。
多账户和多标的不是把本单元容量乘一下就自动具备的能力。
当前 OrderPool、LocalQueue 和 Engine 三个核心状态转换均已由你手写完成。Engine 直接使用你的实现；编号索引独立为固定数组 OrderIndex。

## 先看数据变化

| 情况 | 已确认账户 reserved_cash | 工作账户 reserved_cash |
| --- | ---: | ---: |
| 初始 | 0 | 0 |
| 接受 A，预留 2010 元 | 0 | 2010 |
| 接受 B，再预留 2010 元 | 0 | 4020 |
| A 保存确认 | 2010 | 4020 |
| B 保存确认 | 4020 | 4020 |

get_account() 返回已经确认保存的账户；get_working_account() 返回下单检查所用的账户。
收到 A 的回执时绝不能把工作账户改回 2010 元，否则 B 的预留会被抹掉。
工作账户只反映已接受的业务动作，不等于这些动作都已持久化；失败后保留现场并暂停。

## 接口、目标与实现分工

核心数据结构与状态转换由你亲写；我负责接口契约、配套检查、测试与说明。
下面的两个容器已有你的实现。LocalQueue 限制容量为正的 2 的幂（包括 1=2^0）；原 SpscQueue 保持你的实现不变。

- OrderPool：64 个预分配槽位；EngineOptions.max_active_orders 可以设置更小的业务容量。
  空闲槽位取还 O(1)，池不检查订单编号，也不维护哈希索引。
  Engine 用独立 OrderIndex 维护编号到句柄的关联：最多64项、128桶的固定数组，线性探测及删除回填。
  索引操作不扩容、不逐单分配；删除时同时校验句柄，防止误删新关联。
  平均查询接近 O(1)，最坏随探测簇长度增加；固定容量不等于固定操作延迟。
  句柄包含槽位编号和代际编号，防止释放后的旧句柄误用复用槽位；句柄只在所属池内使用。
  代际耗尽时退休槽位，不回绕。该分支经代码检查，未用穷举测试运行到 2^64 次。
- 每笔 OrderEntry 单独保留其现金/持仓预留和阶段：等待保存、等待接口接管、已提交。
- pending_saves_：保存记录、订单句柄和开始等待时间的先进先出队列。
- ready_submissions_：已经确认保存、等待提交的订单句柄和计时。
  这两条队列只在交易线程使用，所以不需要原子变量；跨线程仍使用原来的 SPSC 队列。
- 下单检查同时计算已接受买单的未成交数量，避免多买单合起来超过最大持仓。
- 存储序号按每次成功接受递增，回执必须匹配等待队首。队列满只撤回本次请求，不消耗序号或编号。
- RetryLater 保留队首，默认至少间隔 1 毫秒再试，不阻塞线程，也不延后原超时期限。
  当前选择按接受顺序提交；队首暂忙时后续订单不抢先发送。这是明确的调度策略，不是多个活动订单互斥。
- 每轮分别最多处理16条保存回执和16次提交；16是处理额度，不是性能测出的最优值。

所有交易状态仍由一个线程修改。OrderPool 不是新的线程，LocalQueue 也不是新的线程。
提交成功只移出待发队列，不释放订单或预留；终态回报处理将在后续单元完成。

## 亲写 1：publish_prepared_order

调用此函数前，place 已检查时间、容量、编号、风控，并取得一个有效槽位、登记编号与句柄的关联。
此处把“接受这笔订单”落实为一个完整动作。

```cpp
PlaceResult Engine::publish_prepared_order(const PrepareResult &prepared,
    OrderHandle handle, Clock::time_point now) noexcept {
  const StorageSnapshot storage_snapshot{
      .sequence = last_requested_sequence_ + 1,
      .account = prepared.account,
      .order = prepared.order,
      .purpose = StoragePurpose::PrepareSubmit,
  };
  if (!enqueue_prepared_save(storage_snapshot, handle, now)) {
    return reject_unpublished_order(handle);
  }

  auto &entry = *order_pool_.get(handle);
  entry.reserved_cash = prepared.account.reserved_cash - working_account_.reserved_cash;
  entry.reserved_position = prepared.account.reserved_position - working_account_.reserved_position;
  working_account_ = prepared.account;
  last_requested_sequence_ = storage_snapshot.sequence;
  last_accepted_order_id_ = prepared.order.id;
  if (prepared.order.side == Side::Buy) pending_buy_quantity_ += prepared.order.quantity;
  return {PlaceError::None};
}
```

1. 生成新序号的保存记录。account 是在之前全部预留基础上，再加入本单后的快照。
2. enqueue_prepared_save 先登记本地的序号—订单关联，再尝试发布跨线程请求。
   失败时辅助函数撤回本次本地登记；reject_unpublished_order 归还本次槽位并撤回编号索引。
   两者均已实现，因此队列满不会污染前面已接受的订单。
3. 用新旧账户预留的差值记下本单占用，供未来成交/撤单处理按单释放。
4. 推进工作账户、已请求序号和已接受订单编号；买单再累计尚未成交数量。
   不改 confirmed_snapshot_，因为此时还没有保存确认。

虽然发布后存储线程可以马上工作，Engine 不会在此函数内部重入消费回执；这些状态转换仍在同一交易线程完成。

## 亲写 2：on_order_preparation_storage_confirmed

on_storage_ack 已经校验回执序号、错误码、队首订单和容量。

```cpp
bool Engine::on_order_preparation_storage_confirmed(Clock::time_point now) noexcept {
  const auto &pending = *pending_saves_.get_front();
  if (!ready_submissions_.push({pending.order_handle, now, std::nullopt})) {
    halt_reason_ = EngineHaltReason::InvalidState;
    return false;
  }
  confirmed_snapshot_ = pending.storage_snapshot;
  order_pool_.get(pending.order_handle)->phase = OrderPhase::AwaitingBrokerSubmission;
  (void)pending_saves_.pop_front();
  return true;
}
```

1. 取出对应这条回执的等待记录，先把它的订单句柄放进待发队列。
2. 用这条记录推进已确认账户，并把该订单改为等待接口接管。
3. 弹出这一条保存等待记录。引用 pending 不能在弹出后继续使用。
4. 不写 working_account_：其中可能已经包括 B、C 等后续订单的预留。

当前一个存储线程按序保存，所以不能先确认第二条、再补第一条。
任何保存失败/未知结果都会暂停整个账户，保留已确认与尚未确认的两部分状态，不能自动撤掉预留继续交易。

## 亲写 3：submit_ready_orders

原来 poll 最后只看一个待发标记，现在它调用这个函数处理待发队列。
poll 原有的取保存回执流程已保留并适配。

```cpp
bool Engine::submit_ready_orders(Clock::time_point now) noexcept {
  bool submitted_any = false;
  constexpr int max_submissions_per_poll = 16;
  for (int count = 0; count < max_submissions_per_poll; ++count) {
    auto *entry = get_next_submission(now);
    if (!entry) break;
    const auto result = broker_.try_submit(entry->order);
    if (!check_submit_result(*entry, result, now)) break;
    entry->phase = OrderPhase::Submitted;
    (void)ready_submissions_.pop_front();
    submitted_any = true;
  }
  return submitted_any;
}
```

1. get_next_submission 已检查暂停、期限、队首状态和重试间隔。
2. 直接调用券商适配接口；它必须快速返回。check_submit_result 已写好四种结果的处理。
3. Submitted：改这笔订单阶段并弹出待发队首，继续尝试下一笔。
4. RetryLater：保留队首，结束本轮提交。Rejected / Unknown：暂停，保留现场。
5. 返回值表示本轮至少提交过一笔。如果前一笔成功、后一笔未知，返回 true 同时 get_halted 为 true；调用者必须检查暂停状态。

## 持久化边界

本单元不改变数据库格式：每条记录已经包含 sequence、order.id、该次变化后的账户快照。
数据库保留整段记录，并非用最新订单覆盖旧订单行；多笔准备请求仍由同一存储线程顺序提交。
但是 get_latest 只返回最后一条记录，不是“账户下全部活动订单的恢复结果”。
重启后仍需重建各订单及预留、核对券商；目前只有已核对的空闲状态可以启动 Engine。
每笔预留在运行时独立保存，准备记录中的预留可由相邻账户快照差值恢复；未来接回报时必须同时完善恢复协议，不能只读最后一行。
这不是完整事件回放功能，也尚未接入真实券商、成交/撤单回报或跨标的持仓。

## CMake 登记（已完成）

现有目标已经编译 src/engine.cpp；新增三个头文件不需要添加源文件。

1. 测试 foreach 列表加入 engine_multi_order。
2. endforeach 后添加：

```cmake
target_link_libraries(engine_multi_order_test PRIVATE trader_storage)
```

三个函数已完成，运行：

```sh
cmake -S . -B build/debug -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build/debug
ctest --test-dir build/debug --output-on-failure
```

OrderPool 与 LocalQueue 已有实现，可先构建并运行 order_pool_test；该测试同时覆盖 LocalQueue 的满空边界、绕回和尾部撤回。Engine 的三个状态转换已完成，完整链路同时由 engine_prepare、engine_storage_ack、engine_poll、engine_multi_order 覆盖。

## 历史验证记录（以下反映当时状态，本次结果见末尾）

2026-10-24，完整参考实现通过 macOS ARM64 / AppleClang 21 的 Debug、Release、地址与未定义行为检测、线程竞争检测，四种构建各9个测试程序全部通过。新增多订单测试含40项检查，覆盖64笔待确认、资源累计、回执错配、队列满、批量提交、暂忙间隔、未知结果和真实SQLite线程集成。

随后按你的要求移除了 OrderPool 和 LocalQueue 的实现，只保留接口与测试。项目中三个亲写函数也尚未填入，因此上述结果仅属于当时的完整参考副本，不能视为项目当前通过。本地测试不能替代 Linux、真实券商或性能实测。

## 2026-10-25 简化后的职责

OrderPool 由数组槽位、空闲编号栈和代际句柄组成，移除编号查询。最初保留 Slot、构造函数及字段，其余实现交由你填写；目前两个容器均已手写完成。
Engine 的编号登记、查询、失败撤回属于配套代码，已经接好；原有三个状态转换函数无需增加新的哈希算法。未来订单终态释放必须同时移除编号关联和归还槽位；当前尚未实现该终态路径。
LocalQueue 只由交易线程访问，不是线程安全队列。交易线程与存储线程之间继续使用 SpscQueue（单生产者、单消费者）。

本次简化版本在独立完整参考副本中通过 Debug 与地址/未定义行为检测，两种构建各 9 个测试程序通过。验证包括失效句柄、非二次幂容量、随机交错环形队列操作、编号索引分配失败撤回、队列满撤回及真实 SQLite 多订单集成。64 位代际耗尽分支仅代码审查，未穷举测试。项目核心仍待亲写，参考副本通过不表示项目当前已通过。

## 手写容器在 Engine 中的使用

两条 LocalQueue 均使用 OrderPool::capacity，即 64；max_active_orders 是业务限额，可以小于物理容量，不需要是 2 的幂。OrderPool 自己没有按位与绕回，因此其通用模板仍只要求正容量；本轮池测试也统一采用 2 的幂容量。

| 位置 | 内容 | 作用 |
| --- | --- | --- |
| order_pool_ | OrderEntry | 保留每笔活动订单、阶段和独立预留 |
| pending_saves_ | 保存记录副本、订单句柄、开始时间 | 关联等待中的保存确认 |
| ready_submissions_ | 订单句柄、开始时间、最近尝试时间 | 按顺序提交已经确认保存的订单 |

假设订单 A 的句柄是 {0,1}、B 是 {1,1}：

| 阶段 | 池里的活动订单 | 保存等待队列 | 提交等待队列 |
| --- | --- | --- | --- |
| 接受 A、B | A、B | A、B | 空 |
| A 保存确认，尚未提交 | A、B | B | A |
| A 提交成功 | A、B | B | 空 |

第一步 place 调 acquire，再将句柄登记到编号表。publish_prepared_order 调 enqueue_prepared_save：本地队列登记不可变快照和句柄，再用跨线程 SpscQueue 把保存记录副本交给存储线程。跨线程队列满时 pop_back 撤回本地登记，随后移除编号关联并 release 本次槽位。

第二步 on_storage_ack 校验回执后，由 on_order_preparation_storage_confirmed 把同一个句柄放进 ready_submissions_，更新池内订单阶段，再从 pending_saves_ 弹出。不搬动池里的订单，不覆盖包含后续预留的工作账户。

第三步 submit_ready_orders 用队首句柄从池中 get 订单，提交券商。成功只 pop_front 提交队列，订单仍保留在池中；RetryLater 保留队首等待重试。成交/撤单终态的资源归还与持久化另行实现。

这里的两条 LocalQueue 都是交易线程内部的工作清单，不是线程之间传消息的队列；存储请求和保存回执仍使用 SpscQueue。

本轮验证：手写容器的21项检查通过，地址与未定义行为检测通过；编译约束接受1、2、4、64，拒绝0、3、6。使用手写容器并仅在临时副本补齐三个 Engine 核心函数后，9个测试程序通过。源项目仍保留三个亲写函数，容器通过不表示整条交易链路已完成。

## 固定编号索引替换

新增 include/order_index.h，将原 std::unordered_map 替换为 OrderIndex<OrderPool::capacity>。初始化、插入、查询、删除均只访问预分配数组。最多64项映射使用128桶，删除采用回填，避免永久删除标记累积。订单编号的有效性与单调递增检查继续由 Engine 执行；OrderIndex 额外防御重复编号、错误句柄和容量超限。

Engine 的登记、按编号查询、发布失败撤回均已适配。移除旧的 reserve、分配异常处理和 OrderIndexAllocationFailed 状态；内部关联不一致使用 OrderIndexError 暂停。你的 publish_prepared_order、on_order_preparation_storage_confirmed、submit_ready_orders 三个实现保持原样。

engine_prepare_test 将原分配失败测试替换为禁止 C++ 堆分配/释放的检查：构造 Engine，连续处理64笔准备、确认、提交和查询；以及队列满时反复插入/撤回2000笔请求。该验证只覆盖这些交易核心操作，不包含SQLite、网络适配和未来回报处理。order_pool_test 增加碰撞跨数组末端、删除中间项、代际误删、满容量及十万次模型对照检查。

本次验证（2026-10-25）：使用你当前三个核心函数及容器实现，替换固定索引后的 Debug、地址/未定义行为检测均为9个测试程序全部通过；与原始代码版本各自验证，无临时补齐函数。
