# P0 最小可信回测闭环（单标的日线 / 回测实盘同构）- 产品需求文档

## Overview

- **Summary**：在 quant_trade 仓库新增 `backtest/` 模块，**零改动复用现有交易核心 Engine**，实现单标的日线回测：T 日收盘产生信号、T+1 日开盘按滑点报价成交、费用与资金口径与 quant_lab Python 参考实现逐位一致，并以确定性 JSON 输出 fills / daily / metrics。
- **Purpose**：验证三项工程要求：① 回测路径与实盘路径共用同一套下单/预留/记账/回报代码（同构）；② 回测结果可对账、可复现、无前视；③ 工程风格与仓库既有热路径代码一致（noexcept、固定容量、无逐单堆分配、中文注释）。
- **Target Users**：回测引擎维护者和策略研究人员。

## Goals

- 复用 `Engine`/`prepare_order`/`check_prepare_order_report_update` 等既有核心，不复制一套"回测专用记账"。
- 成交模型、费用、下单数量、NAV 与指标的**数值口径 100% 复刻** quant_lab `core/backtest.py` + `core/account.py`（Decimal 口径）。
- 与 Python 参考实现做**自动化逐笔/逐日对账**，对账脚本纳入 CTest。
- 同输入双跑输出字节级一致（SHA-256）。
- 明确写出边界与假设，产出可复核的工程报告。

## Non-Goals（P0 明确不做）

- 多标的、组合层资金分配、tick/订单簿撮合、部分成交、多笔挂单。
- 公司事件（分红/拆股）：fixture 事件为空，CSV 也不携带事件。
- 复权因子 ≠ 1 的数据（P0 因子恒为 1；因子调整在 P1）。
- SQLite 持久化、多线程、网络、真实行情接入。
- 限价单全套语义：P0 限价仅作为 Engine 必需字段与资金预留/记账护栏，成交模型是 Python `next_open_v1`（次日开盘、滑点报价、市价口径）。
- 策略参数寻优、walk-forward、Sharpe/年化等 Python metrics 之外的统计（metrics 仅复刻 `core/report.py` 的 10 个字段）。

## Background & Context

既有交易核心已提供完整的下单生命周期：`place → 存储确认 → broker 提交 → 成交回报 → 记账 → 存储确认 → 回收`。回测与实盘的差异只有三处外部协作者：时钟、BrokerGateway/BrokerReportSource、存储。P0 用最小适配把三者替换为确定性仿真：

- **时钟**：合成单调时钟 `now_T = epoch + T 分钟`（T 为交易日序号），同一天所有操作同一 `now`，绝不触发 storage 2s / broker 1s 超时。
- **存储**：同线程即时 ACK。driver 在每次 `place`/`on_order_report` 后把 `StorageRequestsQueue` 中的请求全部弹出，回 `StorageAck{seq, error_code=0}` 压入 `StorageAcksQueue`，再调 `engine.poll(now)`。
- **券商**：新写 `SimMatchingBroker`（结构仿 `adapters/local_sim` 的 `ScriptedBroker`），`try_submit` 首次即返回 `Submitted`（绝不返回 RetryLater，避免 1ms 退避门控与跨日合成时钟触发 BrokerSubmitTimeout）；T+1 日 `poll_reports` 时对已接管订单按当日 bar 产生**恰好一条** `done=true` 累计回报（成交或零量拒单）。

**T+1 结算的关键机制（已核对源码）**：`BoughtPositionAvailability::AfterSettlement` 下，买单成交只增加 `position`，不增加 `available_position`（见 `src/order_report.cpp:44-49`）；Engine 无 settle 接口，实盘靠次日以外部确认的结算快照重启（见 `src/main.cpp:297-304` 注释）。因此 driver **每个交易日早晨用"日终结算快照"重建 Engine**：现金/持仓取昨日 confirmed 账户、`available_position=position`、预留清零、无活动订单、`sequence` 与 `max_order_id` 接续。Engine 构造函数原生支持该启动形态（`src/engine.cpp:15-47`）。这同时保证"T 日收盘决策的卖单"在 T+1 早晨才下单（Python 侧卖单虽在 T 日生成 pending，但 T+1 才执行，行为等价）。

