# 半小时固定限价：从信号到成交

当前默认模型是 `opening_window_v4`。旧的 `opening_book_v3` 保留给旧结果复算；已冻结策略、旧订单和旧结果不自动迁移。

## 实盘到底怎么下单

昨晚 Python 策略发出买入意图。今天正式开盘价是20元，执行服务把买入最高价锁定为20.10元，股数按20.10元和费用预留计算。09:30以后，取得当天有效盘口及正式开盘价后，提交这张限价单。即使当时卖一只有20.03元，委托上限仍是20.10元；实际成交按交易所撮合结果记账，不是强制按20.10元买入。

这半小时内不根据盘口涨跌撤改价格。卖一涨到20.20元时原单继续挂着；回到20.10元以内时仍有机会成交。10:00撤剩余数量。撤单途中可能继续成交，必须等券商终态、最终费用和C++存储确认后结束，不能把“撤单请求成功”当作已经撤完。剩余意图当天结束，次日是否再买由策略结合实际余额重新决定。

正式开盘价来自富途 `get_stock_quote` 的 `open_price`；卖一/买一来自 `get_order_book`。两者用途不同。缺少当天开盘价、有效盘口或当天价格边界时不编造价格下单。服务晚启动也不会把截止时间推迟到10:00以后。

买入限价：正式开盘价乘1.005，向下取到最小价位，再取当天涨停价与它的较小值。普通卖出对称使用开盘价乘0.995，向上取到最小价位，再受跌停价约束。0.5%是初始执行参数，不代表已经验证最优；不是所有策略的止损规则。

## 各段代码干什么

1. quant_lab 的 `paper-plan` 读取已核验的冻结策略、截至决策日收盘的行情，以及常驻 `cpp_trader` 的实际账户。策略决定买卖时，平台将次日意图写入开盘服务监听的目录。
2. `FutuBook.get_book` 读取盘口和当天正式开盘价。对于从 `paper-plan` 发布的意图，开盘执行器调用冻结时的 `cpp_backtest --window-plan 1` 计算限价、数量和预估费用，然后提交委托，到期撤余单。这里运行的是一次开盘计算，历史回测进程只在研究时启动。
3. 执行服务通过本机 Unix 套接字把普通订单交给 `cpp_trader`。C++负责风控、现金/股份预留、存库、发送券商、处理累计成交、更新账户。Python不自行扣钱。
4. 券商辅助进程也检查该订单10:00截止时间。执行服务重启后读执行日志，先核对原订单号，避免重复下单。网络中断时，撤单仍需等连接恢复和券商确认。

半小时回测先看 `backtest/src/historical_order.cpp` 的 `Portfolio::execute_window_order`。它调用与模拟盘共用的 `Engine::place` 预留资金或股份，按分钟估算成交，再通过 `Engine::on_order_report` 处理累计回报和终态。模拟盘的回报由富途适配器提供。

## 回测逐分钟怎么估算

策略只看截至昨日收盘的历史。执行层读今天09:30—10:00的30根未复权分钟线，按时间顺序处理；这些分钟数据不会提前交给昨晚的策略。

默认先跳过09:30—09:31这根，避免把委托到达前的成交量分给自己。对于之后每根分钟线：

- 全部价格高于买入上限：不成交。
- 最高价也不超过买入上限：用该分钟开盘价加不利滑点估价；估价须在分钟高低价及委托限价内。数量最多占该分钟总成交量的1%，买单向下取整手。
- 最低价低于上限、最高价高于上限：不知道成交量有多少发生在可买价格内。默认不分配成交量。只有显式设置 `crossing_volume_fraction`，才使用总量乘参与率再乘折扣，并按限价估价。
- 涨停一字价的买单、跌停一字价的卖单不凭分钟成交量假定排队成功。

每分钟扣掉已模拟成交的数量；多订单不能重复占用同一份容量。到10:00剩余部分过期。成交切片的“股数乘价格”逐笔相加得到精确金额，再计算一次委托的费用；展示均价不能反算账户扣款。

例：目标400股，第4分钟容量200股、估价20.02元；第12分钟容量100股、估价20.03元。共买300股，成交金额6007元；佣金5元则现金减少6012元。剩余100股过期。`minute_fills.csv`保留两次切片，`fills.csv`保存累计成交，`orders.csv`保存目标股数、实际股数及结束状态。

分钟线没有买卖方向、盘口队列和自己的到达顺序。这是保守的成交估算，半小时窗口不能据此宣称实盘成交准确率。日线策略仍只每天决策一次。实盘若因单笔数量上限拆成多单，可能多收最低佣金；本回测对每笔策略订单累计收一次费用，评估这种拆单时须另加成本情景。

## 参数和数据

quant_lab新配置用以下字段，保留原有佣金、滑点、资金比例等字段：

```json
{"model":"opening_window_v4","max_chase":"0.005","minute_participation":"0.01","execution_seconds":1800,"crossing_volume_fraction":"0","submission_delay_minutes":1}
```

`max_chase`沿用旧字段名，在V4表示围绕正式开盘价的固定幅度；不会滚动追价。实盘对应整数 `max_chase_rate=500000`，比例单位为亿分之一。实盘每个委托的费用预留必须足够；回测按照配置的佣金规则计算费用预算。

新数据段名为 `execution_window_minutes`，导出为 `execution_window.csv`。必须包含完整30根，零成交明确写零；缺分钟直接报错。逐日记录 `official_open_known_by_0930`；无法确认开盘价及时可得的日子不模拟执行。分钟成交量单位是股；不能把手误当股。

