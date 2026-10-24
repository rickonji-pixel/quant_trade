# quant_trade

C++20 交易执行框架，逐步实现订单处理、账户维护、持久化和恢复。
Python 研究平台负责策略决定，C++ 负责执行和账户状态。

## 当前实现

- CMake 构建交易核心静态库、主程序和独立测试程序。
- 单生产者、单消费者有界队列；固定槽位订单池。
- 整数金额、现金和持仓预留、基础数量与价格检查。
- `Engine::place()`：检查请求、生成候选状态、提交存储队列；确定未入队时撤回准备。
- 主程序目前仍是队列通信示例，没有接入交易事件循环。

存储成功回执、真实数据库、成交处理、Python 计划连接、券商连接、
重启恢复和部署保障尚未完成。存储请求入队不表示已经保存或已经发单。

## 构建与测试

需要支持 C++20 的编译器、CMake 3.20 或更新版本；下面使用 Ninja。

```sh
cmake -S . -B build/debug -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build/debug
ctest --test-dir build/debug --output-on-failure
```

优化版使用独立目录：

```sh
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/release
ctest --test-dir build/release --output-on-failure
```

Clang/GCC 可另外构建检测版本。地址/未定义行为检测与线程竞争检测分开运行：

```sh
cmake -S . -B build/address -G Ninja -DCMAKE_BUILD_TYPE=Debug -DQUANT_SANITIZER=address-undefined
cmake --build build/address
ctest --test-dir build/address --output-on-failure

cmake -S . -B build/thread -G Ninja -DCMAKE_BUILD_TYPE=Debug -DQUANT_SANITIZER=thread
cmake --build build/thread
ctest --test-dir build/thread --output-on-failure
```

检测版本有额外开销，不能用它的耗时描述正常版本的性能。
不同编译器及运行平台对这些检测工具的支持需要实际确认。

## 当前验证范围

2026-10-24，在 macOS ARM64 / Apple Clang 21 环境中，以下四个测试程序
在 Debug、Release、地址与未定义行为检测、线程竞争检测四种构建中均通过：

| 测试 | 覆盖内容 |
| --- | --- |
| `order_preparation` | 买卖预留、金额边界、数量步长、报价单位、持仓上限、整数溢出 |
| `engine_prepare` | 候选状态与已确认状态分离、等待期间拒绝新单、队列满撤回与重试、序号延续及耗尽、非法启动状态 |
| `order_pool` | 单槽位占用、错误归还、重复归还、槽位复用时清空订单 |
| `spsc_queue` | 满空边界、数组下标绕回、双线程传递二十万条消息的内容、顺序和数量 |

这些结果只覆盖实际执行的测试路径，不是完整并发正确性证明。
队列测试覆盖数组槽位绕回，尚未覆盖 `size_t` 计数器溢出边界；
没有完成 Linux/x86 验证、真实券商联调、端到端交易测试或性能基准。
当前空闲启动入口的检查也不替代完整的数据库校验和券商对账。

## 运行约束

- 第一版为一个账户、一个标的、只做多、不借钱、同时一笔活动订单。
- 只有交易线程访问 `Engine` 并修改交易状态；跨线程传递值的副本。
- 一条队列固定一个生产线程和一个消费线程，不覆盖满队列中的旧数据。
- 订单池指针只在交易线程内使用，归还后不再使用旧指针；当前池没有代际编号保护。
- 关键订单记录确认保存成功后，才允许提交券商。
- 当天接收并保存交易计划，下一交易日到执行窗口才重新核验和执行；接收计划不直接发单。
- 保存结果或发单结果未知时保留现场，先查询核对；不把未知结果当作确定失败重发。

这些是整个工程的目标约束，尚未实现的环节以上方当前状态为准。
