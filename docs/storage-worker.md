# 存储工作线程：取请求、保存、送回回执

本单元先于订单回报处理。存储线程属于配套工程代码，由助手实现；本次 CMake 配置由使用者亲写。
项目主程序仍是原来的队列示例，本次用测试程序实际运行 StorageWorker 与 Engine，下一步再接主程序事件循环。

## 先看这三个角色

- `SqliteStorage`：会保存、会读取数据库，本身不开线程。
- `StorageWorker`：拥有一个长期运行的 `std::jthread`，在线程内部创建和使用 `SqliteStorage`。
- `Engine`：只由交易线程访问。存储线程不调用 Engine，也不修改正式账户。

```text
交易线程                         存储线程
Engine::place()
    → 保存请求队列 →             pop(storage_snapshot)
                                  SqliteStorage::save(storage_snapshot)
                                  事务提交后生成 StorageAck
    ← 保存回执队列 ←             push(ack)
Engine::on_storage_ack(ack)
    → 正式状态生效，返回是否允许发单
```

本次测试真的完成了这条链路，数据库和两条队列都参与运行，没有连接券商。

## 文件与接口

- `include/storage_worker.h`：生命周期接口、配置和退出报告。
- `src/storage_worker.cpp`：启动交接、保存循环、退出处理。
- `test/storage_worker_test.cpp`：真实双线程、数据库和 Engine 的组合测试。

