# 在 Linux / CVM 上构建、压测和生成火焰图

CVM 是云服务器。这里提供的是当前源码和在服务器上本地编译的脚本，支持 Linux x86-64 / ARM64，不是把 Mac 可执行文件改个名字。C++ 性能构建统一 `-O2 -DNDEBUG -g -fno-omit-frame-pointer`。实际依赖与架构以服务器编译和测试结果为准。

当前开发机是 ARM Mac，没有 Linux 容器或虚拟机运行环境。因此本次验证包含本地构建、压测回归、Linux 统计解析和火焰图渲染流程；尚未声称在你的 CVM 上执行成功，也没有伪造实际 Linux 火焰图。

## 1. 在 CVM 上拉取代码

第一次使用：

```sh
git clone git@e.coding.net:xverse-git/rickon-self/quant_trade.git
cd quant_trade
git switch master
```

已有仓库，在仓库目录更新：

```sh
git switch master
git pull --ff-only origin master
```

SSH 需要配置该仓库的访问权限；也可使用仓库提供的 HTTPS 地址认证拉取。压测客户端、木桩、测试、脚本和固定版本 FlameGraph 都随本次提交提供。

同一份 C++ 基准通过 `benchmark/platform.h` 区分平台：

```cpp
#if defined(__APPLE__)
    // macOS：统计 CPU 用时，不提供按 CPU 编号硬绑核。
#elif defined(__linux__)
    // Linux：统计 CPU 用时，支持 pthread_setaffinity_np 绑核。
#else
    #error "Unsupported platform"
#endif
```

使用编译器内置的 `__APPLE__` / `__linux__`，不需要手动定义 `MAC`、`LINUX`。通用的队列、对象池和 steady_clock 计时逻辑保持共用。Python 在运行时识别系统，shell 脚本用 `uname`；perf 采集只支持 Linux。

## 2. 安装依赖

Ubuntu 22.04 和 24.04 可以直接执行安装脚本：

```sh
sudo bash tools/linux_setup.sh
```

只需要编译时，可跳过 perf 安装：

```sh
sudo bash tools/linux_setup.sh --build-only
bash tools/linux_build.sh
```

脚本从 `/etc/os-release` 识别发行版，并显示内核版本。`uname -a` 中的 5.15 等数字是 Linux 内核版本，不是 Ubuntu 的 22.04/24.04 版本号；脚本报不支持时，先执行 `cat /etc/os-release`。

它安装下列依赖，不修改内核性能参数。手动安装命令如下：

```sh
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build python3 libsqlite3-dev git perl procps util-linux
sudo apt-get install -y linux-tools-common "linux-tools-$(uname -r)"
perf --version
```

云厂商定制内核可能没有对应的 `linux-tools-$(uname -r)` 包。如果报包不存在，先检查 `uname -r` 和发行版，安装该内核对应的 perf；Ubuntu 通用内核可查看 `linux-tools-generic`。不要把“安装了一个 perf 命令壳”当成工具已经可用，以 `perf --version` 和实际采集为准。

其他系统所需工具相同：支持项目所用 C++20 功能的 GCC/Clang、CMake >=3.20、Ninja、Python >=3.10、SQLite 开发库及 Python SQLite 运行库 >=3.37、Perl、procps、perf。项目使用的 Python 接口兼容 3.10，构建入口已统一接受 3.10，无需为 Ubuntu 22.04 额外安装 3.11。旧发行版的编译器和 SQLite 可能不足。脚本检查 Python/SQLite，CMake 检查开发库，缺失就明确停止。

FlameGraph 的两个 Perl 脚本和许可证已经随仓库附带，无需在 CVM 访问 GitHub。固定来源版本见 `tools/vendor/FlameGraph/UPSTREAM.json`。

## 3. O2 编译并跑正确性测试

在仓库根目录：

```sh
bash tools/linux_build.sh
```

默认并行编译 2 个任务，适合小规格机器。需要指定解释器或编译并发时：

```sh
PYTHON=python3.10 JOBS=4 bash tools/linux_build.sh
```

生成：

- `build/linux-o2/cpp_trader`：真实交易服务。
- `build/linux-o2/engine_benchmark`：已有 Engine 组件基准。
- `build/linux-structures-o2/structure_benchmark`：SPSC、互斥锁队列、对象池和时钟基准。

脚本会运行 CTest；先处理正确性失败，再看性能。它不自动修改内核参数，不要求把整个系统设置成某种调优模式。

## 4. 无分析器的性能基线

```sh
bash tools/linux_bench.sh
```

默认输出在仓库 `build/cvm-results-时间/`，顺序执行三轮基础结构和完整链路压测。也可以指定新的结果目录：

```sh
bash tools/linux_bench.sh /data/qt-run-001
```

结果目录必须不存在。数据库就写在这个目录，应该放在你要测的磁盘上；不要放到 tmpfs（内存文件系统）后把数据当成磁盘持久化性能。可以用 `findmnt -T /data` 或 `df -T /data` 确认。只有 Unix socket 自动放到 `/tmp/qt-sock-*` 的短路径，结束后清理。

快速确认全流程：

```sh
ROUNDS=1 COUNT=100000 RATES=100,600 DURATION=2 WARMUP=0.5 \
  bash tools/linux_bench.sh build/cvm-smoke
```

正式数据中，整体链路保留吞吐、平均值、P50、P99、P99.9、max、丢弃、超预算、原始逐笔时间和账本校验。Linux 的 CPU 累计用时直接读 `/proc/PID/stat`，不再受 `ps` 秒级显示精度影响。元数据记录允许使用的 CPU、CPU 拓扑、内核、虚拟化信息和测试前后 `/proc/stat`；其中 steal 是宿主机未给虚拟机运行机会的时间，要留意云环境争用。

