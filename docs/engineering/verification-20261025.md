# 工程验证记录（与学习报告分开）

2026-10-25，macOS ARM64，AppleClang 21，C++20，SQLite 3.54。验证对象为独立副本：与交付代码相同，仅用reference中的交易主循环与恢复判断填入用户保留空位，并使用reference/CMakeLists.txt。

- Debug完整16个CTest目标通过；之后恢复身份/从未提交证据等边界修改，重跑IPC、恢复和Python跨语言测试通过。
- AddressSanitizer + UndefinedBehaviorSanitizer完整16个目标通过；后续冷启动身份与证据变更，重新构建并运行IPC、恢复、SQLite、Python四个目标通过。
- ThreadSanitizer：SPSC、存储线程、主循环三个并发目标通过。后续变更在启动/离线恢复路径，不在这三个并发算法中。
- Python与C++通过真实socketpair交换消息，真实SQLite记账，两笔订单完成；同一数据库在保存空闲检查点后再次启动，订单编号继续递增。
- 未知SDK提交异常：只调用一次，核心保留预留资金，Python保留attempting记录。
- 实际运行cpp_recover重放离线演示数据库；在独立故障夹具中模拟准备保存后尚未外发，导入NeverSubmitted证据，释放预留并保存检查点。
- quant_lab真实公开接口验证：使用原stage3_demo在/tmp生成的合成冻结版本，调用load_release与Worker.decide，返回target=1。未修改原研究任务。首次受工具沙箱限制无法读取ps，随后在批准的本机执行环境中完成。
- Release基准三轮原始结果在同目录JSON。core：100000笔；sqlite：2000笔；都预热128笔，最多64笔在途，闭环负载。core约362万—631万笔/秒，P99约6.9—12.9微秒；sqlite约2208—2354笔/秒，P99约12.7—17.7毫秒。样本较短、未固定CPU，数字用于学习对比，不作为容量承诺。均不含富途网络链路。
- LLDB能解析目标和断点，run阶段未返回，已停止本任务调试进程；未宣称完成真实断点单步。学习报告提供用户本机复现命令。
- 富途适配器进行了SDK合同替身测试，未连接OpenD、未发真实或模拟订单。官方模拟盘无法查询逐笔成交与订单费用，因此实现要求明确的最终记账凭据，不猜费用。
- 交付源码中的两处用户核心仍返回NotImplemented；正式根CMake由用户补写。以上通过结果不能误说成留空源码已经完成主循环。

官方接口依据：
- https://openapi.futunn.com/futu-api-doc/trade/get-order-fill-list.html
- https://openapi.futunn.com/futu-api-doc/trade/order-fee-query.html
- https://openapi.futunn.com/futu-api-doc/trade/get-order-list.html