**Python 对账基准口径（已逐行核对）**：

- 每个交易日顺序：执行昨日 pending（`core/backtest.py:35-51`，事件日拒单→滑点报价→限价检查→`low≤价≤high`→开盘涨跌停检查→`account.fill`）→ bar 入 history → `decide(history, {quantity,has_position}, params)` 仅返回 `{target:0|1, reason}` → target 变化生成 pending（买单量按当日 close 与 `invest_fraction` 计算，卖单全平）→ `mark(day, close)`；期末 pending 标 expired。
- `quote_price`：`ref*(1±slippage)` 按 price_tick 取整，买 ROUND_CEILING、卖 ROUND_FLOOR（`account.py:22-30`）。
- `fees`：三项各自先 `money()`（量化到 0.01，ROUND_HALF_UP）再相加：`max(minimum_fee, notional*commission) + notional*transfer_fee + (卖)notional*sell_tax`（`account.py:18-19`）。
- `order_quantity`：`q=floor(cash*invest_fraction/(quote_buy(close)*lot))*lot`，再逐 lot while 递减直到 `money(q*price)+fees(money(q*price)) <= cash*invest_fraction`（`account.py:77-84`）。
- `mark`：`equity = cash + receivable(0) + money(qty*raw_close)`（`account.py:115-119`）。
- `metrics`：initial/final equity、net_profit、return 与 max_drawdown 量化到 8 位小数、trade_count=成交笔数、total_fees、ending 三项（`report.py:6-21`）。
- 数值桥接：C++ `money_scale=10000`，Python 金额 2 位小数；桥接比率 ×100。**对账路径禁止 float/double**，费率用分数精确表示（0.51=51/100、0.001=1/1000），SMA 等比较用有理数。

**fixture 预期（实现时以 Python 实跑为准，禁止照抄预编）**：6 天数据（2024-01-02…01-09），MA2/MA3 严格大于：01-04 金叉买、01-05 open=10.80 成交 400 股、01-05 死叉、01-08 open=9.80 卖 400 股、01-09 金叉信号期末 expired；预期两笔 fills 与逐日 equity 由实现阶段先跑 Python 固化，再让 C++ 单测与对账脚本断言。

## Functional Requirements