已准备的真实数据版本：`quant_lab/data/01a7d26812ef209838f9a82225f7af366063d4d58bc312164b020b023dd9eb1f.json`，建设银行263个交易日、7890根分钟线。供应商结束时间标签09:31映射[09:30,09:31)。09:30标签含竞价及开盘边界成交，不能称为纯9:25竞价快照；已检查其首笔价与原始日线开盘价一致。原始文件摘要随数据版本保存。

以下命令在 quant_trade 根目录运行，用于单独核对引擎和数据转换。

```bash
cmake -S backtest -B build/backtest -G Ninja -DCMAKE_BUILD_TYPE=Release -DQUANT_LAB_ROOT=/Users/rickon/src/learn/quant_lab
cmake --build build/backtest
ctest --test-dir build/backtest --output-on-failure
python3 backtest/tools/prepare_data.py --bundle /Users/rickon/src/learn/quant_lab/data/01a7d26812ef209838f9a82225f7af366063d4d58bc312164b020b023dd9eb1f.json --output /tmp/window-data
build/backtest/cpp_backtest --data /tmp/window-data --output /tmp/window-result --execution-model opening_window_v4 --slippage 0.001 --max-chase 0.005 --minute-participation 0.01 --crossing-volume-fraction 0 --submission-delay-minutes 1
```

选择新的输出目录。正式策略实验从 quant_lab 执行 `run_backtest`，独立复算和留出测验也由平台发起，并记录 C++ 程序指纹。

## 模拟盘输入与启动

先在 quant_trade 根目录构建 `cpp_trader`。按已配置的模拟账户准备 `trading.json` 和费用凭据，使用同一运行目录启动交易服务与开盘执行服务。两个终端都要设置 `PYTHONPATH="$PWD/adapters/python"`，并使用装有富途 Python SDK（开发包）的 Python 环境。[模拟账户配置及费用凭据](../../adapters/python/README.md#富途模拟盘)

**交易服务终端**（`FUTU_SIM_ACCOUNT_ID` 填模拟账户编号）

```sh
cmake -S . -B build/debug -DCMAKE_BUILD_TYPE=Debug
cmake --build build/debug --target cpp_trader
export PYTHONPATH="$PWD/adapters/python"
mkdir -p -m 700 /tmp/quant-live/intents
build/debug/cpp_trader --mode futu --python "$(command -v python3)" --account-id "$FUTU_SIM_ACCOUNT_ID" \
  --socket /tmp/quant-live/trade.sock --database /tmp/quant-live/core.db \
  --journal /tmp/quant-live/broker.db --config /tmp/quant-live/trading.json --receipts /tmp/quant-live/receipts.json
```

**开盘执行服务终端**

```sh
export PYTHONPATH="$PWD/adapters/python"
python3 -B -m quant_bridge.opening_service --socket /tmp/quant-live/trade.sock \
  --database /tmp/quant-live/core.db --broker-config /tmp/quant-live/trading.json \
  --spool /tmp/quant-live/intents --journal /tmp/quant-live/opening.db \
  --engine-directory ../quant_lab/artifacts/engines
```

在交易配置中显式设置 `"environment": "SIMULATE"`，另设整数 `broker_account_id`，与 `--account-id` 一致。交易服务会核对券商返回的账户。常驻执行器占用报单连接时，计划工具通过同目录的 `trade.sock.account` 查询已入账的账户。每天上海时间 09:30，交易服务排空旧会话并向券商重新查询资金和可卖持仓；查询失败会停止接单。

**每天生成意图。** 在 quant_lab 根目录运行下面的命令，把任务、冻结编号、行情版本和执行日期换成当天的值。`--output` 指向上面 `--spool` 监听的目录，每次使用新的文件名。

```sh
python3 -B main.py paper-plan A-0001 --release 冻结编号 --data-version 行情版本 \
  --input 次日执行配置.json --socket /tmp/quant-live/trade.sock \
  --broker-config /tmp/quant-live/trading.json --output /tmp/quant-live/intents/交易日.json
```

默认联网核对沪深交易日历。离线时可加 `--calendar-receipt trade_cal.json`，使用平台保存的原始日历回执，须覆盖从决策日到执行日的每个自然日。策略按决策日使用与回测相同的独立进程和种子。收盘生成次日卖出意图时计入今日新买的股票，真正报单时再取券商确认的可卖数量。

下面是次日执行配置的字段示例。金额和价格的整数单位均为万分之一元。示例中的 220000 表示 22 元。使用执行日的正式涨跌停价，开盘价由执行服务当天读取。账户、行情历史和买卖方向由 `paper-plan` 取得。

```json
{
  "decision_date": "2026-11-10",
  "trading_day": "2026-11-11",
  "symbol": "601939.SH",
  "execution_id": 42,
  "order_id": 1,
  "daily_limits": {"trading_day": "2026-11-11", "upper": 220000, "lower": 180000},
  "limits": {"max_order_quantity": 1000, "max_position": 2000, "buy_quantity_step": 100, "price_tick": 100, "fee_reserve": 100000}
}
```

## 跑一次完整交易链路

```bash
python3 -B backtest/tools/replay_opening.py --binary build/debug/cpp_trader --scenario backtest/examples/opening_replay/window_partial.json
```

这个场景经过真实C++主循环和SQLite：只发一张20.10元限价单；5秒和1分钟后不追价撤单；先成交600股，到10:00撤余单，撤单期间多成交100股，最后持仓700股，预留资金清零。盘口和券商回报由场景提供，用于核对执行与账务；历史分钟回测的成交仍由上面的估算模型产生。
