这里是 C++ 回测程序 `cpp_backtest`。正式研究从 quant_lab 的 `run_backtest` 发起，每场回测启动一个进程，整段历史共用一条本机连接。C++ 推进交易日，Python 策略回复买、卖或持有，C++ 模拟成交并记录账户。独立复算、基准、滚动和留出检验都从研究平台调用同一版程序。

**当前默认执行规则**：`opening_window_v4`，以当天正式开盘价确定买入上浮0.5%的固定限价，09:30—10:00保持挂单，到期撤余单。回测逐分钟估算成交，默认跳过首分钟、跨限价分钟不分配成交量。完整流程见 [半小时执行说明](docs/opening_window.md)。

半小时模型的代码从 `BacktestEngine::run` 读起。`Portfolio::execute_window_order` 先让交易服务共用的 `Engine::place` 检查并预留，再调用 `match_window` 估算逐分钟成交，最后把累计回报交给 `Engine::on_order_report` 记账。[逐分钟执行说明](docs/opening_window.md)

**单独运行引擎的工程示例**

以下命令从 `quant_trade` 根目录执行，需要 C++20 编译器（GCC/Clang）、CMake 3.20 以上和 Ninja：

```sh
cmake -S backtest -B build/backtest -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/backtest
ctest --test-dir build/backtest --output-on-failure
build/backtest/cpp_backtest --data backtest/examples/two_stocks --output build/backtest/result-example --short 1 --long 2 --quantity 100 --execution-model opening_book_v3
```

附带数据是手工构造的两只股票、六天行情。该命令成交三笔，现金 7596 元、B 持仓 100 股、期末资产 9596 元、费用 3 元。每次运行要用新的输出目录，程序不会覆盖已有结果。

**接入 quant_lab 的真实数据**

在 Python 平台中选择包含 `execution_window_minutes` 的新数据版本 JSON 文件，转换后运行；只有日线的旧版本须先按[说明](docs/opening_window.md)补充半小时数据：

```sh
python3 -B backtest/tools/prepare_data.py --bundle /绝对路径/数据版本.json --output build/backtest/data-real
build/backtest/cpp_backtest --data build/backtest/data-real --output build/backtest/result-real --cash 10000 --short 5 --long 20 --commission 0.001 --minimum-fee 0 --invest-fraction 0.51
```

多个 `--bundle` 可以合并多只股票，要求它们完整覆盖同一交易日历。导入器检查来源、原始行情、可用日期、复权因子、公司事件和字段；成交量统一为“股”，成交额统一为“元的万分之一”。转换不联网、不读取密钥。原始文件的 SHA-256（文件内容摘要）、单位和调整口径会写进 `manifest.json`。

C++ 自己再校验日期、价格、事件与因子的一致性。格式是有明确列数和表头的 CSV（逗号分隔文件）；不把不完整的数据补零继续运行。C++ 支持显式 `tradable=0` 的不可交易日，但必须给出有效估值价格；Python 导入器延续现有平台的规则，遇到停牌缺行情会停止，避免凭空补价。

**与 Python 对齐的范围**

对应 `quant_lab/core/backtest.py`、`account.py`、`data.py`、`report.py` 中的回测计算：收盘决策、次日半小时估算成交、部分成交与剩余过期、历史预热、仓位预算、最小交易单位、价格单位、佣金和最低佣金、卖出税、过户费、滑点、分红税假设、涨跌停检查、公司事件、期末持仓估值、流水核对及收益/回撤统计。C++ 还支持多标的共享现金，以及送转股份延迟上市时的可卖数量限制。

复权直接沿用 Python 的 `raw_times_daily_factor_v1`：原始价乘当日因子，不除以样本末日因子。账户永远用原始价格。双均线按增量计算，也可替换 `Strategy::on_close` 为其他 C++ 策略。内置策略用C++运行；通过下文的连接器，也可以直接运行原Python策略。Python负责研究任务、数据获取和评审。

