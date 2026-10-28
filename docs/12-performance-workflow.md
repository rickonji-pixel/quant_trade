# 从完整链路到局部基准：怎么测、怎么定位、怎么在面试中讲

先约定目标到达率、允许的尾延迟和“成功”的业务含义，再谈性能。本项目的实测对象是本机 C++ 交易服务、真实持久化和 Python 券商辅助进程，末端使用延迟木桩。它能证明做过可复跑的工程实验，不能证明真实券商、交易所或生产机器的性能。

## 1. 完整链路先回答“扛不扛得住”

使用 [整体压测器](../tools/service_load.py)，独立客户端按预定速率持续发请求，不等上笔返回再发。逐档提高到达率，并保留真实过载表现。限流、拒绝、超时、未应答和客户端丢弃都要单独统计，不能只汇总成功请求。

输出包括实际成功吞吐、平均延迟、P50、P99、P99.9（常写 P999）和最大延迟。P99.9 是有观测值的样本中，99.9% 不超过的时间；最大值还很依赖样本数量和测试时长，低负载仅一千个样本时，P99.9 的稳定性不足。

三个终点分开看，不能混成一个“成功”：

| 指标 | 到哪里结束 | 含义和限制 |
|---|---|---|
| `schedule_to_acceptance` | 客户端收到接单成功回执 | 准备记录已经落盘；不代表券商接受或成交 |
| `schedule_to_stub_ok` | 木桩提交接口返回 OK | 客户端与木桩的逐笔时间戳离线关联；不是客户端实际收到了券商 OK |
| `schedule_to_terminal_visible` | 独立观察进程看见终态落盘 | 多了默认 5ms 轮询和调度误差，不能拿来宣称微秒级终态精度 |

主起点是预定到达时间，包含客户端和 socket 排队，避免服务越慢、发单越少反而看不到尾延迟。另有 `send_start_to_acceptance` 等发送起点指标，以及压测器自己的生成延迟和排队延迟。吞吐按正式窗口内实际成功数计算，延迟按该窗口内到达的请求归组，晚返回的请求也留在样本里。

过载时不要只看分位数：始终未返回的请求没有有限延迟样本，不能当零；排空后的成功数也不能除以原窗口长度冒充稳定吞吐。压测端应确认没有自身 CPU、连接数或消息生成能力瓶颈。本次 Python 工具适合毫秒级本地服务验证，不是微秒级网络尾延迟的精密仪器。

## 2. 定位时先分“在计算”还是“在等待”

CPU（中央处理器）用满，才优先分析计算热点、缓存访问、分支和内存分配。CPU 不忙但延迟高，先看排队、磁盘同步、锁等待、线程调度、下游响应和批量等待。这两种情况也可能同时出现。

`perf stat` 读取处理器性能计数器，观察的是事件发生次数，不是往程序里“注入 miss”。常见指标：

| 指标 | 中文含义 | 怎么结合证据读 |
|---|---|---|
| `cycles` / `instructions` | 时钟周期 / 执行指令数 | 同一工作量的每请求周期、每请求指令；不要只比总数 |
| `branch-misses` / `branches` | 分支预测错误 / 分支数 | 错误率和每请求错误数一起看；先找相关代码路径 |
| `cache-misses` / `cache-references` | 缓存未命中 / 访问事件 | 通用事件的层级和定义依处理器而变，不等于某一固定级缓存 |
| `dTLB-load-misses` / `dTLB-loads` | 数据地址转换缓存未命中 / 访问 | TLB 缓存虚拟地址到物理地址的映射；未命中不等于一定访问磁盘 |
| `context-switches` / `cpu-migrations` | 上下文切换 / CPU 核迁移 | 结合线程等待和时延尖峰判断，不能看到多就直接判错 |

先用 `perf list` 确认目标机器支持的事件。事件太多会轮流使用有限的硬件计数器，注意输出中实际运行比例；事件不支持或无权限就保留失败，不能把缺失记成零。建议拆组采集，分母与分子尽量同组，同一负载多轮对照。