- **FR-1 行情**：从 CSV 加载日线 `date,open,high,low,close,volume,amount[,up_limit,down_limit]`；校验日期格式/严格升序/唯一、`0<low≤min(o,c)≤max(o,c)≤high`、量额为正；涨跌停列要么全有要么全无，有时 `down≤low≤high≤up`。
- **FR-2 规则**：从 JSON 加载交易规则，键集合必须恰好为 Python `validate_rules` 要求的 11 个键（`initial_cash, lot_size, commission, minimum_fee, sell_tax, transfer_fee, slippage, invest_fraction, dividend_tax, price_tick, model`），`model` 必须为 `next_open_v1`；C++ 侧复用同样校验并拒绝多余/缺失键。
- **FR-3 防前视**：策略只能访问截止当日（含）的只读行情视图；撮合使用 T+1 日 bar，决策时看不到未来数据。
- **FR-4 策略接口**：`decide(只读历史, 持仓状态, 参数) -> {target:0|1, reason}`；内置 MA 双均线（默认 2/3，严格大于才 target=1）。
- **FR-5 日循环**：每日早晨以结算快照重建 Engine → 提交昨日信号订单（即时 ACK）→ broker 按当日 open 撮合并产生一条终态回报 → 即时 ACK 记账 → 收盘 mark → 策略决策并生成次日 pending（数量在决策时固定，次日不缩量）。
- **FR-6 撮合**：严格按 Python 顺序与口径——滑点报价（买 CEIL/卖 FLOOR 到 tick）→ C++ 限价护栏（买报价不得高于预留限价、卖不得低于 1 tick 限价）→ `low≤价≤high` → 若有涨跌停列：开盘涨停不买、开盘跌停不卖、报价不得突破涨跌停；任何拒绝产生 `{0,0,0,done=true}` 回报由 Engine 释放预留。
- **FR-7 费用与数量**：按 FR 背景中的 Decimal 口径用有理数精确计算买单量与买卖费用；`fee_reserve` 按决策日 close×(1+reserve_band) 逐费用项向上取整预留，保证实际费用永不超预留。
- **FR-8 输出**：确定性 JSON（键字典序、紧凑分隔、无墙钟、无随机性），含 `fills`（id,date,side,quantity,price,notional,fee）、`daily`（date,cash,quantity,raw_close,market_value,receivable,equity）、`metrics`（Python 10 字段）、`orders`（含 pending/filled/rejected/expired 状态）、`assumptions`。
- **FR-9 对账**：`tools/reconcile_backtest.py` 从**同一 CSV** 构造 Python bundle（factor 恒 1、events 空、available_date=date），注入同一 MA decide，运行 `core.backtest.run`，再运行 C++ 二进制两次，断言 fills/daily/metrics 经 Decimal 数值比对全等、orders 的 id/side/quantity/status/decision_date/execution_date 全等、两次输出 SHA-256 相同。
- **FR-10 测试**：纯单测（定点舍入、loader 校验、防前视视图、撮合各分支与费用、日切结算）+ 端到端 fixture 断言 + CTest 注册（含 Python 对账用例）。
- **FR-11 CLI**：`cpp_backtest --csv --rules --output [--short --long --reserve-band]`；校验失败非零退出并向 stderr 打印中文原因。

## Non-Functional Requirements

- **NFR-1 数值可信**：对账路径（loader→撮合→费用→数量→NAV→metrics→序列化）只用整数/有理数；`grep` 审计 backtest 目录不得出现 float/double/long double/<cmath>。
- **NFR-2 确定性**：输出不依赖墙钟、环境变量、迭代指针地址、文件系统枚举顺序；双跑字节一致。
- **NFR-3 风格一致**：中文注释、无 emoji；broker 接口 noexcept；热路径固定容量数组 + LocalQueue（broker 最多 64 笔已接管订单、回报缓冲 16），无逐单堆分配；错误默认值取失败侧。
- **NFR-4 不回归**：全新 Release 构建目录构建通过，既有全部 CTest 用例保持通过；trader_core 既有文件零改动。
- **NFR-5 可复核**：工程报告包含实测数字、命令、SHA-256、口径说明、边界清单与关键设计取舍。

## Constraints

- **Technical**：C++20、Apple Clang（macOS）、CMake ≥3.20、Ninja；顶层 `find_package(SQLite3 3.37 REQUIRED)` 仍生效（回测模块本身不链接 SQLite）；Python ≥3.10、无第三方依赖（quant_lab 本身零三方依赖）；quant_lab 位于 `../quant_lab`（可用 `QUANT_LAB_ROOT` 覆盖）。
- **Business**：不修改 Engine 与 trader_core 任何既有文件；P0 范围冻结，不顺手做 P1/P2。
- **Dependencies**：quant_lab `core` 包作为对账 oracle 存在且可导入。

## Assumptions

- 次日开盘成交价（含滑点）落在决策日 close×(1±reserve_band) 内（默认 band=0.10）；超出即按保守拒单处理，语义上对应 Python"超过限价/现金不足整笔拒单"的保守近似；fixture 与 edge 数据均不触发该近似与 Python 行为的差异。
- 每日开始时无跨日活动订单（T+1 模型下昨日订单当日必终态），日切重建 Engine 的不变量成立。
- 数据为前复权/原始价且 factor=1，无需复权调整。
- 合成时钟按"日"跳变，同一天内 Engine 的全部调用使用同一时刻。

