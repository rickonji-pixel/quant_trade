# 这套交易框架怎么压测、怎么讲

本页保留组件基准与单笔串行测量方法。完整服务已经补上固定到达率压力测试，当前方法与复跑命令请看 [完整服务压测](11-service-load.md)。

这次采用分层、闭环压测：先测内存中的订单处理，再加入真实落盘，最后测本地跨进程服务。工具是仓库自己的 C++ 基准程序、负责多轮运行与核账的 Python 脚本，以及 macOS 自带的 sample 调用栈采样工具。

## 先说清一笔订单什么时候算完成

```text
开始计时
  → Engine::place：检查订单，预留资金，申请保存
  → 存储确认：允许向券商提交
  → 模拟券商返回全部成交
  → Engine::on_order_report：按成交差额记账，申请保存终态
  → 存储确认：释放订单槽位
  → 测试程序观察到终态确认，结束计时
```

“接单成功”只表示准备记录已经保存，不表示成交。测完整处理延迟必须走到终态保存确认。这里使用固定合成订单：买入1股、整数价格100、费用0。它用来比较程序开销，不模拟真实市场价格、撮合、滑点或各种成交形态。

## 三层分别测什么

| 测试 | 包含的工作 | 没有包含的工作 |
|---|---|---|
| `core` | 实际Engine、订单池、队列、预留、成交记账；同线程即时模拟存储确认和券商回报 | 磁盘、存储线程、正式服务主循环、跨进程通信、真实券商 |
| `sqlite` | 同一订单流程，加真实存储线程和SQLite；每单准备和终态各提交一次事务 | Python、Unix服务入口、正式服务主循环、真实券商 |
| `benchmark_service.py` | Python测试客户端→Unix socket→正式C++主循环→Python模拟券商→C++记账落盘 | quant_lab策略计算和发送端Outbox、富途接口、网络与交易所 |

Unix socket是同一台机器上进程之间的通信通道。跨进程测试运行正式的 `cpp_trader --mode demo`，没有连富途。

前两层由独立的测试循环驱动Engine，并没有调用你手写的 `run_trading_loop`。第三层才实际经过它。

## 怎样产生压力

前两层不断补单，每轮最多尝试16笔，最多允许64笔活动订单。存储队列满或订单槽位不足时，先处理已有订单，随后再尝试。完成一部分，就能继续补入新订单。这叫闭环负载，发送速度会随处理能力下降而下降。

64是配置上限。本次正式多轮测量中，内存路径实际峰值32笔，SQLite路径实际峰值18～23笔；存储请求队列本身只有16个位置。不能把结果称为“稳定64笔并发”。

跨进程测试则一次只处理一笔：等上一笔终态保存确认，再发送下一笔。因此测到的每秒完成数是这种串行往返方式下的吞吐，不能当成整个服务的容量上限。

上述组件与单笔串行实验不能替代固定到达率过载测试。该测试现已在 [完整服务压测](11-service-load.md) 中实现：外部按预定速率持续发送，同时记录积压、丢弃、超预算和尾延迟。

## 怎样计时与校验

- Release优化构建，`-O3 -DNDEBUG -g`；`-g`保留采样所需的调试信息，不关闭优化。性能测试不放在调试器中运行。
- 前两层先完整处理128笔预热订单，再正式计时。内存每轮100万笔，SQLite每轮1万笔，各测五轮。
- 所有负载串行运行，轮换对照方案的先后次序；每次新建临时数据库。预热数据仍在该库内，避免把建表成本混入逐单处理。
- 单笔延迟从成功的 `place()` 调用前开始，到观察到终态保存确认为止。此前失败重试的等待不进入该单延迟，但仍影响整轮吞吐。这是当前延迟口径的一个限制。
- 吞吐＝正式测量完成数÷正式测量时长；P50是中位延迟，P99表示99%的样本不超过这个时间；另保留最慢一笔。
- CPU按测量期进程的用户态和内核态用时之和计算，100%相当于一个核。SQLite模式把C++主线程和存储线程都算在内。
- 结束后核对资金、持仓、预留归零、无活动订单；再检查数据库中每单两条操作流水、最终订单字段、序号连续和数据库完整性。核账和排序不进入计时。