`perf record` 采样后生成 CPU 火焰图，宽度反映采到的 CPU 栈占比。父节点包含子节点，横轴不是时间顺序；它不能直接告诉你哪个请求的 P99 最慢，也不会把睡眠等候画成 CPU 热点。等待问题要结合阶段打点和 off-CPU（线程未占用 CPU 时的等待）分析。

本次环境是 ARM Mac，没有 Linux `perf`，也没有可用的完整 Xcode；本次没有生成硬件计数器数据或 CPU 火焰图。这部分是下方准备好的 Linux 复跑步骤，不能说成已做过的测量。额外使用了 Mac 系统 sample 采集自己启动的两个被测进程，作为包含等待的线程栈诊断；结果见工程记录，它不能替代 CPU 火焰图。

## 3. 微基准和业务打点用不同口径

正确性单元测试回答“对不对”；微基准回答“这个局部操作在指定负载下要多少成本”。两者都要保留，不能互相替代。

批量计时的基本写法是：

```cpp
const auto begin = std::chrono::steady_clock::now();
for (std::size_t i = 0; i < count; ++i) {
    // 调用被测操作；保留可验证结果，防止优化器删掉整个循环。
}
const auto elapsed = std::chrono::steady_clock::now() - begin;
// elapsed / count 只表示批次平均成本，不是单次延迟分布。
```

这样只有首尾两次读时钟，读钟成本可以被大量操作摊薄。如果在循环内每次都读两次时钟，操作次数再多也不会降低每次打点的相对开销。循环、结果验证、防优化屏障本身也有成本；本次结果是包含驱动逻辑的完整测试循环，不称为“业务净耗时”。

并发队列的 `elapsed / 消息数` 是吞吐的倒数，不是单条消息在队列里停留了多久。尾延迟需要逐笔或抽样记录起止点。本次队列另开一组每 64 条取一条、块内变化采样位置的测量，从生产者第一次尝试入队开始，到消费者出队后结束，包含队满重试、排队和调度。它是饱和双线程负载，不是固定速率到达的线上分布；样本 max 也不等于全部消息的 max。

### 线上并不必然要改成 RDTSC

`std::chrono::steady_clock` 是单调时钟接口，具体成本依机器、标准库和操作系统而变；“约 20ns”不是语言标准保证。Linux 的时钟实现还可能走 vDSO（内核映射到用户进程的快速调用入口），不是每次都进内核。

先测完整打点成本：读时钟、写时间戳、更新统计、数据导出；再对照关闭打点、抽样打点和全量打点对业务吞吐与尾延迟的影响。两次各 20ns 的读钟，对 10µs 路径约占 0.4%，对 10ns 操作却是数倍。这个计算只是读钟成本估计，没有包含统计开销。

RDTSC 是 x86 的时间戳计数器读取指令，本机 ARM 不能直接用。即使在 x86 上，还要正确处理执行顺序、编译器重排、时间单位换算、跨核和虚拟机条件；所需的序列化和校准也有成本，计数器 tick 不能简单除以“当前 CPU GHz”。需要经过目标处理器验证的实现，不能裸写两条指令就认为既快又准。

只有在目标机器实测证明标准时钟影响了目标，并且采样、批量汇总仍不能解决时，才值得换经过验证的平台计时接口。不要逐条减一个固定 20ns，更不能用 `P99(A+B)-P99(B)` 求业务 P99。

### place 到 submit 应该怎么打点

当前核心仍未加入新的性能时间点。建议的边界是：

```text
T0: Engine::place 入口，重新读取单调时钟
T1: 本单准备记录的保存确认
T2: broker.try_submit 返回 Submitted
T3: IpcBroker::flush_one 完整写出该提交帧
T4: 辅助进程收到提交
T5: 券商接口返回
```

T2 当前仅代表本地发送队列接管；要说“提交帧发出”应明确用 T3，券商确认则要用 T5。跨线程的排队等待属于真实链路延迟。每笔请求按订单编号关联，重试不重置 T0，槽位复用时核对编号和代际；没有走到终点的失败和超时另计。

