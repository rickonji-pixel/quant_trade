# 两个服务怎样交接交易计划

业务上是两个常驻服务：quant_lab负责决策，cpp_trader负责交易。分别启动、分别停止；quant_lab重启时，C++继续处理已经接受的订单。

```text
quant_lab 决策服务
  冻结策略 → 生成计划 → 本地发件箱 → DecisionClient
                                     │
                          Unix socket（有路径的本机连接）
                                     ↓
C++ 交易服务：src/main.cpp
  UnixPlanServer → TradePlansQueue → run_trading_loop → Engine
                                                         │
                                                    IpcBroker
                                                         │ 本地socketpair
                                                         ↓
  Python 券商辅助进程：runner.serve → FutuAdapter → 富途SDK → OpenD → 富途
```

最后这个Python进程属于交易服务内部，只负责调用Python版富途SDK。它由C++启动和回收，不负责策略决策。业务是两个服务，操作系统里会看到三个进程；SDK内部也可能有自己的线程。

## 上游怎样交给C++

C++用 `socket(AF_UNIX, SOCK_STREAM)` 创建Unix域字节流socket，`bind`绑定本机路径，`listen`监听，`accept`接入决策端。它与TCP用的收发接口一样，都是 `send/recv`，区别是地址是本机路径。

`UnixPlanServer`只被交易主线程调用。每轮最多做有限次非阻塞收发；消息完整后放入同线程的 `TradePlansQueue`。这里不新增接收线程，也不用给LocalQueue加锁。

`DecisionClient`只连接已经存在的C++服务，不启动它。`decision_service`是quant_lab一侧的常驻发送端，持续接收 `prepare` 原子发布的新计划文件。quant_lab已有自己的循环时，也可以直接使用 `Outbox` 和 `DecisionClient` 接口。

计划文件中的account用于生成计划时的参考，**不会覆盖交易服务的账户**。接单时，Engine仍按自己的最新资金和持仓做检查。`get_account()`可查询工作账户（包含已接受订单的预留）及活动订单数。

## 沿一笔订单看接单确认

1. 决策端先把完整计划写入自己的SQLite发件箱，再发送。订单编号不因重连改变。
2. C++收到计划，放入计划队列；这时还不能回复“接单成功”。
3. 主循环调用 `Engine::place()`；成功后通知接入层，本单等待哪个保存序号。
4. 存储线程保存准备状态，Engine消费成功回执，推进 `committed_sequence`。
5. 接入层确认该序号已落盘，才回复 `Accepted`。它表示交易服务已持久化接受订单，不表示已成交。
6. Engine随后照常提交券商、处理累计回报、保存记账结果，终态保存确认后释放订单。

接单回执和券商提交都依赖保存确认，但两条socket的实际到达顺序没有保证。Python收到Accepted之前，券商可能已经收到订单。

## 断线以后怎样做

| 断的是哪里 | 当前处理 |
|---|---|
| quant_lab ↔ C++ | C++继续已有订单；决策端保留发件箱，退避重连 |
| 发出计划但没收到接单回执 | 用原编号 `LookupPlan` 只查询；确认不存在后，才考虑重新交同一计划 |
| 同编号、同订单再次到达 | 返回已知结果，不再调用place |
| 同编号、不同订单字段 | 返回Conflict，发件箱进入待核对状态 |
| 编号过旧，超出最近128笔确认缓存 | 返回StaleId，不冒充成功，也不再次下单；先核对 |
| 计划队列或确认缓存暂满 | 回复RetryLater，明确本次没有接管 |
| C++ ↔ 券商辅助进程 | 停止交易并保留现场核对；不能把“结果未知”当作拒单重发 |

当前一个执行单元只允许一个活动决策连接；每连接一笔计划等待接单回执。收到回执便可交下一笔，不用等待上一笔成交，所以仍支持多笔活动订单。

接单确认缓存固定128项，收发帧也固定大小。慢客户端读不动时停止收它的新消息，不无限积压；券商回报与存储确认仍继续处理。

## 富途SDK具体在哪里被调用

`IpcBroker::try_submit()`复制订单进入有界发送队列，立即返回。`poll_reports()`随后通过socket推进发送。
Python `runner.serve()`收到Submit，先保存外发意图，再调 `FutuAdapter.submit()`，后者同步调用SDK的 `place_order()`。Python等待时，C++交易线程仍能处理其他工作。

`place_order()`返回成功只是提交成功。当前适配器定期用 `order_list_query()`查订单，得到完整的终态金额和费用后再回送Report；此处没有接SDK推送回调。`IpcBroker`收回报，主循环再交给 `Engine::on_order_report()`。

## 为什么两端都要处理半包

协议每帧80字节：8字节头部，9个64位整数，统一网络字节序。Python用 `struct.Struct("!4sHH9q")`，C++逐字段编码，不直接发送结构体内存。

一次send可能只写30字节，一次recv可能只收17字节，也可能一次收多帧。发送偏移记录已经写了多少；接收偏移记录当前帧积累了多少。对端暂时不可写时保留偏移，下轮接着处理。

IPC是Inter-Process Communication，即“进程间通信”的总称；Unix socket是这里具体采用的传输方式。两者不是互斥方案。