需要只跑某一项：

```sh
python3 -B tools/run_structure_benchmarks.py \
  --binary build/linux-structures-o2/structure_benchmark --output build/structures-only
python3 -B tools/service_load.py \
  --binary build/linux-o2/cpp_trader --output build/service-only \
  --rates 100,300,600,1000,1500 --rounds 3
```

队列绑核可给多轮运行器加 `--producer-cpu=N --consumer-cpu=M`。编号必须在该进程允许的 CPU 集合内；选不同物理核还是同核线程，需要根据 `lscpu -e` 判断并记录，不自动猜。

## 5. 一条命令采集整体服务并出火焰图

基线跑完后，再单独执行诊断：

```sh
python3 -B tools/linux_profile.py \
  --target service --rate 600 --seconds 20 --output build/profile-service
```

脚本会启动新模拟服务和账本，识别并验证自己启动的进程关系，然后分别采集 C++ 与 Python 券商辅助进程；不会把压测客户端当成 C++ 热点。采集结束后继续排空并核对账本，再生成：

```text
build/profile-service/
  metadata.json
  summary.json
  record/
    load/                         此轮带分析器的负载数据
    cpp_trader/
      perf.data                   原始采样
      perf.stacks                 展开的调用栈
      perf.folded                 合并栈及样本数
      report.txt                  perf 文本报告
      flamegraph.svg              C++ 火焰图
    broker_helper/
      flamegraph.svg              辅助进程的原生调用栈火焰图
```

把 SVG 下载到本机，用浏览器打开即可。可以点函数放大，也可以搜索函数名。线程编号保留在根节点，方便区分交易线程和存储线程。Python 图展示解释器及扩展库的原生栈，不自动等于 Python 源码函数级分析。

默认事件是 `cpu-clock:u`：基于软件 CPU 时钟采样，只看用户态执行时间。这样即使虚拟机没有开放 PMU（处理器性能监控单元），仍有机会采到 CPU 热点；它不是缓存未命中数据，也不包含等待时间。支持硬件事件的 CVM 可以显式选择：

```sh
python3 -B tools/linux_profile.py --target service --rate 600 --event cycles:u \
  --output build/profile-service-cycles
```

默认 `--call-graph dwarf,16384` 使用调试展开信息，方便追踪预编译库；开销较大，诊断结果不混进无分析器基线。确认栈完整后可以对照 `--call-graph fp`，使用帧指针展开。遇到大量 `[unknown]`，先检查符号和展开方式，不应直接解读这张图。

如果报 `Operation not permitted` / 权限不足，记录会留在 `perf.log`。在你自己的测试 CVM 上，可以授权仅这次诊断使用管理员权限，例如：

```sh
sudo "$(command -v python3)" -B tools/linux_profile.py \
  --target service --rate 600 --seconds 20 --output build/profile-service-root
```

使用新的输出目录；该轮输出归 root 所有。脚本不会自行调用 sudo 或更改全局 `perf_event_paranoid`。如果硬件事件不支持，提权也无法把未开放的硬件计数器变出来；CPU 火焰图先用默认软件事件。

空采样、无效调用栈或渲染失败会报错，保留现场，不会生成一张空图并宣称成功。

## 6. perf stat：分组观察硬件事件

```sh
python3 -B tools/linux_profile.py --mode stat --target service --rate 600 \
  --seconds 10 --output build/stat-service
```

默认按 software、cpu、branch、cache、tlb 五组顺序执行，每组启动新的模拟负载，C++ 和辅助进程分别输出 `stat.csv`。指标包括 CPU 周期与指令数、分支预测错误、缓存未命中、数据 TLB（地址转换缓存）未命中，以及调度切换。具体硬件事件先以 `perf list` 为准。

不支持的事件或无权限保留为 `unavailable/failed`，不会填零；其他组继续执行，最终状态汇总在 `summary.json`。缺失事件会令命令返回非零，便于自动运行时发现不完整结果。检查 `stat.csv` 的事件实际运行比例；硬件计数器不足时会轮流采集，不能忽略这种误差。

只跑一组可以用 `--stat-group branch`，也可以选择 `cpu`、`cache`、`tlb` 或 `software`。

## 7. 给基础结构出火焰图

```sh
python3 -B tools/linux_profile.py --target spsc --count 100000000 --capacity 16 \
  --output build/profile-spsc
python3 -B tools/linux_profile.py --target mutex --count 100000000 --capacity 16 \
  --output build/profile-mutex
python3 -B tools/linux_profile.py --mode stat --stat-group cache --target spsc \
  --count 100000000 --output build/stat-spsc-cache
```

也支持 `--target pool` 和 `--target heap`。基础结构采集按操作次数运行，`--seconds` 只控制 service；数量很少时可能采不到足够栈。此模式包含程序启动和预热，不能直接把 perf 总计数除以正式操作数就声称精确的单次操作成本。

## 看图时要守住的口径

火焰图宽度表示采样占比，父节点包含子节点，横轴不是时间。CPU 图看不见线程等磁盘、锁、网络的全部等待时间；如果服务延迟高而 CPU 不忙，应结合阶段时间戳和等待分析。云服务器还会受宿主机调度、虚拟磁盘和共享资源影响，不能把 CVM 数字等同于物理交易服务器。

参考：[perf record](https://man7.org/linux/man-pages/man1/perf-record.1.html)、[perf stat](https://man7.org/linux/man-pages/man1/perf-stat.1.html)、[Linux perf 权限说明](https://docs.kernel.org/admin-guide/perf-security.html)、[FlameGraph 官方仓库](https://github.com/brendangregg/FlameGraph)。
