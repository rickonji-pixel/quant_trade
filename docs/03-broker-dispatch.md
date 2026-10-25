> 本文保留单订单阶段的学习记录。当前多订单模型以 [多订单实践](04-multiple-orders.md) 为准，旧成员和示例不要直接覆盖当前代码。

# 保存确认后，在同一个 Engine 中提交订单

## 为什么合并

原先 Engine 负责订单/账户的状态转换，TradingLoop 负责取消息、检查时间和发单调度。
职责可以区分，但目前只有一种运行流程，Engine 也已经直接依赖存储队列；
外面再包一层会重复转发 place、账户查询和暂停状态。

现在保留一个 Engine，通过不同成员函数区分工作，不再建立第二套状态：

| 函数 | 工作 |
| --- | --- |
| place | 风控、生成候选状态、发布保存请求 |
| on_storage_ack | 确认保存结果，提交账户状态并标记待发 |
| on_storage_timeout | 关联真正等待的存储序号，暂停并保留现场 |
| poll | 处理一轮回执和超时，直接调用券商接口 |

所有方法都在同一个交易线程运行，类的合并不涉及线程迁移。
合并主要减少重复状态和调用层次，不宣称已经测出性能提升。

## 当前线程边界

```text
交易线程：Engine::place → 存储请求队列 → 存储线程：StorageWorker::run
交易线程：Engine::poll  ← 存储回执队列 ← SQLite 保存结果
                    ↓ 普通函数调用，仍在交易线程
            BrokerGateway::try_submit(order)
```

不再额外建立券商发送线程，也不再经过我们自己的券商发送队列。
BrokerGateway 只是一个很窄的接口，负责把统一订单转换成具体券商接口调用；不拥有账户或风控状态。
它与 Engine 的边界是业务状态和外部协议的区别，测试也可以用 RecordingBroker 替代真实券商。
具体券商开发库内部可能自带通信线程，实际总线程数须接入后确认；这次合并不消除库内部线程。

真实适配实现必须快速返回，不能等待网络响应或无限重试。
外部库回调只能暂存或投递消息，不能重入 Engine，也不能从其他线程修改订单/账户。
本单元尚未接回报接收或模拟撮合器；RecordingBroker 仅是测试替身。

## 合并后保留的必要状态

- confirmed_snapshot_：已确认保存的账户与订单。
- pending_record_：等待保存确认的候选记录，不能提前生效。
- active_order_：订单池中的活动订单，直到订单生命周期结束才可释放。
- awaiting_broker_submission_：同一张活动订单尚未确认交给券商接口；不再另存一个待发订单副本。
- halt_reason_：唯一暂停状态，None 为正常，其他值同时表达暂停和原因。

候选与已确认状态有不同的正确性含义，不能因为合并类就合并成一份。
结果未知时待发标记仍会保留，但已经暂停，不能据此判断“确定未发送”或自动重试。

## 你亲写的核心 poll

`StorageWorker::run()` 继续保留完整参考，属于你亲写的核心部分。
`Engine::poll()` 在项目中仍留待写；参数检查、计时、结果分类和测试已配好。
下面是我在临时副本验证过的完整实现，替换 `src/engine.cpp` 中的占位函数即可：

```cpp
bool Engine::poll(Clock::time_point now) noexcept {
  if (!check_before_poll(now)) return false;

  for (int count = 0; count < 16; ++count) {
    StorageAck ack{};
    if (!storage_acks_.pop(ack)) break;

    // 同一个对象里完成保存确认和账户提交，不再把订单复制给外层循环。
    (void)on_storage_ack(ack, now);
    if (get_halted()) return false;
  }

  if (!awaiting_broker_submission_) return false;
  // 普通函数调用，仍在当前交易线程；接口不得等待网络响应。
  const auto result = broker_.try_submit(*active_order_);
  if (!check_submit_result(result)) return false;

  awaiting_broker_submission_ = false;
  broker_wait_started_at_.reset();
  return true;
}
```

按一条线理解：从队列取保存确认；调用本对象的 on_storage_ack；
它让候选状态生效并置待发标记；随后直接提交活动订单；只有接口接管成功才清掉待发标记。
每轮最多处理 16 个回执、尝试一次券商提交，不会因为对端繁忙一直占住交易线程。

on_storage_ack 现在只返回 StorageAckError（处理结果码），不再返回 should_submit 和订单副本给外层类。
重复确认返回 StaleAck，不重复提交状态，也不重置提交等待的计时。

## 直接调用接口时，结果必须分清楚

| 返回值 | 含义 | Engine 的处理 |
| --- | --- | --- |
| Submitted | 接口已经接管请求 | 清待发标记，继续保留活动订单和预留；不再重复提交 |
| RetryLater | 明确没有接管、没有发送，暂时繁忙 | 保留待发标记，下轮再尝试；到期限暂停 |
| Rejected | 明确没有接管、没有发送，本次拒绝 | 暂停并保留已保存状态，等待后续终止/恢复流程 |
| Unknown | 无法确认有没有接管或发送 | 暂停核对，绝不自动重试 |

Submitted 不代表券商接受或成交。真实券商返回码要由适配层依据文档映射，不能遇到非零就一律重试。
适配层必须在返回 Submitted 前复制需要的数据，不能保存 Engine 传入的引用继续异步使用。
接口拒绝或未知后，账户预留已经保存，不能直接在内存里释放。

保存超时在消费回执之前检查；即使队列中已有成功，超过期限也先暂停。
提交等待从成功处理保存回执开始；重复确认和被拒绝的新请求都不能延后期限。
stop 只阻止后续处理和提交，不能撤回已经由券商接口接管的请求。

## CMake 只需两处

Engine 仍在已有的 src/engine.cpp 中，不需要添加新的源文件，也不要再添加 trading_loop.cpp。
写好 poll 后：

1. 测试 foreach 列表加入 engine_poll。
2. endforeach 后追加：

```cmake
target_link_libraries(engine_poll_test PRIVATE trader_storage)
```

CMake 保留给你亲写，项目现有七个测试不依赖未完成的 poll。

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build -R '^(engine_storage_ack|engine_poll)$' --output-on-failure
```

engine_poll_test 有 49 项检查，覆盖先保存后提交、同线程直接调用、重复回执不重复发送、
暂忙重试、明确拒绝、结果未知、精确超时边界、主动停止、以及真实存储线程与数据库集成。

2026-10-24，完整参考实现通过 macOS ARM64 / Apple Clang 21 的 Debug、Release、
地址与未定义行为检测、线程竞争检测四种构建，全部 8 个测试程序通过。
这不包括真实券商、Linux 或性能验证；项目里尚待你填写的 poll 不能算作已完成。
