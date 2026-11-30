# P0 最小可信回测闭环 - 实施计划

实施顺序即任务编号顺序；每个任务自验通过并记录 Completion Evidence 后再进入下一个。构建目录统一为 `build/bt-o2`（Release、Ninja），命令形态：

```bash
cmake -S . -B build/bt-o2 -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/bt-o2
ctest --test-dir build/bt-o2 --output-on-failure
```

仓库约定：测试自带 main，使用 `test/test_support.h` 的 `TestChecks::check(bool, "中文检查名")` 与 `finish()`；代码中文注释、无 emoji。

## Task 1: backtest 模块骨架与定点有理数工具

- **Status**: `pending`
- **Completion Evidence**:
  - 2026-11-01 实施方式变更：此前由 AI 直接落盘的全部代码已按用户要求删除（backtest/ 整目录、test/backtest_test.cpp、根 CMakeLists 的 4 处修改、build/bt-o2）。改为"AI 展示代码 + 用户手写"模式重新实施，旧证据作废，完成后重录。
- **Priority**: high
- **Depends On**: None
- **Description**:
  - 新建 `backtest/CMakeLists.txt`：静态库 `trader_backtest`（PUBLIC link `trader_core`、PUBLIC include `backtest/` 目录、cxx_std_20）；根 CMakeLists 在 `add_subdirectory(adapters/local_sim)` 后增加 `add_subdirectory(backtest)`。
  - 新建 `backtest/rational.h`（header-only）：
    - `std::int64_t parse_decimal_scaled(std::string_view text, std::int64_t scale)`：十进制字符串精确解析到 scale 整数（拒绝符号异常/多小数点/非数字/溢出）。
    - `struct Rational`：`__int128` 分子分母（正值域，构造时约分或比较时交叉相乘），提供四则、比较、`floor_div`、`round_half_up`（ROUND_HALF_UP，正值= floor(x+1/2)，实现需对负数也正确）、`ceil_to`/`floor_to`（按 tick 或分位）。
    - 费用工具：`fee_cents(notional_cents, side, 费率分数...)` 严格按 Python 三项各自 money() 口径；金额桥接 `cents <-> scale=10000`（×100）。
    - `format_money_cents`（2 位小数字符串 "4320.00"）、`format_decimal_canonical`（去尾零的十进制，用于 raw_close/指标 8 位）。
  - 先让空骨架能配置构建通过（库可以先只有一个占位源或仅 INTERFACE 思路：静态库至少含 bar_loader 占位会在 T2 加入；本任务允许暂时不挂库目标，仅先建目录与 rational 单测可编译方案——优先选择本任务即建库并放一个 `routines.cpp` 占位，T2/T4 追加源文件）。
- **Acceptance Criteria Addressed**: AC-2, AC-9, AC-11
- **Test Requirements**:
  - `rule` TR-1.1：rational 单测覆盖：`"10.8"→108000(scale1e4)`、`"0.01"→100`、非法输入拒绝；ROUND_HALF_UP 含半位 tie（如 0.125→0.13 口径用 8 位/2 位例子各一）；CEILING/FLOOR 到 tick；4320*0.001 费用=4.32、3920*0.001=3.92；51/100 预算与 11.00 价/lot100 算出 q=400；证据=ctest 输出。
  - `rule` TR-1.2：`cmake --build build/bt-o2` 在 `-Wall -Wextra -Wpedantic` 下零警告；证据=构建日志。
  - `rubric` TR-1.3：定点 API 风格；scale 1-5；1=浮点混入/API 含混，3=可用但口径散落，5=全部对账数值只有一种入口、注释写明 Python 对应函数；threshold >=4；证据=头文件自审+Review。
- **Notes**: 禁止 double/long double；速率常量用分子分母（commission=1/1000、invest=51/100）。

## Task 2: 行情/规则类型、CSV 加载与防前视视图

- **Status**: `pending`
- **Completion Evidence**:
  - 同 Task 1 的 2026-11-01 实施方式变更说明，旧证据作废，完成后重录。
