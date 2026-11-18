# 从main读到交易主循环

现在正式程序只有一个交易入口：`cpp_trader`，源码 `src/main.cpp`。`cpp_recover`是异常停机后的离线核对工具；`examples/local_demo.cpp`是测试参考，不在正式主流程中。

## main：把服务装配好，再进入循环

顺着 `src/main.cpp` 的四个编号看：

**1. 启动与账户核对。** 读取命令行、锁住数据库、注册停止信号。有旧库就直接读account_current和orders，恢复保存序号及最大订单编号；没有历史复算。旧单都结束后，启动Python券商辅助进程，用socketpair取得最新券商账户，必要时保存账户同步，再继续。旧库自动识别，不必手动加--resume。

**2. 装配对象。** 创建券商适配器IpcBroker、两条存储队列、StorageWorker，保存首次账户或券商账户同步并等待确认；再创建Engine、TradePlansQueue，以及监听指定Unix路径的UnixPlanServer。主线程接下来就是交易线程，只有StorageWorker另外开线程。

**3. 调用run_trading_loop。** 传入上述对象和停止标志。服务配置 `finish_when_idle=false`、`max_run_time=0`，因此没有计划时仍持续等待，不再以“一批计划结束”为退出条件。

**4. 停止收尾。** 收到SIGINT/SIGTERM（例如Ctrl+C），主循环停止接新计划，继续推进已经接受的订单。正常收尾后让存储线程排空并join，最后回收Python辅助进程。每次保存都已经更新账户和订单当前表，退出不再打开数据库、重算历史或追加检查点。有未结束订单时，先向券商核对订单再重启。

## 主循环：每轮具体做什么

```text
看停止标志
  ↓
处理已有券商回报
  ↓
Engine.poll：存储确认、待发订单、延迟回报
  ↓
UnixPlanServer.poll_plans：接新连接、收完整计划、回复已落盘的接单结果
  ↓
正常阶段才把计划交给Engine.place
  ↓
检查收尾条件；本轮没进展则短暂让出CPU
  ↺
```

先处理回报，因为成交已经发生，不能让新计划一直挡在它前面。先处理存储确认，既能推进旧订单，也能腾出队列空间。接入层放到后面，随后才调用place。每一步都有单轮处理额度。

quant_lab断开时，UnixPlanServer清理的是连接字节缓冲，不是计划队列和订单。Engine照常推进；新连接用原编号核对。收到停止信号则不同：整个交易服务进入收尾，不再接新计划。

你亲写的仍是 `src/trading_runtime.cpp` 最后的函数。完整参考在 `reference/trading_runtime.cpp`；本次只多了持续输入源那一步，以及向 `process_trade_plans` 传入 `plan_source`。配套的参数检查、消息解析、接单确认和错误分支已写好。

## 启动正式链路

默认半小时模型使用常驻的 `cpp_trader` 和 `opening_service`，策略按需通过 `paper-plan` 发布意图。使用当前模型时，从[模拟盘输入与启动](../backtest/docs/opening_window.md#模拟盘输入与启动)复制两个终端的启动命令。

### 旧版已定价计划的服务示例

以下示例保留 `decision_service` 接收已定价计划的流程。命令从 quant_trade 根目录执行。

```sh
python3 tools/build_learning.py --reference --output /tmp/quant-service-build
export PYTHONPATH="$PWD/adapters/python"
```

交易服务终端（实际值替换尖括号内容）：

```sh
mkdir -m 700 /tmp/quant-live
/tmp/quant-service-build/build/cpp_trader \
  --socket /tmp/quant-live/trade.sock \
  --database /tmp/quant-live/core.db --journal /tmp/quant-live/broker.db \
  --config /tmp/quant-live/trading.json \
  --mode futu --account-id <富途模拟账户编号> \
  --receipts /tmp/quant-live/receipts.json
```

`trading.json`包含执行编号、标的等配置，`plans`为空；富途模式直接查询券商账户，不使用配置里的旧余额。富途辅助进程每次外发重新读取其中的未过期原始报价，避免常驻服务沿用启动时的旧报价。文件内容和费用凭据见 `adapters/python/README.md`。

决策服务终端（相同PYTHONPATH）：

```sh
python3 -m quant_bridge.decision_service \
  --socket /tmp/quant-live/trade.sock \
  --inbox /tmp/quant-live/plans --outbox /tmp/quant-live/outbox.db \
  --execution-id <与交易配置相同的执行编号> --symbol <相同标的>
```

两个服务启动顺序不限。`decision_service`属于quant_lab侧的常驻发送环节；它持续等待新计划，交易端未启动时自动等待重连。它不自行拉行情或循环研究策略。

quant_lab沿用 `quant_bridge.prepare` 的冻结策略接口，把每次决策结果发布到 `--inbox` 中新的 `.json` 文件；发布完成后才对发送端可见。也可以把Outbox/DecisionClient直接接入quant_lab自己的决策循环。每笔新计划使用递增编号。

三个SQLite文件职责不同：outbox记“决策交接到哪一步”，core的account_current/orders表记“当前账户和每笔订单”，broker记“是否尝试过调用富途及其回报”。它们不能互相替代，也不能删掉其中一个来解决重复编号。