时间戳在请求上下文或独立诊断数组里保存，线程内累计直方图，经有界通道异步导出；热路径不逐笔格式化日志、不发监控网络请求、不为指标竞争全局锁。跨进程不能随意混用 C++ 和 Python 时钟的起算点；本次客户端和木桩都用同一平台的 Python 单调时钟。

业务原来的 `now` 参数可能在一轮循环内复用，用于超时状态；不要直接拿这个旧时间做精确耗时打点，也不要把诊断计时改进混入业务超时语义。线上短时采样还要保留样本数和采样策略，不能把少量样本的 P99.9 当成稳定保证。

## 4. 已实现的基础结构压测

代码：[C++ 基准](../benchmark/structure_benchmark.cpp)、[独立堆分配函数](../benchmark/structure_heap.cpp)、[多轮运行器](../tools/run_structure_benchmarks.py)。每个场景先预热，再运行 1,000 万次，三轮串行、轮换和反转场景顺序。程序在 Release 下也校验顺序、字段、总量和槽位回收，结果排序在计时结束后完成。

- SPSC（单生产者单消费者）与互斥锁队列：相同 64 字节消息、容量 16/1,024、预分配数组、一写一读、队满/队空都持续重试。mutex 版本每次操作用互斥锁保护，没有条件变量，也没有动态扩容；它不是所有互斥锁队列实现的代表。
- 两轮测量：批次计时不逐条读钟；抽样轮次单独收集排队延迟，保留抽样吞吐和尾部分布，不混合成一个数字。重试次数在线程局部变量累计，结束后再写结果，避免统计计数器本身造成伪共享。
- 对象池与 `new/delete`：同样处理实际的 `OrderEntry`，一次申请最多 64 个对象，写字段、读取验证、乱序释放，再复用。堆分配放在独立编译单元并禁止跨文件优化，确认目标文件仍引用 `operator new/delete`。堆对照不提供对象池的代际句柄保护，只比较该生命周期负载。
- `clock` 和 `empty`：一千万次读钟循环与空驱动循环，报告原始批次均值；不扣减基线，不把均值冒充单次读钟 P99。对象池的少纳秒结果也只表示热缓存场景的摊销成本。

本机没有绑核、锁频或隔离后台活动。Linux 队列测试支持 `--producer-cpu=N --consumer-cpu=M`，指定两条不同且允许使用的逻辑 CPU，并记录其物理核、缓存与 NUMA（非均匀内存访问）拓扑；绑到同一核和跨 NUMA 都是另一种实验，不能混着比较。

### O2 复跑命令

```sh
QUANT_ROOT=/Users/rickon/src/learn/quant_trade
cmake -S "$QUANT_ROOT" -B "$QUANT_ROOT/build/perf-o2" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DCMAKE_CXX_FLAGS_RELEASE='-O2 -DNDEBUG -g -fno-omit-frame-pointer' -DQUANT_SANITIZER=
cmake --build "$QUANT_ROOT/build/perf-o2" -j 4
ctest --test-dir "$QUANT_ROOT/build/perf-o2" --output-on-failure

cmake -S "$QUANT_ROOT/benchmark" -B "$QUANT_ROOT/build/structures-o2" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DCMAKE_CXX_FLAGS_RELEASE='-O2 -DNDEBUG -g -fno-omit-frame-pointer'
cmake --build "$QUANT_ROOT/build/structures-o2" -j 4

PERF_RUN=$(mktemp -d /tmp/qt-o2.XXXXXX)
python3 -B "$QUANT_ROOT/tools/run_structure_benchmarks.py" \
  --output "$PERF_RUN/structures" --count 10000000 --rounds 3
python3 -B "$QUANT_ROOT/tools/service_load.py" \
  --binary "$QUANT_ROOT/build/perf-o2/cpp_trader" \
  --output "$PERF_RUN/service" --rates 100,300,600,1000,1500 --rounds 3
# 诊断对照：只取消同步 submit 等待，终态延迟仍为 1ms。
python3 -B "$QUANT_ROOT/tools/service_load.py" \
  --binary "$QUANT_ROOT/build/perf-o2/cpp_trader" \
  --output "$PERF_RUN/zero-delay" --rates 1000 --rounds 3 --ack-delay-ms 0
```