- **Priority**: high
- **Depends On**: Task 1
- **Description**:
  - `backtest/sim_types.h`：`struct Bar { std::string date; std::int64_t open,high,low,close,volume,amount; /*scale 或整数股数*/ std::int64_t up_limit,down_limit; bool has_limits; }`；`struct SimRules`（initial_cash_scale、lot、price_tick_scale、slippage/commission/minimum_fee/sell_tax/transfer_fee/invest_fraction/dividend_tax 以 Rational 持有、model 字符串），含与 Python 一致的 11 键校验。
  - `backtest/bar_loader.{h,cpp}`：加载 CSV（表头固定列名、顺序不强求）；可选 `up_limit/down_limit` 同生同灭；校验 FR-1 全部规则；升序唯一日期；输出 `std::vector<Bar>` 连续存储。
  - `backtest/rules_loader.{h,cpp}`（可并入 bar_loader 文件对）：加载 JSON **不引入第三方库**——P0 规则文件键值简单，手写极简 JSON 解析或复用仓库已有解析（先 grep 确认无可复用再手写，仅支持平铺对象、字符串/数字标量）；键集合恰好 11，多一个少一个都拒绝。
  - `backtest/history_view.h`：构造时给 vector 引用与当前下标 k，只暴露 size=k+1 与 const 下标 [0,k]，越界返回不可得（断言/异常边界，不含未来 bar 的任何访问途径）。
  - 数据文件：`backtest/data/hand_synthetic.csv`（6 天 fixture：open/close=(10,10),(10,10.5),(11,11),(10.8,10),(9.8,10.3),(10.4,10.5)，high=max+1、low=min-1，volume 100000、amount 1000000，无涨跌停列）；`backtest/data/hand_rules.json`（11 键，值与 quant_lab fixtures.rules 完全一致：initial_cash "10000"、lot_size 100、commission "0.001"、四个零、slippage "0"、invest_fraction "0.51"、price_tick "0.01"、model next_open_v1）。
- **Acceptance Criteria Addressed**: AC-3, AC-4, AC-9
- **Test Requirements**:
  - `rule` TR-2.1：loader 合法用例=两个数据文件（edge 文件在 T7 补齐后同样必须通过）；非法用例≥8 种（重复日期、乱序、OHLC 关系、量 0、只出现一个涨跌停列、坏日期、缺列、价格非正）全部拒绝且不产生半成品 vector；证据=单测。
  - `rule` TR-2.2：rules 加载：11 键恰好集合、model 错误拒绝、数值越界（费率区间、invest_fraction 区间）拒绝；hand_rules.json 加载成功且 invest_fraction=51/100；证据=单测。
  - `rule` TR-2.3：视图在 k=2 时 size=3、访问 index 3 失败、拿不到底层 vector；证据=单测。
  - `rubric` TR-2.4：错误信息可诊断性；scale 1-5；threshold >=4；证据=自审列出全部错误信息文案。
- **Notes**: CSV 单元格保留原始 close 字符串副本（`std::string raw_close_text`）供 canonical 输出对齐 Python 原始 token。

## Task 3: 同线程即时存储与日切结算驱动冒烟

- **Status**: `pending`
- **Priority**: high
- **Depends On**: Task 2
- **Description**:
  - `backtest/inline_storage.h`：`void drain_storage(StorageRequestsQueue&, StorageAcksQueue&)`：弹出全部请求（容量 16，逐弹），对每个 snapshot 回 `StorageAck{sequence, 0}`；调用方随后 `engine.poll(now)`。另提供队列空断言辅助。
  - 冒烟测试（直接进 backtest_test，不产生产物文件）：
    - 构造初始快照（purpose=StateUpdate、reserved=0、order.id=0、cash=1e8 scale 单位=10000.00）、两个 SPSC 队列、一个最小 BrokerGateway 桩（try_submit 恒返回 Submitted 并复制订单）、合成时钟 `epoch+minutes(day)`。
    - 第一天：place 一笔 100 股、限价 110000 的买单（OrderLimits：max_order_quantity/max_position 给大值、buy_quantity_step=lot=100、price_tick=100、fee_reserve 取足够值）→ drain → poll；断言无 halted、订单已被桩接管、committed sequence 前进。
    - 以"日终 confirmed 账户 + available=position、reserved 清零、sequence/max_order_id 接续"重建第二个 Engine，断言新引擎可接受 id+1 的卖单（验证 T+1 结算形态）。
  - 先读 `include/spsc_queue.h` 确认 push/get_front/pop_front 确切 API 与满队列行为再写。
- **Acceptance Criteria Addressed**: AC-1, AC-6, AC-11
- **Test Requirements**:
  - `rule` TR-3.1：冒烟全绿：两 Engine 场景 place/poll 均成功、`get_halted()==false`、第二引擎卖单准备不返回 InsufficientPosition、序列/编号严格接续；证据=ctest。
  - `rule` TR-3.2：drain 后两个队列均为空（每日收尾不变量）；证据=单测断言。
  - `rule` TR-3.3：同一天全部 Engine 调用使用同一合成 now；证据=代码审查 + 注释。