创建 `StorageWorker` 时，内部线程先打开数据库、读取最新本地记录，然后用 Promise 通知构造函数。
构造函数通过 Future 等到启动成功才返回；打开失败则在调用线程抛出异常。
这只发生在启动阶段，逐笔请求仍用 SPSC（单生产者、单消费者）队列。
成功发布 Promise 的结果与 Future 等到就绪之间建立同步关系，因此调用方可以读取已经写好的启动快照。
参见 [C++ 工作草案：Future 共享状态](https://eel.is/c++draft/futures.state)。

`get_startup_snapshot()` 仅是启动时的本地快照，不是实时账户，也不代表已经与券商核对。
新库返回空值，不自动填入一笔资金；已有未完成订单时也不自动恢复发单。

## 重点读这个循环

```cpp
void StorageWorker::run(std::stop_token stop, SqliteStorage &storage) {
  while (!stop.stop_requested()) {
    // 必须先观察“输入已关闭”，再判断队列是否为空。
    // 若反过来，可能先看到空队列，随后生产者 push 最后一笔并关闭输入，
    // 本线程再看到关闭就退出，把那最后一笔漏掉。
    const bool input_closed = requests_closed_.load(std::memory_order_acquire);
    StorageSnapshot storage_snapshot{};
    if (!storage_requests_.pop(storage_snapshot)) {
      if (input_closed) {
        exit_report_.reason = StorageWorkerExitReason::Drained;
        return;
      }
      pause_polling();
      continue;
    }

    exit_report_.last_ack = storage.save(storage_snapshot);
    exit_report_.last_ack_enqueued = false;

    // 当前回执没有交出去之前，不读取下一笔请求。满队列不会导致丢回执。
    while (!storage_replies_.push(*exit_report_.last_ack)) {
      if (stop.stop_requested()) return;
      pause_polling();
    }
    exit_report_.last_ack_enqueued = true;

    if (exit_report_.last_ack->error_code != 0) {
      exit_report_.reason = StorageWorkerExitReason::SaveFailed;
      return;
    }
  }
  // request_abort / jthread 析构请求中止时，保留默认的 Aborted 原因。
}
```

这段循环的三条业务约束：

1. 必须等 `save` 返回，才能返回保存结果；成功回执只来自数据库事务提交成功。
2. 回执队列满时保留当前回执，不取下一笔。否则既可能丢结果，也可能把后面的状态写得更远。
3. 保存失败后先送回失败回执，再停止读取后续请求。未处理请求仍留在原队列，交给管理端核对。

`input_closed` 要先读，再尝试 `pop`。唯一生产者先完成最后一次投递，再 release 发布“关闭”；
消费者 acquire 看到关闭后，后面的队列读取才能据此判断真正排空。
如果先判断空，随后才看到关闭，就可能漏掉两次检查之间投递的最后一笔。

## 正常退出与异常中止

正常退出顺序：

1. 交易线程停止产生新保存请求，最后一次入队后调用 `close_requests()`。
2. 交易线程继续消费并处理回执，等待 `get_finished()`；不能此时停止消费、直接阻塞在 `join()`。
3. `get_finished()` 后再读空剩余回执，调用 `join()`，检查退出原因是否为 `Drained`。

回执队列可能满。若交易线程不消费就等待退出，存储线程会等队列空位，双方互相等待。
`Drained` 只保证请求已处理、回执已入队，不保证调用方已经处理了这些回执。

异常退出时可调用 `request_abort()`。它会结束空闲或回执队列等待，但不会取消正在执行的数据库保存。
`join()` 返回 `Aborted` 时，不能当成正常排空。应查看 `last_ack` 和 `last_ack_enqueued`，
并保留请求队列以及数据库供后续核对。
例如 `last_ack.error_code == 0` 但 `last_ack_enqueued == false`，表示数据已经保存，回执尚未送出。

`std::jthread` 析构时，如果仍关联线程，会请求停止并等待结束；这里将其作为异常路径的兜底。
它不会自动帮我们排空业务队列。成员 `worker_thread_` 放在最后声明，确保先等待线程退出，再析构线程使用的其他成员。
参见 [C++ 工作草案：jthread 析构](https://eel.is/c++draft/thread.jthread.cons)。

意外的线程异常保留在退出报告 `exception` 中；管理端不能只看到 finished 就当成成功。
等待磁盘调用返回的时间取决于操作系统和设备，本组件不承诺中止请求立即生效。

## 轮询与性能边界

默认空闲或回执队列满时暂停 50 微秒，避免无限空转。实际唤醒可能更晚，会影响端到端延迟。
配置 `idle_pause=0` 使用 yield 轮询，可能持续占用 CPU，也不保证固定唤醒延迟。
这个默认值尚未经性能调优；后续要在优化构建中分别测核心处理和包含磁盘提交的整条链路。
Promise/Future 的共享状态仅在启动时创建，保存循环的消息和退出记录使用值对象；SQLite 自身仍可能分配内存。

## 这次你写的 CMake

第一处，把 `trader_storage` 的源文件列表改为：

```cmake
add_library(trader_storage STATIC
    src/sqlite_storage.cpp
    src/storage_worker.cpp
)
target_link_libraries(trader_storage PUBLIC Threads::Threads)
```

已有 include 路径、C++20 和 SQLite 链接配置继续保留。
`trader_storage` 是静态库，里面出现了线程实现；`Threads::Threads` 是 CMake 检测出的平台线程依赖。
`PUBLIC` 使依赖这个静态库的目标也得到相应线程链接要求，具体平台可能不需要额外链接参数。

第二处，在现有 `foreach(quant_test IN ITEMS ...)` 列表里加上 `storage_worker`。
循环会为它生成测试程序、链接公共依赖、注册测试并设置超时。

然后在 `endforeach()` 后、仍在 `if(BUILD_TESTING)` 内补充：

```cmake
target_link_libraries(storage_worker_test PRIVATE trader_storage)
```

这组测试用到了真正的存储组件，需要额外链接 `trader_storage`。
同一个目标多次调用 `target_link_libraries` 会追加依赖；循环里已有的
`trader_core` 和 `Threads::Threads` 仍然保留，无须重复创建测试目标。
之前的 `order_report.cpp` 练习仍暂缓，本次不把它加入构建。

在项目根目录执行：

```sh
cmake -S . -B build/debug -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build/debug
ctest --test-dir build/debug -R '^storage_worker$' -V
```

成功输出包括：

```text
实跑链路：place → 请求队列 → SQLite提交 → 回执队列 → on_storage_ack
结果：订单1允许提交，正式账户预留2010元；本测试未连接券商。
45 项检查，0 项失败
```

`-V` 显示成功测试的详细输出。也可省略筛选条件运行所有测试。
本项目的正式 CMake 文件本次未被助手修改；测试结果来自应用上述配置的临时源码副本。

## 已执行的验证

2026-10-24，macOS ARM64 / Apple Clang 21：临时副本的七个测试程序在调试、优化、
地址与未定义行为检测、线程竞争检测四种构建中均通过。新测试含45项检查，包括12轮最后一次投递后立即关闭的重复检查。

具体覆盖：启动失败传回调用线程、损坏记录拒绝启动、初始状态显式保存、Engine 真正收到保存回执、
重复确认、满回执队列恢复、满队列时中止与析构、未送出回执的保留、保存失败停止后续请求、
真实数据库写锁错误、启动读取但不自动发单、关闭时最后一笔不能丢失。
这些测试不等于所有调度次序都已证明正确，也不是磁盘断电或真实券商联调验证。

本次还实际用 LLDB 停在第二笔保存完成的位置：线程2执行 `StorageWorker::run`，
记录序号为1，预留现金为20100000，回执为 `{sequence=1, error_code=0}`；
线程1等待回执。继续运行后45项检查通过，进程正常退出。

## 亲自看一次调试现场

构建调试版本后：

```sh
lldb ./build/debug/storage_worker_test
```

在编辑器里给 `exit_report_.last_ack_enqueued = false;` 那行打断点；或用 LLDB 按当前文件行号设置。
第一次停下是显式保存初始账户的序号0，继续后第二次是订单准备的序号1。
停在第二次时执行：

```text
thread list
frame variable storage_snapshot
frame variable this->exit_report_.last_ack
bt 4
```

应能看到交易/测试线程与存储线程，存储线程中的 `storage_snapshot.sequence=1`、订单号1、
`reserved_cash=20100000`（整数金额单位，对应2010元），以及成功的存储回执。
此时事务已经提交，但第二笔回执尚未发布。然后禁用断点并继续，让测试完成。