## Acceptance Criteria

### AC-1: 交易核心零改动复用

- **Type**: `rule`
- **Given**: 实现完成后的工作树
- **When**: 运行 `git status --porcelain` 与 `git diff -- src include`（相对实现前）
- **Then**: `include/engine.h`、`src/engine.cpp`、`src/order_preparation.cpp`、`src/order_report.cpp`、`include/order*.h`、`include/account.h`、`include/storage_message.h`、`include/local_queue.h` 等 trader_core/既有文件均无修改；回测只通过 Engine 公开接口与既有纯函数接入
- **Pass Condition**: 上述路径 diff 为空；回测代码中不出现 Engine 私有成员访问或复制版记账逻辑
- **Evidence**: git 输出 + 代码审查；`docs/engineering/backtest-p0-macos-20261031.md` 中列出接入接口清单

### AC-2: 定点数值口径

- **Type**: `rule`
- **Given**: backtest 定点工具与其单元测试
- **When**: 运行 backtest_test 并对 backtest 目录做浮点审计
- **Then**: 十进制解析、ROUND_HALF_UP/CEILING/FLOOR、有理数比较、fixture 费用（买 4.32、卖 3.92 量级）与买单量（400 股）用例全部断言通过；对账路径源码无 float/double/long double/<cmath>/<random>
- **Pass Condition**: 相关单测通过且 grep 审计无命中（注释/字符串中的说明性文字不算）
- **Evidence**: ctest 输出 + grep 命令与结果写入报告

### AC-3: 行情加载与校验

- **Type**: `rule`
- **Given**: 合法 CSV 与各类非法 CSV（乱序/重复日期、OHLC 关系错、量为 0、涨跌停列残缺、价格越界、缺列、坏日期）
- **When**: 调用 loader
- **Then**: 合法数据按升序加载，可选涨跌停列正确识别；非法数据一律加载失败并给出中文原因
- **Pass Condition**: 单测中每个非法构造都被拒绝、合法 fixture/edge 文件加载成功
- **Evidence**: backtest_test 中 loader 用例

### AC-4: 防前视历史视图

- **Type**: `rule`
- **Given**: 已加载的 6 天 bar 序列
- **When**: 策略在第 k 日访问视图
- **Then**: 只能读到 [0,k] 的 bar，访问 k+1 编译期/运行期不可得；视图为只读
- **Pass Condition**: 单测证明越界访问被拒绝、可见切片长度=k+1；MA 决策用例只依赖截止当日数据
- **Evidence**: backtest_test 中 view 与策略用例

### AC-5: T+1 撮合与拒单语义

- **Type**: `rule`
- **Given**: SimMatchingBroker 与构造的 bar/rules/订单场景
- **When**: 次日 poll_reports
- **Then**: 正常单按滑点报价全成并产生费用精确的单条 done 累计回报；开盘涨停买单、开盘跌停卖单、报价越 [low,high]、报价突破限价护栏分别产生零量 done 回报；同日不成交 T 日信号（poll/撮合只作用于此前已接管订单）
- **Pass Condition**: 撮合分支单测全部通过；每单恰好一条终态回报，try_submit 首次即 Submitted
- **Evidence**: backtest_test 中 broker 用例

### AC-6: 端到端日循环与 fixture 结果

- **Type**: `rule`
- **Given**: hand_synthetic.csv + hand_rules.json + MA(2,3)
- **When**: 运行 cpp_backtest
- **Then**: 输出 2 笔 fills（order-1 2024-01-05 buy 400@10.80、order-2 2024-01-08 sell 400@9.80）、order-3 expired、6 条 daily、metrics 字段齐全；具体金额/费用/逐日 equity/收益/回撤与 Python 实跑结果逐项一致
- **Pass Condition**: C++ 进程退出码 0；端到端单测对 Python 实测固化后的数值断言全部通过
- **Evidence**: JSON 产物 + backtest_test 端到端用例 + Python 实测输出存档说明

