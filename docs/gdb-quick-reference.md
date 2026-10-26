# GDB常用命令：结合订单保存与提交过程

GDB是GNU Debugger，调试器；当前Mac实际安装的是LLDB，本轮性能采样使用sample。下面的GDB命令供有GDB的环境使用，本机没有安装或实际运行GDB。

| 要做什么 | GDB命令 | 说明 |
|---|---|---|
| 带参数启动 | `gdb --args /绝对路径/cpp_trader 参数...` | 进入后用`run`或`r`运行 |
| 函数断点 | `b Engine::place` | 进入下单准备时停住 |
| 位置断点 | `b engine.cpp:60` | 行号随代码修改而变，先核对源码 |
| 条件断点 | `b Engine::place if id == 1` | 只观察订单1 |
| 查看/停用/删除断点 | `info break`、`disable 1`、`delete 1` | 数字是断点编号 |
| 下一行，不进入调用 | `next`或`n` | 调用函数执行完再停 |
| 下一行，进入调用 | `step`或`s` | 有调试信息时进入函数 |
| 跑到当前函数返回 | `finish` | 避免逐行走完辅助函数 |
| 继续 | `continue`或`c` | 到下一断点或程序结束 |
| 看变量 | `p id`、`p ack`、`p this->confirmed_snapshot_` | 必须停在这些变量可见的栈帧 |
| 看局部变量/参数 | `info locals`、`info args` | 优化构建可能显示变量被优化掉 |
| 看调用栈 | `bt`、`bt full` | full增加每层的局部变量 |
| 切换栈帧 | `frame 2`、`up`、`down` | 切换后再看对应函数的变量 |
| 看线程/切线程 | `info threads`、`thread 2` | 数字是GDB显示的线程编号 |
| 一次看所有线程栈 | `thread apply all bt full` | 分辨交易线程、存储线程各在做什么 |

断点与单步语义参考[GDB断点文档](https://sourceware.org/gdb/current/onlinedocs/gdb.html/Set-Breaks.html)、[单步文档](https://sourceware.org/gdb/current/onlinedocs/gdb.html/Continuing-and-Stepping.html)；线程命令参考[线程文档](https://sourceware.org/gdb/current/onlinedocs/gdb.html/Threads.html)。

看本项目的一笔订单，可以按下面三个断点走：

```gdb
b Engine::place
b Engine::on_storage_ack
b IpcBroker::try_submit
run
```

在`place`看订单编号、数量和价格；在`on_storage_ack`看`ack.sequence`和`ack.error_code`；到`try_submit`再看要发给券商的`order`。要理解的是“准备记录保存成功，才允许发单”，不能只看函数有没有被调用。`on_storage_ack`也会处理成交记账后的保存回执，需结合用途和序号分辨。

只在离线调试实例中这样停断点。停止期间真实时间继续流逝，恢复执行后可能触发存储或券商提交超时，不能把断点下的耗时当性能结果，也不应因此修改正式超时默认值。

## 已有core文件怎么查

core文件是进程在某一时刻的内存现场，不是运行日志；它与本项目基准中的`core`模式没有关系。先拿到发生问题时同版本的可执行文件、调试符号和共享库，再打开：

```sh
gdb /绝对路径/cpp_trader /绝对路径/core文件
```

```gdb
info threads
thread apply all bt full
thread 2
frame 0
info args
info locals
p this->halt_reason_
```

最后一行只适用于当前栈帧确实是Engine成员函数且`this`可读的情况。分析core文件不能继续执行或调用对象成员函数；缺失的内存、符号或被优化掉的变量也无法凭空恢复。文件加载方式见[GDB文件文档](https://sourceware.org/gdb/current/onlinedocs/gdb.html/Files.html)。

## 当前Mac对应的LLDB命令

| GDB | LLDB |
|---|---|
| `b Engine::place` | `breakpoint set -n Engine::place` |
| `run` / `n` / `s` / `finish` / `c` | `run` / `next` / `step` / `finish` / `continue` |
| `info locals` | `frame variable` |
| `bt` | `thread backtrace` |
| `info threads` | `thread list` |
| `thread 2` | `thread select 2` |
| `thread apply all bt` | `thread backtrace all` |

性能定位用采样，业务顺序用断点。二者回答的是不同问题。
