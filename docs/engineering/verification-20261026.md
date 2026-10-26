# 独立服务与Unix socket验证（2026-10-26）

验证对象是本次源码的临时副本。仅在副本中使用reference/CMakeLists.txt、reference/trading_runtime.cpp和reference/recovery_decision.cpp；正式仓库保留用户亲写空位和根CMake。

- Debug完整CTest：17/17通过。
- 最后增加显式--mode参数后，重建cpp_trader并重跑python_bridge通过，含16项Python用例。
- 地址/未定义行为检测：trading_runtime、unix_plan_server、python_bridge，3/3通过。
- 正式待亲写版本的trading_runtime.cpp通过C++20语法检查；Python名称检查通过。
- 测试覆盖：独立启动和空闲常驻、决策先启动、决策进程重启、持久化接单回执、断线丢回执后原编号查询、重复/冲突计划、正常交易重启后的查重、半帧和坏帧、慢读客户端、队列满的明确未接管、终端进程组SIGINT的收尾、SDK未知结果不重复提交。
- 本机执行环境的沙箱不允许bind Unix路径；实际socket测试在自动审批允许后于临时目录执行。

全部测试使用离线券商或假SDK；没有启动OpenD或向富途发送真实/模拟盘订单。测试不能替代富途环境实测，也不证明性能指标。本次没有运行性能基准。

主线程保持原有轮询结构，未增加epoll/kqueue事件循环；Unix收发非阻塞，每轮有限预算。当前确认缓存最近128笔，超出范围保守返回StaleId并停止自动发送等待核对。
