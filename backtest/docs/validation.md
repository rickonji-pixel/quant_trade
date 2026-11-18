本次核对的是 `quant_lab` 现有日线回测计算口径。对照直接导入其 `core.backtest` 执行，没有另外写一份“看起来相似”的 Python 参考答案。

**正确性验证**

```sh
cmake -S backtest -B build/backtest-check -G Ninja -DCMAKE_BUILD_TYPE=Debug -DBACKTEST_SANITIZERS=ON -DQUANT_LAB_ROOT=/Users/rickon/src/learn/quant_lab
cmake --build build/backtest-check
ctest --test-dir build/backtest-check --output-on-failure
```

`BACKTEST_SANITIZERS` 打开 AddressSanitizer（内存越界等错误检测）和 UndefinedBehaviorSanitizer（未定义行为检测）。本机五组测试通过，覆盖账户记账、主循环、输入/输出，以及 Python/C++ 差分对照。没有 Python 平台目录时，会跳过跨项目对照；其余测试可独立运行。

对照包括 24 组固定随机种子的目标仓位、跳空、费用与预算场景，另有现金分红和拆股两组。若本机存在已记录的建设银行数据版本，还会对照双均线与买入持有两次完整回测，总计 28 组。

逐日比较现金、应收、持仓和总资产；逐笔比较订单状态、数量、决策日期、成交价格和费用；收益率、最大日终回撤允许 Python 报告保留八位小数造成的舍入差。另有不依赖 Python 的 A/B 手算账本、未来数据扰动、多标的共享资金、送股上市前不可卖、派息日现金不可提前使用、金额溢出和篡改流水检查。数据测试检查错误表头/列数、非法日期、缺失股票、非有限数值、未来可用日期、未知事件、金额单位，以及旧输入和旧结果不被覆盖。

真实数据样本为 601939.SH，2023-12-01 到 2024-12-31，共 263 个交易日。数据版本：

```text
f8e6e366513ff8463285489a87f46b7f5270403d3f1a0e0798622f3df1725b70
```

双均线 5/20、初始资金 10000、资金比例 0.51、佣金 0.001、最低佣金 0、模型分红税率 0.2，其余费用和滑点为 0：成交 15 笔，期末现金 5314.01 元，持仓 600 股，期末资产 10588.01 元，费用 71.99 元。这是固定样本的对账结果。

**性能复现**

```sh
cmake -S backtest -B build/backtest-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/backtest-release
build/backtest-release/backtest_benchmark 500 2500 5
```

三个数字依次是股票数、天数、连续运行次数。程序先生成固定的合成行情，再开始计时；每次使用独立账户和策略，共享只读行情。日期是连续合成日期，并不是交易所日历。

2026-11-05，本机 macOS 27.2、arm64、AppleClang 21.0.0.21000327，Release 的 `-O3 -DNDEBUG` 构建，两次观测：6,250,000 个“股票×天”共耗时 0.209401 秒、0.199725 秒，约每秒 2985 万至 3129 万个“股票×天”。五次运行累计产生 311600 笔订单，校验值为 994728640000。

计时包含输入校验、日期和事件索引构建、增量均线、撮合、账户更新、结果留存、流水核对及每轮结果释放；不含生成合成行情、CSV读取和报告写盘。它是本机内存中完整计算路径的吞吐，不是网络下单延迟，也不是 Linux 测量结果。主程序的 `run.txt` 另外记录文件读取和校验/计算耗时。

主要复杂度随股票数乘交易日数增长。每日指标不再反复扫描完整窗口；账本不再每笔成交重扫所有既往流水。`DailyBar` 和持仓用连续数组，股票编号是整数，数据读取时 CSV 字段使用借用字符串切片，避免每个字段再分配字符串。单次计算保持顺序，不为日线记账增加线程切换。