- **Notes**: 不修改 Engine；若冒烟暴露必须改 Engine 才能驱动，立即停下与用户对齐（Blocked）。

## Task 4: SimMatchingBroker 撮合与费用

- **Status**: `pending`
- **Priority**: high
- **Depends On**: Task 3
- **Description**:
  - 新建 `backtest/sim_matching_broker.{h,cpp}`，`final` 同时实现 `BrokerGateway` 与 `BrokerReportSource`，结构仿 ScriptedBroker：固定数组最多 64 笔已接管订单（复制 Order，不持有引用）、`LocalQueue<BrokerOrderReport,16>`、零逐单堆分配。
  - `try_submit`：字段基本校验通过即复制订单并首次返回 `Submitted`（绝不 RetryLater）；畸形订单 Rejected。
  - `set_execution_bar(const Bar*, const SimRules*)`：driver 每日先于 poll_reports 设置当日 bar。
  - `poll_reports(now)`：对每笔"已接管且未出终态回报"订单按 FR-6 顺序评估**一次**，产出恰好一条 `done=true` 累计回报：成交= `{qty, qty*报价_scale, fee_scale}`；拒绝=`{0,0,0,true}`；报价与费用全部走 rational.h（滑点买 CEIL/卖 FLOOR 到 tick；费用三项各自半入到分再 ×100）。
  - 维护每单 reported 标志；get_front/pop 转发现有 LocalQueue。
  - 提供测试用 getter（accepted count、每条终态回报副本）。
- **Acceptance Criteria Addressed**: AC-5, AC-2
- **Test Requirements**:
  - `rule` TR-4.1：成交用例：买 400@open10.80/slippage0 → amount=4320.00、fee=4.32；卖 400@9.80 → 3920.00、fee=3.92；值以 scale 整数断言；证据=单测。
  - `rule` TR-4.2：拒单分支：open==up_limit 买拒、open==down_limit 卖拒、滑点后报价>high（用 slippage>0 的 rules 构造）拒、报价突破 buy limit 护栏拒、卖价<卖限价拒；全部为零量 done 单条回报；证据=单测。
  - `rule` TR-4.3：每单终态回报恰一条；重复 poll_reports 不重复发；T 日 set bar 不会成交 T 日尚未接管的单（时序由 T5 driver 保证，broker 层用"先接管后 set bar/poll"顺序用例固化）；证据=单测。
  - `rubric` TR-4.4：与 ScriptedBroker 的范式一致性；scale 1-5；threshold >=4；证据=对照阅读两文件。
- **Notes**: 费用与报价的 Python 对应行在注释中标注（account.py 行号）。

## Task 5: 策略接口、MA 双均线与 SimDriver 端到端

- **Status**: `pending`
- **Priority**: high
- **Depends On**: Task 4
- **Description**:
  - `backtest/strategy.h`：`struct PositionInfo { std::int64_t quantity; bool has_position; }`、`struct Decision { int target; std::string reason; }`、`class Strategy { virtual Decision decide(const HistoryView&, const PositionInfo&, ...) =0; }`。
  - `backtest/ma_cross_strategy.h`：参数 short=2/long=3；SMA 用 Rational 精确计算（close scale→有理数），严格 `MA_short > MA_long` →1 否则 0；历史不足 long 根 target=0；reason 中文且非空（对齐 validate_decision）。
  - `backtest/sim_driver.{h,cpp}`：组装输入（bars、rules、strategy、params、reserve_band Rational 默认 10/100），实现 FR-5 日循环：
    1. 早晨以结算快照新建 Engine（队列与 broker 全周期复用；断言队列为空、上一 Engine 无活动单）。
    2. 若有昨日 PendingSignal：买单限价=`ceil_tick(close_y*(1+band))`、卖单限价=1 tick；`fee_reserve`=按 close_y*(1+band) 的 notional 逐费用项向上取整到分×100；OrderLimits（max_order_quantity/max_position 取足够大或规则推导、buy_quantity_step=lot）；place→drain→poll（订单当日被 broker 接管）。
    3. broker.set_execution_bar(今日) → poll_reports → 逐条 front/on_order_report/pop，每条后 drain→poll；断言 Engine 未 halted、终态后无活动订单。
    4. 记录 fill（终态非零回报→映射 id 为 `order-{int_id}`；价格/金额/费用 scale→Python 口径字符串；q==0 的信号在 Python 会消耗编号但不下单：driver 维护编号计数器，非 hold 决策即自增、零量不 place）。
    5. 视图推进到今日；strategy.decide → target；目标变化时算量（买单严格复刻 order_quantity 的 floor+while 递减，现金取 confirmed 账户；卖单=全持仓），形成次日 PendingSignal。
    6. mark：cash/position 取 confirmed 账户；market_value/equity 用 rational 半入到分；raw_close 用 CSV 原始 token；receivable 恒 "0.00"。
    7. 末日仍有 pending → orders 中写 expired（从不下单给 Engine）。
  - 输出内存结果结构（供 T6 序列化）。
