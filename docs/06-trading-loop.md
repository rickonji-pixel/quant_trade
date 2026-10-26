# 这次你亲写：交易主循环

你只需要填写 `src/trading_runtime.cpp` 末尾的 `run_trading_loop`。前面的检查、队列交接、退出报告已经配好。
完整可复制代码在 `reference/trading_runtime.cpp`；不要把里面的配套函数再复制一遍，只抄最后这个函数。

正式启动和main装配顺序先看 [09-service-main.md](09-service-main.md)。

## 先看它处理的实际问题

已经有 `Engine::poll()`，为什么还要外面这个循环？

`Engine::poll()` 只走一轮：收存储确认、重试暂存回报、提交已保存订单。它不知道进程何时停止，也不负责从外部适配器读取回报。`run_trading_loop()` 不保存第二份账户，只反复安排这些已有入口。

每轮按这个顺序走：

1. 看停止标志。如果被设置，停止接新计划，切换到收尾阶段。
2. 从券商适配器取回报，交给 `Engine::on_order_report()`。
3. 调用 `Engine::poll()`，推进保存确认和已准备订单的提交。
4. 调用 `plan_source->poll_plans()`：从Unix连接收计划、回复已经确定落盘的接单结果。
5. 仍处于正常运行阶段，才从计划队列调用 `Engine::place()`，并把结果通知输入来源。
6. 判断是否收尾完成；没有进展时短暂让出CPU。常驻服务空闲不退出。

先读券商回报，是因为这些成交已经发生。存储确认也要继续处理，否则保存队列满了，整个流程会停在那里。
每类事件有自己的每轮处理上限，不能一边一直有输入，就永远不处理另一边。

## 顺着代码读六个变量

- `started_at`：整次运行的起点，用于保护运行期限。
- `draining_since`：有值意味着已经停止接新计划，正在等待旧订单结束。
- `report_step`：本轮有没有处理回报、有没有出错。
- `previous_sequence`：调用 `Engine::poll()` 前的保存确认序号。
- `made_progress`：这一轮是否确实推进了工作。`poll()` 返回false不代表没进展，它可能只处理了保存确认。
- `plan_step`：本轮有没有接新计划、有没有出现必须暂停的错误。

### 为什么不收到停止信号就调用 Engine::stop？

`Engine::stop()` 会暂停整个核心，后续回报和保存确认也处理不了。
所以先由外层停止调用 `place()`，继续处理已经接受的订单；完成后才 `stop()`。
“已经接受”包括已进入保存队列、尚未真正发出去的订单，这些也会继续走完。这里没有把停止请求偷偷解释成撤单。

### 为什么先看回报，再决定出队？

`None / Duplicate / Deferred` 都表示Engine已经接管，外层可以出队。
`RetryLater` 表示本次没接管，队首必须留下；错误时也保留现场。
`Deferred` 特别容易误解：它虽然还没保存，但Engine已经替调用者保留了一份，不能让外层反复塞同一条。

## 写完之后

```sh
python3 tools/build_learning.py --output /tmp/quant-my-loop
```

不加 `--reference`，测试用的是你当前写的核心。恢复判断尚未填写时，恢复测试会失败；可先进入输出的build目录只跑：

```sh
ctest --test-dir /tmp/quant-my-loop/build -R '^(trading_runtime|scripted_broker)$' --output-on-failure
```

## CMake怎么补

完整对照在 `reference/CMakeLists.txt`，根目录文件仍由你修改。不要只给原来的test循环多加名字：有的测试还需要SQLite或模拟券商库。

- `trader_core` 增加 `order_report.cpp`、`trading_runtime.cpp`、`ipc_protocol.cpp`、`ipc_broker.cpp`、`unix_plan_server.cpp`、`recovery.cpp`、`recovery_decision.cpp`。
- `add_subdirectory(adapters/local_sim)`，生成独立的 `trader_local_sim` 库。
- `cpp_trader` 链接 `trader_core`、`trader_storage` 和 `Threads::Threads`；模拟券商库用于测试。
- 新增 `cpp_recover`、`engine_benchmark` 可执行目标及它们的链接库。
- test循环增加 `order_report engine_order_report scripted_broker trading_runtime ipc_broker unix_plan_server recovery`，再按参考文件补各自的存储/模拟券商链接。
- `python_bridge` 是Python测试：用 `cmake -E env` 把Python包路径和C++可执行文件路径传给它。

你现在要理解的是：编译器先把 `.cpp` 编成库/目标，链接器再把所需实现接起来。一个测试include了头文件，并不代表它已经链接到该函数的实现。
