# quant_trade

C++20 交易执行框架。Python 负责研究和策略决定，C++ 负责订单执行、账户及风险状态。

## 当前单元

已完成一个账户、一个标的的多订单准备—保存—提交链路。数组订单池、本地环形队列和三个准备/提交核心状态转换均为使用者亲写；说明见 [多订单实践](docs/04-multiple-orders.md)。编号索引使用固定数组 OrderIndex，最多64项、128桶，运行中不扩容、不逐单分配。

正在完成 [多订单成交回报与终态回收](docs/05-order-reports.md)：累计值校验、每单预留、重复判断、队列背压、保存回执分流、SQLite记录及测试配套已安装。以下三个核心函数已由使用者填写：

- `src/order_report.cpp`：`apply_report_accounting`，计算成交/费用增量和预留变化。
- `src/engine.cpp`：`publish_order_update`，发布保存请求并推进工作状态。
- `src/engine.cpp`：`on_order_report_storage_confirmed`，推进已确认快照并回收终态订单。

CMake 继续由使用者维护，需要加一个源文件、两个测试名称及一条存储库链接语句，见本单元说明。

命名已区分：BrokerOrderReport / broker_report 是券商输入回报；StorageSnapshot / storage_snapshot 是本地待保存或已保存的账户及本单快照；StorageAck 是存储确认回执。

本次使用当前用户实现，在临时副本中仅补齐 CMake 构建登记，Debug 的11个测试程序全部通过；包括真实 SQLite 存储线程、买卖交错、重复回报、终态保存失败/超时、容量背压，以及受监测交易核心路径的普通 C++ new/delete 检查。没有临时补写核心函数。正式 CMake 仍待使用者调整。此前参考实现通过了地址/未定义行为检测，本次命名调整后未重新执行该检测；测试不代替性能基准，也不覆盖真实券商。

已有基础包括整数金额与风控、跨线程 SPSC 队列（单生产者单消费者）、SQLite事务与独立存储线程、工作账户/已确认账户分离、保存关联、提交重试与超时。交易状态始终由一个交易线程修改。

## 仍未完成

- 使用者调整正式 CMake 登记，运行本单元全部测试。
- 模拟券商撮合与回报、实际交易主循环。main 仍是队列示例。
- 活动订单重启恢复与券商核对；get_latest 仅是最后一条本地记录。
- Python 计划接入、多标的持仓、多账户隔离、真实券商接入。
- 性能基准、瓶颈定位、Linux 实测和上线验证。

当前 BrokerGateway 是适配接口，RecordingBroker 是测试替身；Submitted 不等于券商确认或成交。

## 构建与验证

需要 C++20 编译器、CMake 3.20+、Ninja 和 SQLite 3.37+。
运行：

```sh
cmake -S . -B build/debug -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build/debug
ctest --test-dir build/debug --output-on-failure
```

Release 使用独立目录 build/release 和 -DCMAKE_BUILD_TYPE=Release。
地址及未定义行为检测使用 -DQUANT_SANITIZER=address-undefined；线程竞争检测使用 -DQUANT_SANITIZER=thread，分别独立构建。
检测版本的耗时不能作为正常版本的性能数据。

## 约束

交易状态只由交易线程修改，存储线程通过值副本交接。
新订单使用工作账户做风控，不能复用已经被其他订单预留的资金或持仓。
保存成功后才允许提交券商；结果未知时暂停核对，不自动重发。
待发订单按接受顺序提交，队首暂忙会阻止本轮继续发送后续订单；它不是等待成交的限制。
已有未完成订单的数据库不能当作空闲账户直接启动。