- **Acceptance Criteria Addressed**: AC-6, AC-1, AC-4
- **Test Requirements**:
  - `rule` TR-5.1：fixture 端到端：fills 恰 2 笔且 id/date/side/qty/price/notional/fee 与"先跑 Python 固化"的数值表完全一致；order-3 expired；daily 6 条 equity 序列一致（先在实现开始时运行 Python 得到基准文件，路径记录于证据）；证据=单测输出。
  - `rule` TR-5.2：全程 Engine `get_halted()==false`、日切队列空、无活动订单；现金/持仓流水非负；证据=单测断言。
  - `rule` TR-5.3：策略在 k<long-1 不出买信号；严格大于（MA 相等日 target=0）有专门用例（fixture day4 即相等情形）；证据=单测。
  - `rubric` TR-5.4：日循环可读性与不变量表达；scale 1-5；threshold >=4；证据=自审+Review。
- **Notes**: 若实际 Python 数字与背景中的手算不符，以 Python 为准并在报告记录差异原因；禁止改 C++ 去"凑数"而绕过口径。

## Task 6: metrics、确定性 JSON、CLI 与 CMake/CTest 接入

- **Status**: `pending`
- **Priority**: high
- **Depends On**: Task 5
- **Description**:
  - `backtest/metrics.{h,cpp}`：严格复刻 report.py：peak 从 initial 起逐日 max、drawdown 取 max((peak-eq)/peak)；return=(final/initial-1) 半入 8 位；max_drawdown 半入 8 位；net_profit 2 位；trade_count=fills 数；total_fees 求和 2 位；ending_cash/quantity/receivable 取末日。
  - `backtest/canonical_output.{h,cpp}`：手写 JSON 输出（不引第三方），所有对象键按字典序、紧凑分隔符（与 Python `json.dumps(..., sort_keys=True, separators=(",",":"))` 风格一致）、ensure-ascii 直接写 UTF-8、无 NaN/Inf、无墙钟；fills/daily/metrics/orders/assumptions 五类。
  - `backtest/backtest_main.cpp`：CLI `--csv --rules --output --short=2 --long=3 --reserve-band=0.10`；中文 stderr 错误、非零退出；输出末尾换行。
  - `backtest/CMakeLists.txt` 挂齐全部源文件并新增 `cpp_backtest` 可执行文件；根 CMakeLists 测试 foreach 列表加入 `backtest`，foreach 之后追加 `target_link_libraries(backtest_test PRIVATE trader_backtest)`；`test/backtest_test.cpp` 汇总 T1-T5 全部测试用例（单 main、TestChecks 风格）。
- **Acceptance Criteria Addressed**: AC-8, AC-9, AC-10, AC-6
- **Test Requirements**:
  - `rule` TR-6.1：运行 cpp_backtest 产出合法 JSON（python3 -c json.load 成功），键序确定性：同输入两次输出 sha256 相同；证据=shell 输出。
  - `rule` TR-6.2：metrics 数值与 Python 基准逐项一致（return/maxdd 8 位、2dp 字段、trade_count）；证据=单测+T7 对账。
  - `rule` TR-6.3：`ctest --test-dir build/bt-o2` 中 backtest 与全部既有测试通过；证据=完整 ctest 日志。
  - `rule` TR-6.4：CLI 坏参数（缺文件、坏 band、short>=long）非零退出；证据=手工命令记录。
- **Notes**: JSON 数值一律以字符串承载金额（与 Python 一致），quantity/trade_count 为 JSON 整数。

## Task 7: Python 对账工具、edge 数据集与 CTest 对账用例