跨进程测试每轮32笔预热、200笔正式测量，共五轮。分别记录接单回执耗时和终态确认耗时。终态观察采用账户查询：保存序号达到本单终态且活动订单数归零；不能只看工作账户余额。查询间隔含500微秒的主动等待，加上通信和调度耗时，所以记录的是客户端观察到完成的时间，包含观察延迟。

## 怎样定位与优化

sample每1毫秒观察一次线程调用栈，连续采样3秒。结果显示：存储线程约98%的采样点在事务提交内，约87%在磁盘同步相关调用；基准主线程却花了约27%的采样点反复查询完成缓存。这些比例包含线程等待，不是CPU使用率。

据此先修测试器：保存确认序号不变时，不重复扫描完成缓存；再对照忙轮询与空闲时睡眠50微秒。睡眠方案明显减少CPU空转，吞吐和尾延迟仍有波动，不能承诺无代价提速。

实际落地的配套代码优化在Python券商日志中：同一条终态回报的原始记录和终态标记，放进同一事务提交。没有等待其他订单凑批，没有修改SQLite同步等级，也没有提前向C++发送回报。部分成交、未知订单原始回报的留存行为都保留。

这与“攒十笔再一起提交”不同。后者会引入凑批等待，还要处理整批提交结果、确认顺序和失败恢复；不能只为了吞吐数字直接修改交易语义。忙轮询同样有代价：持续耗CPU，在本机其他进程也运行时可能相互争用。

## 自己复跑

所有路径都指向 `quant_trade` 原仓库，无需复制项目或替换参考核心。

```sh
cmake -S /Users/rickon/src/learn/quant_trade \
  -B /Users/rickon/src/learn/quant_trade/build/perf-release -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DCMAKE_CXX_FLAGS_RELEASE='-O3 -DNDEBUG -g'
cmake --build /Users/rickon/src/learn/quant_trade/build/perf-release -j 4

# 快速观察一次内存路径
/Users/rickon/src/learn/quant_trade/build/perf-release/engine_benchmark core 100000

# 新建本次输出目录，任何现有交易数据库都不参与测试
PERF_RUN=$(mktemp -d /tmp/qt-perf.XXXXXX)
/Users/rickon/src/learn/quant_trade/build/perf-release/engine_benchmark \
  sqlite 2000 "$PERF_RUN/quick.db" --wait=sleep

# 正式五轮对照；每轮自动创建新库，结果和核账记录写到输出目录
python3 -B /Users/rickon/src/learn/quant_trade/tools/run_engine_benchmarks.py \
  --binary /Users/rickon/src/learn/quant_trade/build/perf-release/engine_benchmark \
  --output "$PERF_RUN/engine" --rounds 5 --core-count 1000000 --sqlite-count 10000

# 同一终态回报：两次提交与一次原子提交的局部对照
python3 -B /Users/rickon/src/learn/quant_trade/tools/benchmark_broker_journal.py \
  --output "$PERF_RUN/journal" --rounds 5 --count 10000

# 正式服务的离线跨进程路径；脚本只管理自己启动的临时进程
python3 -B /Users/rickon/src/learn/quant_trade/tools/benchmark_service.py \
  --binary /Users/rickon/src/learn/quant_trade/build/perf-release/cpp_trader \
  --output "$PERF_RUN/service" --rounds 5 --count 200
```

`engine_benchmark`默认忙轮询，便于延续原基准；`--wait=sleep`只修改测试器的空闲等待。正式服务本来就配置了空闲睡眠，没有被这次基准参数修改。`--completion-scan=always`保留原扫描方式，用于同一二进制下对照。

## 可以这样讲

> 我按内存核心、真实持久化、本地跨进程服务三层做闭环压测。先定义完成必须包含终态落盘，再测吞吐、P50、P99和CPU，并对最终账户和订单核账。通过线程采样发现，落盘路径主要在等磁盘同步，测试器自身还有无效轮询。我保留交易确认顺序，减少无效观察，并把Python端同一条终态回报的两次日志提交合为一次事务。局部保存耗时有明显下降，但本地服务整体延迟改善有限，不能把局部收益当成整个交易链路的收益。这段讲法只对应前面的组件与串行实验。新增固定到达率服务压测及其结果见下一篇；真实富途和交易所仍未实测。

精确数字、每轮原始记录和验证范围见 [工程测量记录](engineering/benchmark-macos-20261026.md)。
