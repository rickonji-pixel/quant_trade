# quant_trade

C++20交易执行框架。上游接quant_lab的冻结策略目标，下游通过独立Python进程接富途模拟盘。
当前执行单元为一账户、一标的、只做多；交易状态由一个线程修改，SQLite独立线程提交。

正式入口是 `src/main.cpp`，程序名 `cpp_trader`。先看 [main到主循环](docs/09-service-main.md)，再按 [学习路线](docs/回来从这里开始.md) 阅读。

quant_lab与C++各自常驻，通过有路径的Unix socket交接计划。富途Python辅助进程由交易服务启动，与决策服务分开。

## 你手写的部分

- `src/trading_runtime.cpp` 的 `run_trading_loop`。
- `src/recovery_decision.cpp` 的 `decide_order_recovery`。
- 根目录 `CMakeLists.txt` 的新增目标与链接。

已有用户实现保留。完整参考在 `reference/`；学习构建只在临时副本中使用参考实现，不替你修改这些文件。

```sh
python3 tools/build_learning.py --reference --output /tmp/quant-first
```

写完后不加 `--reference`，验证你自己的核心。

## 文件导航

- `include/engine.h`、`src/engine.cpp`：订单状态、风控预留、保存确认、成交记账。
- `adapters/local_sim/`：可控测试券商，支持分批成交、撤单、延迟和暂忙。
- `src/main.cpp`：正式服务的启动、对象装配和退出。
- `src/trading_runtime.cpp`：交易主循环与配套处理。
- `src/unix_plan_server.cpp`：接收持续计划、持久化接单回执与重连核对。
- `src/ipc_broker.cpp`、`src/ipc_protocol.cpp`：非阻塞跨进程通信。
- `adapters/python/quant_bridge/decision_service.py`：决策侧常驻发送端、持久化发件箱。
- `adapters/python/quant_bridge/runner.py`：交易服务内部的Python券商辅助进程。
- `adapters/python/quant_bridge/`：冻结策略交接、富途模拟盘及核对工具。
- `src/sqlite_storage.cpp`：同一事务保存account_current与orders，启动直接加载当前值。
- `src/recovery.cpp`：针对未结束订单，用券商证据补记尚未保存的成交。
- `benchmark/engine_benchmark.cpp`：核心/SQLite两种测量范围。
- `test/`：状态、队列、持久化、运行调度、IPC、恢复及跨语言测试。

数据库与重启说明见 [当前状态和券商核对](docs/08-recovery.md)。
通信说明见 [Python/C++](docs/07-python-cpp.md)，富途使用见 [适配器说明](adapters/python/README.md)。
构建与实验原始记录独立放在 `docs/engineering/`，不作为学习顺序的一部分。