本次明确使用 `-O2`；以前的 `-O3` 也是优化构建，不是没有意义。生产性能应使用与部署一致的优化参数，O3 不保证一定比 O2 快。`-g` 保留符号，`-fno-omit-frame-pointer` 保留栈帧信息供采样使用；这项设置也应记录。地址/线程检测版用于查错，性能数据单独测。

## 5. Linux perf 复跑步骤（本次未执行）

先在目标 Linux 检出仓库，并把 `QUANT_ROOT` 改成该机器的真实目录；按上面的 O2 配置构建。不要直接把 Mac 二进制搬过去。

基础结构可以用相同负载分组统计，保持同一处理数量，并用 `--case=mutex` 对照。先检查 `perf list`，再选择支持的事件；下面的缓存和 TLB 名称并非所有处理器都有。

```sh
perf list
PERF_CAPTURE=$(mktemp -d /tmp/qt-perf-capture.XXXXXX)
perf stat -r 3 -e task-clock,context-switches,cpu-migrations,page-faults \
  -o "$PERF_CAPTURE/spsc-software.txt" -- \
  "$QUANT_ROOT/build/structures-o2/structure_benchmark" --case=spsc --count=100000000 --capacity=16
perf stat -r 3 -e '{cycles,instructions}' \
  -o "$PERF_CAPTURE/spsc-cpu.txt" -- \
  "$QUANT_ROOT/build/structures-o2/structure_benchmark" --case=spsc --count=100000000 --capacity=16
perf stat -r 3 -e '{branches,branch-misses}' \
  -o "$PERF_CAPTURE/spsc-branch.txt" -- \
  "$QUANT_ROOT/build/structures-o2/structure_benchmark" --case=spsc --count=100000000 --capacity=16
perf stat -r 3 -e '{cache-references,cache-misses}' \
  -o "$PERF_CAPTURE/spsc-cache.txt" -- \
  "$QUANT_ROOT/build/structures-o2/structure_benchmark" --case=spsc --count=100000000 --capacity=16
perf stat -r 3 -e '{dTLB-loads,dTLB-load-misses}' \
  -o "$PERF_CAPTURE/spsc-tlb.txt" -- \
  "$QUANT_ROOT/build/structures-o2/structure_benchmark" --case=spsc --count=100000000 --capacity=16
```

这些计数含程序启动和预热，不能直接除以仅正式计数就声称精确的每次队列成本；本例 1 亿次正式操作可降低固定开销占比，仍要注明口径。通用计数器通常统计被测进程的各线程，并非只看主线程。

分析完整服务时，不能仅用 `perf` 包住 Python 压测客户端，然后把混合样本当成 C++ 热点。用独立诊断轮次启动较长负载：

```sh
LOAD_PROFILE=$(mktemp -d /tmp/qt-service-profile.XXXXXX)
python3 -B "$QUANT_ROOT/tools/service_load.py" \
  --binary "$QUANT_ROOT/build/perf-o2/cpp_trader" --output "$LOAD_PROFILE/run" \
  --rates 600 --duration 60 --warmup 2 --rounds 1
```

在另一个终端，把 `LOAD_PROFILE` 设为刚才打印/创建的目录；服务就绪后读取 `$LOAD_PROFILE/run/r1-rate600/pids.json`，取得当前的 C++ 与券商辅助进程 PID（进程编号），分别采集。以下 `TRADER_PID` 是该 JSON 里的 `cpp_trader` 数字：