命令行默认 `--quantity 0`：按 `--invest-fraction` 指定的现金比例计算整手数量；正数则固定每笔买入股数。新模型在执行日按固定委托限价与费用确定买入数量；同批买单按顺序分配现金，不提前使用本执行窗口卖单所得。需要等权配置时，应由组合策略分配预算，本例均线策略没有偷偷替你分配。

`--start`、`--end` 指定实际交易范围，`--history-start` 指定指标预热起点，均使用 `YYYYMMDD`，0 表示采用输入边界。预热期间忽略订单，交易起点仍为空仓。

`--daily-range-check` 仅用于旧V1/V2模型；V3检查首分钟，V4逐分钟检查价格及成交量。旧模型设为1时：滑点价超出当天最高/最低价时不成交。这是使用完整日线的事后撮合假设。设为 0 可关闭这项检查，仅用开盘价格、已知价格限制及账户条件判断；两种口径都会记录在运行参数里。

新模型的执行窗口是下一交易日09:30—10:00，按分钟累计估算成交，支持部分成交，剩余过期；样本末日订单过期。当前支持做多，不还原盘口排队、融券和借贷。分红税是配置的固定假设，未实现按持有期限补扣税；送转只支持整数倍，同一股票同日复合事件会明确拒绝。这些范围与现有 Python 基础模型相对应，不会把未支持的事件忽略掉。

**看结果、和基准比较**

`daily.csv` 是每天的现金、应收分红、总资产、费用和各股票股数；`orders.csv` 包括成交、拒绝和过期订单；`fills.csv` 只有已成交订单；V4的`minute_fills.csv`保存逐分钟成交切片；`ledger.csv` 逐笔解释钱和股份为什么变化；`decisions.csv` 记录当天策略看到了多少天历史、提出多少笔订单；`summary.csv` 是汇总。流水里带 `_units` 的金额单位为万分之一元，其余结果金额以元表示。

`run.txt` 留存代码内容摘要、编译器、输入内容标识、全部参数、读取/计算耗时以及完成标记。它的 FNV-1a 内容标识用于复现核对，不是防篡改签名。每日最大回撤按日终总资产计算，不代表盘中最大回撤；成交笔数也不等于完整买卖往返次数。

```sh
build/backtest/cpp_backtest --data build/backtest/data-real --output build/backtest/result-hold --strategy buy_hold --cash 10000 --commission 0.001 --minimum-fee 0 --invest-fraction 0.51
python3 -B backtest/tools/compare_results.py build/backtest/result-hold build/backtest/result-real
```

第一份结果是基准。比较脚本先检查代码版本、输入、范围、资金和费用口径是否相同，再给出收益差；不相同时列出差异，不直接算一个容易误解的比较结论。

验证命令、Python 对照范围和实测性能见 [验证与性能记录](docs/validation.md)。

## 单独复现一份已留档的 Python 策略

日常研究使用 quant_lab 的 `run_backtest`，运行记录可直接送审。调试某次已留档运行时，可以用下面的命令单独复现 C++ 与 Python 的交互。连接器读取同一份数据版本，通过本机套接字传日期和账户，Python 调用 `decide(history, holding, params)` 返回动作。这个命令把结果写入指定目录。

```sh
python3 -B backtest/tools/run_python_strategy.py \
  --lab-repo /path/to/quant_lab \
  --binary build/backtest/cpp_backtest \
  --bundle /path/to/run/data.json \
  --config /path/to/run/input.json \
  --strategy /path/to/run/source.py \
  --output /path/to/new-result
```

也可以给 `--config` 传研究任务配置，以 `--params` 指定参数 JSON。输出目录包含 C++ 订单、成交、账户与流水，以及 `python_decisions.json` 的逐日快照和动作、`python_strategy.py` 的源码副本。Python 进程出错、断线或超时会使本次回测失败。
