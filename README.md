# quant_trade

C++20交易执行框架。上游接quant_lab的冻结策略目标，下游通过独立Python进程接富途，默认模拟盘，显式REAL配置使用A股通。
当前执行单元为一账户、一标的、只做多；交易状态由一个线程修改，SQLite独立线程提交。

当前默认执行规则是正式开盘价上浮0.5%的固定买入限价，09:30—10:00保持挂单，到期撤余单；回测逐分钟估算成交。先看 [半小时固定限价执行方案](backtest/docs/opening_window.md)。

正式入口是 `src/main.cpp`，程序名 `cpp_trader`。启动流程见 [main 到主循环](docs/09-service-main.md)，其他模块见[阅读顺序](docs/回来从这里开始.md)。

研究时，从 quant_lab 的 `run_backtest` 发起，每场回测单独启动 `cpp_backtest`，研究和留出测验各有自己的历史时钟和账户。模拟盘按需调用 `paper-plan` 生成次日意图，常驻的开盘执行服务通过本机套接字与 `cpp_trader` 交接委托。券商辅助进程由 `cpp_trader` 启动并接收富途回报。

## 构建与测试

在仓库根目录运行以下命令，构建交易服务并执行测试：

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

如需对照主循环和订单恢复逻辑的参考实现，可在独立目录构建副本：

```sh
python3 tools/build_learning.py --reference --output /tmp/quant-first
```

## 文件导航

- `include/engine.h`、`src/engine.cpp`：订单状态、风控预留、保存确认、成交记账。
- `adapters/local_sim/`：可控测试券商，支持分批成交、撤单、延迟和暂忙。
- `src/main.cpp`：正式服务的启动、对象装配和退出。
- `src/trading_runtime.cpp`：`run_trading_loop` 推进订单处理并接收券商回报。
- `src/unix_plan_server.cpp`：接收持续计划、持久化接单回执与重连核对。
- `src/ipc_broker.cpp`、`src/ipc_protocol.cpp`：非阻塞跨进程通信。
- `adapters/python/quant_bridge/opening_service.py` 读取半小时买卖意图，提交委托并处理到期撤单。`decision_service.py` 用于旧版已定价计划。
- `adapters/python/quant_bridge/runner.py`：交易服务内部的Python券商辅助进程。
- `adapters/python/quant_bridge/`：冻结策略交接、富途模拟盘及核对工具。
- `src/sqlite_storage.cpp`：同一事务保存account_current与orders，启动直接加载当前值。
- `src/recovery_decision.cpp`：`decide_order_recovery` 根据券商证据判断未结束订单该如何处理。
- `src/recovery.cpp`：针对未结束订单，用券商证据补记尚未保存的成交。
- `benchmark/engine_benchmark.cpp`：核心/SQLite两种测量范围。
- `test/`：状态、队列、持久化、运行调度、IPC、恢复及跨语言测试。

数据库与重启说明见 [当前状态和券商核对](docs/08-recovery.md)。
通信说明见 [Python/C++](docs/07-python-cpp.md)，富途使用见 [适配器说明](adapters/python/README.md)。
构建命令和实验原始记录见 `docs/engineering/`。