```sh
# 填入本轮仍在运行的 cpp_trader 进程编号。
TRADER_PID=12345
perf stat -p "$TRADER_PID" -e '{cycles,instructions}' -o "$LOAD_PROFILE/cpp-stat.txt" -- sleep 20

# record 单独另跑同样负载；不要把开着分析器的数值当无扰动性能基线。
perf record -F 99 -e cycles:u -g --call-graph dwarf,16384 \
  -p "$TRADER_PID" -o "$LOAD_PROFILE/cpp.data" -- sleep 20
perf report -i "$LOAD_PROFILE/cpp.data" --stdio > "$LOAD_PROFILE/cpp-report.txt"
perf script -i "$LOAD_PROFILE/cpp.data" > "$LOAD_PROFILE/cpp.stacks"
```

`cycles:u` 只采用户态 CPU。它不覆盖内核消耗，也不记录等待时间；需要时另做内核/等待分析。`--call-graph dwarf` 用调试展开信息，采集开销高于只用帧指针；可按目标二进制栈展开质量选择 `fp`。99Hz 只是诊断起点，样本不足时延长时间，不要把很少的样本解读得过细。Python 进程要另行采集，普通原生调用栈也不自动等于 Python 函数级调用栈。

已有 [FlameGraph 官方工具](https://github.com/brendangregg/FlameGraph) 后，令 `FLAMEGRAPH_DIR` 指向实际目录：

```sh
"$FLAMEGRAPH_DIR/stackcollapse-perf.pl" "$LOAD_PROFILE/cpp.stacks" > "$LOAD_PROFILE/cpp.folded"
"$FLAMEGRAPH_DIR/flamegraph.pl" "$LOAD_PROFILE/cpp.folded" > "$LOAD_PROFILE/cpp-flamegraph.svg"
```

以上采集成功、栈符号可读、计数器有效后，才能在面试中说“我用 perf 验证了某个热点”。当前还没有这些证据，不应预先填结论。

## 6. 面试表达

可以按下面的顺序说，数字引用本轮工程记录，不背一个脱离条件的“几千万 QPS”：

> 我先把真实交易进程和存储线程跑起来，用独立客户端按固定到达率施压，末端接可配置延迟的木桩。接单落盘、券商提交 OK 和终态落盘分别定义，不把写入 socket 当成交。除了吞吐，还看平均值、P50、P99、P99.9、最大延迟，以及积压、拒绝、超时和丢弃。
>
> 发现退化后，先分清计算瓶颈还是等待瓶颈。这次同步木桩等待 1ms 时，增加发单速率会产生明显积压；取消这项等待的对照能区分下游串行等待与核心计算能力。它是定位实验，不是把真实券商优化到了零延迟。
>
> 我再用 O2 编译的微基准比较 SPSC 和互斥锁队列、对象池和堆分配，控制消息大小、容量、并发方式和等待策略，保留每轮结果。批量首尾计时看平均成本，另做采样看队列停留延迟，并验证采样会不会改变吞吐。局部收益最终还要回到相同负载的完整链路里验证。
>
> 这次在 Mac 上额外采了线程栈，看到存储线程的大量采样点在 SQLite 提交和磁盘同步路径。这个采样包含等待，不等于 CPU 占比，也不能解释每一笔尾延迟。Linux 上会用 perf stat 验证硬件事件、perf record 定位 CPU 热点；这部分尚未执行，我不会把计划说成经历。

完整测量结果和限制见 [2026-10-28 工程记录](engineering/performance-o2-macos-20261028.md)。

参考：[perf stat](https://man7.org/linux/man-pages/man1/perf-stat.1.html)、[perf record](https://man7.org/linux/man-pages/man1/perf-record.1.html)、[perf list](https://man7.org/linux/man-pages/man1/perf-list.1.html)、[CPU 火焰图定义](https://www.brendangregg.com/flamegraphs.html)、[off-CPU 分析](https://www.brendangregg.com/offcpuanalysis.html)、[微基准防止编译器消除](https://google.github.io/benchmark/user_guide.html#preventing-optimization)、[C++ 单调时钟规范](https://eel.is/c++draft/time.clock.steady)、[Linux vDSO](https://man7.org/linux/man-pages/man7/vdso.7.html)、[Intel 指令与计数器手册](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html)。