### AC-7: C++/Python 自动化对账

- **Type**: `rule`
- **Given**: tools/reconcile_backtest.py、两份 CSV（fixture 无涨跌停列；edge 含涨跌停列且覆盖涨停买拒/跌停卖拒/期末 expired）
- **When**: 运行对账脚本
- **Then**: 两份数据上 fills/daily/metrics 经 Decimal 数值比对全等（含字符串类别的日期/side/id 全等），orders 的 id/side/quantity/status/decision_date/execution_date 全等；任何差异以可读 diff 输出并非零退出
- **Pass Condition**: 脚本对两份数据均输出 PASS 并退出 0
- **Evidence**: 脚本输出；注册为 CTest 用例 `backtest_reconcile` 且 ctest 通过

### AC-8: 确定性双跑

- **Type**: `rule`
- **Given**: 同一输入
- **When**: 连续运行 cpp_backtest 两次并 sha256sum 输出文件
- **Then**: 两个 SHA-256 完全相同
- **Pass Condition**: 对账脚本内置的哈希断言通过；手工复跑命令在报告中给出
- **Evidence**: reconcile 输出中的两个 SHA-256

### AC-9: 构建与既有测试不回归

- **Type**: `rule`
- **Given**: 全新构建目录 build/bt-o2（Release）
- **When**: cmake 配置 + 构建 + `ctest --output-on-failure`
- **Then**: 构建零警告（-Wall -Wextra -Wpedantic）失败，全部既有测试与新增测试通过
- **Pass Condition**: ctest 100% 通过
- **Evidence**: 完整 ctest 输出归档（报告中给摘要与命令）

### AC-10: 工程报告可核验

- **Type**: `rule`
- **Given**: docs/engineering/backtest-p0-macos-20261031.md
- **When**: 独立审查者按报告命令重跑
- **Then**: 报告中的数字、SHA-256、fills/daily/metrics 表均可由给定命令复现；包含口径、边界、未做事项（P1 清单）和关键设计取舍
- **Pass Condition**: 报告引用的每条数字都能在报告内找到来源命令/产物；无预编未测数字
- **Evidence**: 报告本身 + Review 阶段按命令复验

### AC-11: 代码风格与工程质量

- **Type**: `rubric`
- **Dimension**: 新代码与仓库既有工程风格的一致性、接口设计的克制程度、错误处理的防御性
- **Scale**: 1-5
- **Anchors**: 1 = 另起炉灶复制记账逻辑、大量堆分配、异常跨 noexcept、风格突兀；3 = 接口复用合理但存在风格不一致或松散抽象；5 = 完全贴合 Engine/ScriptedBroker 的既有范式（固定容量、noexcept、中文注释、错误默认失败、窄接口），读者以为是同一作者所写
- **Pass Threshold**: >= 4
- **Evidence**: 独立审查阅读 backtest/ 全部头文件与关键 cpp，对照 scripted_broker/engine 风格评分

### AC-12: 设计取舍可核验性

- **Type**: `rubric`
- **Dimension**: 报告是否说明共用的交易逻辑、对账方法和已知边界
- **Scale**: 1-5
- **Anchors**: 1 = 只有代码，没有设计说明；3 = 有流水账但关键决策（日切结算、即时 ACK、定点、对账）讲不清；5 = 含架构图式说明、关键取舍、可复现命令、设计取舍及验证依据（含"为什么不用 float"、"为什么每天重建 Engine"、"和 Python 结果不一致怎么查"、"P1 怎么做多标的/tick"）
- **Pass Threshold**: >= 4
- **Evidence**: 审查时核对报告引用的代码和测试

## Open Questions

无（P0 范围、数据集、reserve_band 默认 0.10 已确定；实现中分阶段停下验收）。
