# 首分钟执行：实盘与回测怎么配合

本文保存旧模型 `opening_book_v3` 的复算和接线说明。当前默认模型已改为 [opening_window_v4半小时固定限价](opening_window.md)。策略仍是每天收盘做一次决定。变化在执行层，不需要把策略改成每秒做决定。

## 实盘：先买，没买完再按规则处理

假设昨晚决定买300股。今天09:30后的第一笔有效盘口，卖一价20元。执行服务记下首次参考价20元，检查可用现金、费用预留、整手数量，然后提交限价20元的订单。这里不会自动加价若干档。

5秒后如果已经买完，就结束。如果没买完，而卖一价仍是20元或更低，保留原单；如果卖一涨到20.03元，才请求撤单。**撤单请求返回成功只表示接管了请求，不能据此重报。** 假设撤单过程中又成交100股，必须等券商确认旧单终态、C++存好订单和账户后，才按最新盘口重报剩下的200股。现金不足则按整手缩量；每笔子订单都重新预留费用。

上限始终按最初20元计算，为20.10元，不能用20.03元重新计算0.5%。超过上限就撤剩余单并停止。无论第一笔有效行情几点到，截止都固定为09:31；不会从第一次收到行情再向后延一分钟。到时未成交部分撤掉，已成交部分保留。卖出对称使用买一价和向下0.5%的边界。

5秒、0.5%、1分钟是这次明确采用的初始参数，不是经过实测得到的最优值。5秒是检查间隔；券商撤单、成交明细和费用确认慢时，宁可少一次重报，也不并行发两笔。实盘的真实费用按每笔子订单记账。

程序分工是：

1. `quant_bridge.prepare` 调用 quant_lab 冻结策略，盘前生成“买/卖多少”的意图，不编造尚未出现的价格。
2. `quant_bridge.opening_service` 持续订阅富途盘口，用 `opening_execution.py` 推进上述过程，通过 Unix 域套接字把每一笔普通子订单或撤单请求交给 C++。
3. C++ 仍是唯一管理资金和订单状态的进程，先存准备状态，再交给券商辅助进程；收到真实终态，更新资金和持仓并存库。
4. 执行服务只读C++的订单表，并核对交易线程的存储确认序号。它自己的SQLite日志只保存首次参考价、目标数量、子订单编号和撤单进度。

失去下单回执不能换编号重发：重连后先查询原编号。执行服务退出也不会放宽时间窗口：券商辅助进程另有09:31撤单检查。整个交易服务或券商连接异常则沿用原有停机核对流程，不能声称断网时也能保证按秒撤单。

## 回测：用首分钟估计实际成交

日线策略不变，Python和C++采用同一规则。例如日线开盘价20元，但09:30—09:31首分钟第一笔成交价20.02元，回测从20.02元开始加不利滑点。滑点设0.1%、报价单位0.01元时，买入估价为20.05元；不会仍按集合竞价20元成交。

只有这个价格没有超过固定0.5%边界、处于首分钟成交范围内，也没有碰到保守拒绝成交的涨跌停条件，才估算成交。默认成交量最多占该分钟总量的1%，买单再向下取到整手。比如希望买300股，但首分钟总量只有20,000股，则容量为200股：记200股成交，其余100股到09:31过期。完全买不到则不扣钱、不增加持仓。该1%是新增的可调容量假设，不是“实际一定能买到1%”。

一根分钟线不能还原五秒盘口、排队、撤单过程。因此回测把一分钟的结果估算为一次成交，按一次订单算费用；实盘多次重报可能产生更多最低佣金。这是当前数据精度的限制。可分别提高 `--slippage`、降低 `--minute-participation` 做保守情景，不把估算结果称为逐笔复现。

部分成交记为 `partially_filled_expired`；成交文件只写实际股数，订单文件同时写目标股数和 `filled_quantity`。`submitted_limit` 在V3中表示整段执行的价格边界，并非实盘第一张子订单的委托价。资金、持仓、分红、送转仍使用原来的账户逻辑；原始价格负责成交和记账，复权价格负责策略指标。

## 数据准备和回测命令

必须取得**未复权、明确排除集合竞价的连续竞价首分钟**。Tushare `stk_mins`提供分钟价格与成交量，`vol`单位为股。必须核对所用数据的时间标签：如果标的是区间结束时间，则09:31对应[09:30,09:31)，不能误把09:30那一根当成它。Tushare字段说明本身不足以证明首根已经排除集合竞价，导入时要求提供方明确确认。

```bash
# CSV来自已取得的stk_mins数据；该工具不读取密钥、不联网。
python3 backtest/tools/attach_first_minute.py \
  --bundle /path/daily_bundle.json --csv /path/minutes.csv \
  --timestamp-label end --auction-excluded \
  --source '供应方及已核对的连续竞价区间说明' --output /path/new_bundle.json

python3 backtest/tools/prepare_data.py --bundle /path/new_bundle.json --output /path/new_data
./build/backtest/cpp_backtest --data /path/new_data --output /path/new_result \
  --execution-model opening_book_v3 --slippage 0.001 \
  --max-chase 0.005 --minute-participation 0.01
```

缺分钟数据直接报错，不退回日线开盘价，不把缺数据解释成没成交。数据版本新增 `execution_minutes` 段，导出后是 `first_minute.csv`，输入指纹包含它。原有冻结数据/研究结果不改写；需要用带分钟的新数据版本重新研究。`examples/two_stocks`中的分钟数据是明确标注的手工测试数据。