- **Status**: `pending`
- **Priority**: high
- **Depends On**: Task 6
- **Description**:
  - `backtest/data/edge_cases.csv`：带涨跌停列的连续交易日数据，价位设计需在 MA(2,3) 下依次产生：① 金叉→次日 open==up_limit 买单被拒；② 再次金叉买入成交→死叉→次日 open==down_limit 卖单被拒（持仓保留）→再次死叉信号次日正常卖出；③ 末尾金叉→期末 expired。具体价位实现时反推并先跑 Python 验证事件序列，再落盘。
  - `tools/reconcile_backtest.py`（零三方依赖，仅 stdlib + quant_lab）：
    - `QUANT_LAB_ROOT` 默认 `<repo>/../quant_lab`；加入 sys.path。
    - 从同一 CSV 构造 bundle：metadata 仿 fixtures（synthetic、event_coverage reviewed、event_evidence 写明空事件、history_availability verified、HAND/1d/raw、share/CNY）、calendar=CSV 日期、bars（available_date=date；有涨跌停列则透传）、factors 全 1、events=[]、suspensions=[]；scope history_start=start=首日、end=末日。
    - 规则读同一 hand_rules.json；注入与 C++ 同义的 MA decide（2/3、严格大于）调 `core.backtest.run`。
    - 运行 `cpp_backtest` 两次到临时输出，sha256 必须相等；JSON 解析后逐字段比对：fills 全字段（Decimal 归一化数值）、daily 全字段、metrics 全字段；orders 比 id/side/quantity/status/decision_date/execution_date（reason 不参与差异判定）。
    - 对 fixture 与 edge 两份数据循环执行；任何不一致打印结构化 diff 并退出 1；全部通过打印两个数据集的 PASS 行与 SHA。
  - 根 CMakeLists 注册：`if(EXISTS ${quant_lab_dir})` 时 `add_test(NAME backtest_reconcile COMMAND ${Python3_EXECUTABLE} ...)`，传入二进制路径 `$<TARGET_FILE:cpp_backtest>`、CSV 目录、rules 路径、QUANT_LAB_ROOT；不存在则 STATUS 提示并不阻塞本机构建（Review 时本机必须存在并通过）。
- **Acceptance Criteria Addressed**: AC-7, AC-8, AC-10
- **Test Requirements**:
  - `rule` TR-7.1：两数据集对账 PASS、退出 0；fills/daily/metrics/orders 全等；证据=脚本完整输出。
  - `rule` TR-7.2：人为制造一处差异（临时改一个 CSV 价位跑 C++、Python 用原件——或加 `--self-check-mutate` 隐藏开关不允许，改用临时复制目录方式）时脚本非零退出且 diff 指出首个不一致字段；验证后还原；证据=命令记录。
  - `rule` TR-7.3：`ctest -R backtest` 含 backtest 与 backtest_reconcile 均通过；证据=ctest 输出。
- **Notes**: 对账脚本与 C++ 各自独立实现 MA 逻辑（不共享代码），互相充当独立参照。

## Task 8: P0 工程报告与设计说明

- **Status**: `pending`
- **Priority**: medium
- **Depends On**: Task 7
- **Description**:
  - 新建 `docs/engineering/backtest-p0-macos-20261031.md`，内容只允许写实测值：
    - 架构：回测/实盘同构示意（Engine 不动，三个替换点：合成时钟、SimMatchingBroker、即时存储；日切结算重建）。
    - 口径表：Python 函数/行号 ↔ C++ 文件/函数；定点与桥接规则；reserve_band 假设。
    - 复现命令（配置/构建/ctest/对账/双跑 sha256）；fills 与 daily 全表；metrics；两个 SHA-256；ctest 通过摘要。
    - 边界与 Non-Goals、已知偏差（reserve_band 外跳空、factor≠1、事件、多标的、ledger 不输出等 P1 项）。
    - 设计说明及核验依据（为什么不用浮点、为什么每天重建 Engine 而不是长驻加 settle、为什么回报用累计值、零量拒单回报如何释放预留、T+1 在系统里如何保证、Python 不一致怎么二分排查、能否上 tick/多标的、确定性如何保证、资金预留为什么用 band）。
- **Acceptance Criteria Addressed**: AC-10, AC-12
- **Test Requirements**:
  - `rule` TR-8.1：报告每个数字都能在本任务证据命令输出中找到；Review 者按报告从零重跑得到相同 SHA 与 metrics；证据=Review 记录。
  - `rubric` TR-8.2：设计取舍的可核验性按 AC-12 锚点评分，threshold >=4；证据=Review 评分与理由。
- **Notes**: 报告日期 2026-10-31；不写任何未跑过的性能/收益数字。