quant_lab对应配置：`model="opening_book_v3"`、`max_chase="0.005"`、`minute_participation="0.01"`、`retry_seconds=5`、`execution_seconds=60`，保留原有佣金、滑点、交易单位等配置。当前示例配置已指向V4；复算本页规则时须显式选择V3。2024年建设银行原策略的新旧规则复测和逐笔结果位于quant_lab的`evidence/opening-execution-2026-11-07/`。旧日线版本保留供旧模型复算。

## 实盘接线和启动

准备输入保留原来的 `execution_id`、`symbol`、`account`、`history`、`limits`、`order_id`，新增 `trading_day`，不再必填 `quote`。`buy_quantity=0`表示首次有效盘口到来时按可用现金计算；正数表示目标股数上限。`limits.fee_reserve`必须覆盖每笔子订单可能产生的费用，金额仍以1/10000元计。

旧规则用 `prepare --execution-model opening_book_v3` 输出 `opening_intent`，放进本执行单元独占的spool目录。新服务替代同一执行单元的 `decision_service`，不能两者同时运行。

```bash
export PYTHONPATH="$PWD/adapters/python"
python3 -m quant_bridge.prepare \
  --lab-repo /path/quant_lab --workspace /path/research_workspace \
  --task TASK --release RELEASE --input /path/request.json \
  --output /path/spool/today.json

# C++沿用原启动参数。先确认服务已正常启动，再运行执行服务：
python3 -m quant_bridge.opening_service \
  --socket /path/private/trade.sock --database /path/trade.db \
  --broker-config /path/broker.json --spool /path/spool \
  --journal /path/opening_execution.db
```

富途配置默认仍为 `environment="SIMULATE"`；真实A股通须显式指定 `environment="REAL"`，以及原有C++ `--account-id`。适配器会核对市场权限和账户，真实模式走HKCC，并以人民币实际现金核算，不把港币折算金额当人民币。代码不会自动解锁交易。CN模拟盘不提供成交明细/费用查询，沿用已确认的receipts凭据；缺凭据就不能自动认定原单结清。REAL模式读取逐笔成交与费用；若明细或费用尚未齐全，保留原单等待，不把费用猜成0。

盘口使用 `get_order_book`，要求有9:30以后的有效服务端盘口时间，默认最多旧2秒。订阅失败、空卖盘、过时盘口均不会以缓存价格下单。终态金额按真实逐笔成交去重累加，不用显示均价倒算。

官方接口依据：[富途盘口](https://openapi.futunn.com/futu-api-doc/quote/get-order-book.html)、[撤单与修改](https://openapi.futunn.com/futu-api-doc/trade/modify-order.html)、[成交明细](https://openapi.futunn.com/futu-api-doc/trade/get-order-fill-list.html)、[订单费用](https://openapi.futunn.com/futu-api-doc/trade/order-fee-query.html)、[交易市场定义](https://openapi.futunn.com/futu-api-doc/trade/trade.html)、[Tushare分钟行情](https://tushare.pro/document/2?doc_id=370)。

## 用同一条交易链路回放开盘事件

使用 `replay_opening.py`，让现有的 `OpeningExecutor.step` 读取指定时间的盘口，然后把下单和撤单发给现有的 `cpp_trader`。券商辅助进程使用本地回放适配器。它把实际收到的委托和撤单反馈给回放器，并把场景指定的累计回报交给 C++。交易主循环、下单检查、现金预留、成交记账和 SQLite 落库均走交易服务原有路径。回放使用独立的临时账本和 Unix 域套接字。

从仓库根目录运行：

```bash
cmake -S . -B build/debug
cmake --build build/debug --target cpp_trader
python3 -B backtest/tools/replay_opening.py \
  --binary build/debug/cpp_trader \
  --scenario backtest/examples/opening_replay/cancel_partial.json > /tmp/opening-result.json
```

再跑一次时，去掉末尾的输出重定向，增加 `--expect /tmp/opening-result.json`，即可与基线逐步对照。回放结果包括每个时间步实际发出的下撤单、账户快照和最终订单。如果时间步对不上，程序会报第一个差异。

场景文件包括空闲账户、开盘意图和有序时间步。开盘意图沿用 `quant_bridge.prepare` 产生的格式。`at_ms` 是从当天 09:30 起算的毫秒数，驱动开盘执行的报价有效期、5 秒检查和截止时间。每一步可以更新盘口和送入回报。盘口的 `observed_ms` 保留盘口本身的时间，省略 `book` 沿用上次盘口，`null` 表示行情不可用。回报是 `[订单编号, 累计成交股数, 累计成交金额, 累计费用, 是否终态]`。价格、金额、费用均以万分之一元为单位，输入账户依次填总现金、冻结现金、总持仓、可卖持仓、冻结持仓。输出账户按字段名列出。

同一步先送回报，等 C++ 订单落库且交易线程确认，再调用开盘执行器。因此样例的第一笔买单在 5 秒发撤单后还能从累计 600 股变成 700 股。等旧单终态确认后，下一步只会重报 300 股。撤单请求本身不会释放旧单占用的资金。回放走到文件末尾时，执行意图和子订单必须已结束。

此入口重放给定的盘口、时间和成交回报，用于验证开盘执行与账务。日线和分钟线回测仍用前述成交估算。场景从已有意图开始，逐笔回报需要从外部提供。
