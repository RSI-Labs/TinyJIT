# TinyJIT Zygote IPC 使用指南

本文说明如何启动 TinyJIT 的 Zygote 服务，以及如何从常驻进程通过 Unix
domain socket 以 IPC 方式提交任务。CLI 的 `--zygote-call` 适合调试；对
agent supervisor、任务调度器或其他常驻宿主，应该使用本文的 IPC 客户端方式，
避免每个任务重新启动一个 `tj` 客户端进程。

## 1. 架构回顾

```text
                 +------------------------------+
宿主/agent ----->| 持久 IPC 客户端进程           |
                 |  Unix domain socket          |
                 +--------------+---------------+
                                | 每次任务一个连接
                                v
                 +------------------------------+
                 | 预热的 TinyJIT Zygote 父进程  |
                 |  VM + Program + 常量 + 模块   |
                 |  已加载 FFI / 已编译 JIT 页   |
                 +--------------+---------------+
                                | fork() + COW
                                v
                 +------------------------------+
                 | 每个任务一个短生命周期子进程  |
                 |  读文件/执行函数/输出/退出    |
                 +------------------------------+
```

- 父进程只在启动时执行一次顶层预加载，然后单线程 accept/reap；
- 每个连接 fork 一个子进程，继承 VM/堆/模块/常量/JIT 代码页/FFI 库；
- 子进程写入自己的栈/heap/模块字段时才触发 COW；
- 子进程退出后资源释放，不会把可变状态或内存泄漏带回父进程。

### 预热与 Phase 1/Phase 2 模块缓存

`--zygote` 父进程在启动时编译并展开顶层程序的 import，所有源文件 raw bytes、上下文
无关的展开源码、依赖图和路径解析结果都进入 Phase 1 进程内缓存（
`src/imports.c`，以 canonical path + `dev/ino/size/mtime_ns/ctime_ns` 校验）。父进程
完成预热后这些缓存页保持只读，`fork()` 出的每个任务子进程直接通过 COW 共享，无需
重新读盘或展开公共模块；`--json` 报告中的 `module_cache.entries/raw_misses` 可用于
确认父进程预加载确实填充了缓存。

如果同时启动 Phase 2 cache daemon，可以给 Zygote 服务加 `--cache-socket`：

```sh
./tj --cache-daemon /tmp/tinyjit-cache.sock &
./tj --cache-socket /tmp/tinyjit-cache.sock --zygote /tmp/tinyjit.sock app.tj
```

这样父进程先从 daemon 获取校验后的 `ModuleArtifact`，以共享只读 mmap 打开
bytecode/常量/名字表，预热后 fork 的子进程继续共享这些只读 mmap 页；常驻 VM 堆和
JIT 代码页仍按原有 Zygote 机制共享。`--cache-socket` 同时启用 Scheme C 的共享
JIT native code cache：父进程/子进程编译出的函数机器码按 program hash + type
feedback signature 写入 daemon，其他进程可复用同一份只读可执行 JIT blob，跳过
重复 codegen；完整格式、协议、失效级联、LRU、权限和指标见
[docs/MODULE_CACHE.md](MODULE_CACHE.md)。

## 2. 启动服务端

方式一（直接监听，推荐）：

```sh
./tj --zygote /tmp/tinyjit.sock examples/zygote_app.tj
```

方式二（别名）：

```sh
./tj --zygote-socket /tmp/tinyjit.sock examples/zygote_app.tj
```

启动后 stderr 会输出类似：

```text
tinyjit: zygote ready on /tmp/tinyjit.sock (pid 12345)
```

可选参数：

```sh
# 子进程继承的 JIT / 解释器配置
./tj --no-jit --zygote /tmp/tinyjit.sock examples/zygote_app.tj
./tj --jit-threshold 4 --zygote /tmp/tinyjit.sock examples/zygote_app.tj

# 预加载阶段使用 arg()/str_arg()
./tj --arg 7 --zygote /tmp/tinyjit.sock examples/zygote_app.tj

# 查看父进程预热后的 JIT 状态/统计
./tj --dump-jit --zygote /tmp/tinyjit.sock examples/zygote_app.tj
./tj --stats --zygote /tmp/tinyjit.sock examples/zygote_app.tj
```

### 顶层代码是预加载，任务要写成命名函数

`app.tj` 的顶层代码会在父进程**执行一次**，用来初始化公共模块、全局对象和
可选的 JIT warmup。Zygote 任务通过函数名调用：

```tj
// examples/zygote_app.tj
module Counter {
  let value = 0;

  fn add(n) {
    value = value + n;
    return value;
  }
}

fn add_task(n) {
  return Counter.add(n);
}

fn greet_task(name) {
  print("hello", name);
  return len(name);
}
```

上述文件顶层只定义模块和函数，不执行任务；随后请求 `add_task` 或
`greet_task` 即可。

每个子进程拿到父进程模块状态的 COW 副本，所以两次调用 `add_task --arg 5`
在各自子进程里都从初始 `value=0` 开始，不会出现跨任务状态污染。

服务端预加载应保持无活跃后台资源：

- 不要在预加载结束后留下活跃的 `pthread` worker；
- 不要在预加载里打开长期网络/async 事件循环（含 ready/wait 任务、fd watch）或持有活跃
  fiber/子进程 handle；`tj_vm_async_after_fork` 会丢弃继承的调度器状态；
- 需要全局共享的只读数据可以在预加载中初始化，任务内修改不会回写父进程。

### Raw memory（`raw_ptr<T>` / `raw_slice<T>`）在 Zygote 中的语义

`raw_alloc<T>` 分配的底层 `calloc` 内存和 GC 堆中的 4-cell raw wrapper 都不是共享
内存对象；它们只是进程虚拟地址空间中的普通页面：

- 父进程在预加载阶段通过 `raw_alloc`/`raw_slice_from_address` 建立的缓冲区会被
  `fork()` 继承，父子页表指向相同物理页；只读访问可共享物理页，任一方写入都会触发
  COW 并产生该进程的私有副本，不会回写另一方。
- `raw_ptr<T>`/`raw_slice<T>` 保存的 64-bit 地址只在**当前进程**虚拟地址空间有效。
  不要把 raw 地址当作跨进程共享内存、`mmap(MAP_SHARED)` 或 IPC 句柄；父子进程的
  COW 页面不是可互相观察的共享内存，任务返回值也不能安全地传递指向子进程私有内存的
  裸地址给宿主或父进程。
- 如果在父进程预热阶段保留只读 raw 缓冲区，建议把所有 Zygote task 当作只读消费者；
  task 需要修改时应在子进程内 `raw_alloc` 自己的副本（退出时由进程回收或显式
  `raw_free_memory`）。不要在多个 task 之间依赖 raw 地址上的状态传递；子进程修改/
  释放只影响自己的 COW 副本。
- raw wrapper 本身随 VM 堆一起被 fork 继承；子进程若调用 `raw_free_memory`，释放的是
  子进程地址空间中的映像副本，不会释放父进程的缓冲区。别名/重复释放/悬空指针规则与
  单进程相同；`pthread_vm_after_fork` 清理继承的并发状态不会追踪或释放 raw memory。
- 父进程预加载仍应保持 quiescent（无活跃 pthread/async/fiber）；raw memory 不创建
  线程，但若自定义 FFI/原生代码在 raw 缓冲区上启动了后台工作，同样需要在 fork 前停止。

## 3. 先用 CLI 调试一次

`--zygote-call` 是最简单的调试客户端：

```sh
./tj --zygote-call /tmp/tinyjit.sock add_task --arg 5
# 5

./tj --zygote-call /tmp/tinyjit.sock greet_task --str-arg tiny
# hello tiny
# 4
```

参数规则：

- 所有 `--arg N` 按顺序成为目标函数的整数实参，并同时填充 `arg(0..)`；
- 可选的 `--str-arg S` 追加为最后一个字符串实参，并同时填充 `str_arg()`；
- 任务 `print()` 输出被捕获，客户端先输出捕获的 stdout；
- 如果返回值不是 `nil`，客户端再输出格式化的返回值；
- 任务抛错/运行时错误返回非零退出码，错误文本写到 stderr。

注意：每执行一次 `tj --zygote-call` 仍然要启动一个新的 `tj` 客户端进程。
在 `bench/STARTUP.md` 的测量中，这个客户端进程启动成本会让总延迟回到约
5 ms；要获得亚毫秒 IPC 延迟，请使用下面的常驻客户端方式。

### 3.1 极速 CLI 客户端：`tinyjit-ipc-cli`

`tj --zygote-call` 会启动完整的 `tj` 可执行文件（含编译器/VM 代码映射和
初始化），因此不适合作为高频 agent 的 shell 热路径。仓库提供独立极薄二进制
`tinyjit-ipc-cli`：它只链接 libc / libSystem，不包含编译器、VM、堆、JIT、
FFI 或网络栈，启动后只做参数解析、一次 Unix socket 请求和输出转发。

构建：

```sh
make                 # 同时生成 tj 和 tinyjit-ipc-cli
make ipc-cli         # 只生成 tinyjit-ipc-cli
```

用法（与 Zygote 服务端协议 v1 完全兼容，输出/错误/退出码约定与
`tj --zygote-call` 一致）：

```sh
tinyjit-ipc-cli SOCKET FUNCTION [--arg N]... [--str-arg S]
tinyjit-ipc-cli --socket SOCKET FUNCTION [options]
TINYJIT_SOCKET=SOCKET tinyjit-ipc-cli FUNCTION [options]
```

示例：

```sh
./tinyjit-ipc-cli /tmp/tinyjit.sock add_task --arg 5
TINYJIT_SOCKET=/tmp/tinyjit.sock ./tinyjit-ipc-cli greet_task --str-arg tiny
./tinyjit-ipc-cli -s /tmp/tinyjit.sock echo_task --arg 2 --str-arg hello
```

约定：

- `--socket` / `-s` 优先于位置参数；只有 `FUNCTION` 一个位置参数时，socket
  从 `--socket`、`TINYJIT_SOCKET`、`TJ_SOCKET` 依次查找；
- `--arg N` 最多 64 个，范围与 `tj --zygote-call` 相同（29-bit `int`）；
- `--str-arg S` 可含任意非 NUL 字节，最大 16 MiB；
- 成功时 stdout 先输出任务捕获的 `print`，再输出非 `nil` 返回值（自动换行）；
- 任务运行时错误写到 stderr，退出码 1；本地/协议/连接错误退出码 2；
- 启动优化：`-Os`、省略 unwind/frame-pointer、`-Wl,-dead_strip`（macOS）或
  `-Wl,--gc-sections -Wl,--strip-all`（Linux）、栈上小缓冲区、无 stdio
  buffering、单次 `writev` 发送请求、直接 `write`/`writev` 输出；
  macOS arm64 当前二进制约 **34 KB**。

实测（`bench/ipc_cli_compare.py --runs 100`，包含 Python subprocess 开销）：

| 路径 | 中位数 (ms) |
| --- | ---: |
| 常驻 Python 宿主直连 IPC | 0.591 |
| **`tinyjit-ipc-cli`（每次启动进程）** | **4.081** |
| `tj --zygote-call`（每次启动 `tj`） | 4.766 |

`tinyjit-ipc-cli` 每次 shell 调用比 `tj --zygote-call` 快约 **0.68 ms**；
如果 agent 可以保持常驻连接，仍应直接使用 IPC（约 0.59 ms）。完整的测量
协议和原始数据见 [bench/IPC_CLI.md](../bench/IPC_CLI.md)。

## 4. 推荐：常驻 IPC 客户端

仓库提供可导入/可运行的参考客户端：

```text
examples/zygote_client.py
examples/agent_supervisor.py
```

它包含一个 `ZygoteClient` 类和命令行入口：

```sh
python3 examples/zygote_client.py /tmp/tinyjit.sock add_task --arg 5
python3 examples/zygote_client.py /tmp/tinyjit.sock greet_task --str-arg tiny
```

在一个常驻 Python supervisor 中复用同一个客户端对象：

```python
import sys
sys.path.insert(0, "examples")
from zygote_client import ZygoteClient

client = ZygoteClient("/tmp/tinyjit.sock")

status, stdout, result, error = client.call("add_task", int_args=[5])
if status != 0:
    raise RuntimeError(error.decode())
print("result:", result.decode())

status, stdout, result, error = client.call("greet_task", str_arg="tiny")
print(stdout.decode(), end="")
```

要点：

- **保持宿主进程常驻**，不要在每次任务时重新 `exec tj --zygote-call`；
- 每次 `call()` 创建一个 Unix socket 连接；协议规定**一个连接只承载一次
  请求/响应**，任务完成后服务端关闭该连接；
- 连接创建/关闭成本很低，常驻 IPC 路径在 `bench/STARTUP.md` 中约
  **0.43 ms 最好 / 0.52 ms 中位数**；
- 多个宿主线程/协程可以并发发起连接；服务端每个连接 fork 一个独立子进程并发执行。

## 5. 二进制 IPC 协议规范

以下内容足够让 C/Rust/Go/Node/Java 等任何语言实现自己的客户端。

### 5.1 传输层

- Socket 类型：`AF_UNIX` + `SOCK_STREAM`（Unix domain socket）；
- 服务端 socket 文件权限由服务端设置为 `0600`；
- 一个连接只处理一个任务请求，响应发送完毕后关闭；
- 字节序：所有 `u32` / `i32` 字段均使用 **little-endian**；
- 字段无对齐 padding，连续打包。

### 5.2 请求帧

| 偏移/顺序 | 类型 | 含义 |
| --- | --- | --- |
| 1 | `u32` | magic = `0x544A5A59` |
| 2 | `u32` | version = `1` |
| 3 | `u32` | `fn_len`，函数名 UTF-8 字节数，`1..1024` |
| 4 | `u8[fn_len]` | 目标函数名（不带 padding） |
| 5 | `u32` | `n_int_args`，整数参数数量，`0..64` |
| 6 | `i32[n_int_args]` | 整数实参（two's complement，little-endian） |
| 7 | `u32` | `has_str_arg`，`0` 或 `1` |
| 8 | `u32` | 若 `has_str_arg=1`，字符串字节长度（`0..16 MiB`） |
| 9 | `u8[str_len]` | 若 `has_str_arg=1`，字符串原始字节（可含 NUL） |

参数映射：

- `n_int_args` 个整数按顺序传给目标函数；
- 若 `has_str_arg=1`，字符串按长度作为最后一个函数实参（可含 NUL）；
- 整数也会写入 `arg(0..)`（最多前 16 个），字符串也写入 `str_arg()`；
- 函数名必须在服务启动时编译好的 Program 中存在，例如 `add_task`；
- 不支持在服务端动态编译/执行新的任务源码。

### 5.3 响应帧

响应头固定为 7 个 `u32`（共 28 字节）：

| 顺序 | 类型 | 含义 |
| --- | --- | --- |
| 1 | `u32` | magic = `0x544A5A59` |
| 2 | `u32` | version = `1` |
| 3 | `u32` | `status`：`0` 成功，`1` VM/任务错误，`2` 服务端内部/响应过大错误 |
| 4 | `u32` | `has_result`：`0` 或 `1` |
| 5 | `u32` | `result_len` |
| 6 | `u32` | `stdout_len` |
| 7 | `u32` | `stderr_len` |

头部之后依次是连续的原始字节：

```text
u8[result_len]   # 若 has_result=1，任务返回值按 print 风格格式化后的文本
u8[stdout_len]   # 任务 print() 捕获的 stdout 字节
u8[stderr_len]   # 错误信息字节（成功时为空）
```

约束：`result_len + stdout_len + stderr_len <= 64 MiB`。

### 5.4 状态与错误约定

- `status == 0`：任务正常完成；
- `status == 1`：函数不存在、参数数量错误、`throw`、运行时错误等 VM 错误；
  `stderr` 中包含 VM 错误消息；
- `status == 2`：服务端内部错误或响应超过大小限制；
- 客户端在读取完整 28 字节头/全部 payload 前遇到 EOF，应按协议错误处理；
- 客户端应验证 magic/version，并检查长度上限再分配缓冲区。

### 5.5 Python 协议实现片段

`examples/zygote_client.py` 中的核心逻辑：

```python
import socket, struct

MAGIC = 0x544A5A59
VERSION = 1

def recv_exact(s, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = s.recv(n - len(buf))
        if not chunk:
            raise RuntimeError("connection closed")
        buf += chunk
    return bytes(buf)

def call(socket_path, function_name, int_args=(), str_arg=None):
    fn = function_name.encode()
    req = bytearray(struct.pack("<3I", MAGIC, VERSION, len(fn)))
    req += fn
    req += struct.pack("<I", len(int_args))
    for v in int_args:
        req += struct.pack("<i", v)
    if str_arg is None:
        req += struct.pack("<I", 0)
    else:
        raw = str_arg.encode()
        req += struct.pack("<2I", 1, len(raw)) + raw

    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(socket_path)
    s.sendall(req)
    hdr = recv_exact(s, 28)
    magic, version, status, has_res, rlen, olen, elen = struct.unpack("<7I", hdr)
    if magic != MAGIC or version != VERSION:
        raise RuntimeError("bad response")
    payload = recv_exact(s, rlen + olen + elen)
    s.close()
    result = payload[:rlen]
    stdout = payload[rlen:rlen + olen]
    stderr = payload[rlen + olen:]
    return status, stdout, result if has_res else None, stderr
```

### 5.6 其他语言实现清单

实现一个客户端只需要：

1. `socket(AF_UNIX, SOCK_STREAM)` 连接服务端 socket 路径；
2. 按上表写入 little-endian 请求帧；
3. 循环 `recv` 直到读满 28 字节响应头；
4. 解析长度并继续读满 `result_len + stdout_len + stderr_len`；
5. 根据 `status` 处理成功/失败，并关闭连接；
6. 在常驻宿主内复用同一连接调用逻辑（每次调用新建/关闭一个连接即可）。

## 6. 超时、取消与限制

当前实现的行为：

- 服务端对每个连接 `fork()` 一个子进程，子进程执行任务直到完成或进程退出；
- 服务端父进程会非阻塞回收已退出的子进程；
- 当前**没有内置的 `--zygote-timeout` 参数**；如果任务可能死循环，应在
  宿主侧 kill 对应子进程/进程组（当前响应中没有返回子进程 PID；需要该能力时
  可在协议/CLI 中增加 timeout 和任务 PID 字段）；
- 客户端关闭连接不会自动杀死仍在运行的服务端任务子进程；
- 服务端一次只接受一个连接并立即 fork，子进程之间可以并发执行；
- 父进程拒绝覆盖非 socket 文件路径；启动时会清理同路径的旧 socket 文件。

## 7. 安全与隔离边界

- Zygote 是**进程级隔离**（COW 内存、独立堆/栈、独立退出），不是安全沙箱；
- socket 权限 `0600` 只限制本机同用户访问；不要把它暴露给不可信用户；
- 子进程会关闭除任务 socket 外的继承 fd，并把标准 fd 重定向到 `/dev/null`；
  任务 `print` 通过 VM 输出流被捕获，不会污染父进程 stdout；
- 任务仍继承父进程的 cwd、环境变量、uid/gid 和文件系统权限；运行不可信代码时
  请额外使用 OS 用户隔离、容器或 rlimit/seccomp 等沙箱机制；
- 预加载后的父进程必须是 quiescent（无活跃 pthread/网络/async 任务/fiber/子进程），否则
  fork 子进程的行为不可靠。

## 8. 性能参考

`bench/STARTUP.md` 中“读取本机信息 + 读取 `/etc/hosts`”的简单任务（30 次）：

| 路径 | 最好 (ms) | 中位数 (ms) |
| --- | ---: | ---: |
| Zygote IPC（宿主直连 Unix socket） | 0.433 | 0.519 |
| `tinyjit-ipc-cli`（每次启动进程） | 3.481 | 4.081 |
| Zygote CLI（每次启动 `tj --zygote-call`） | 4.529 | 5.050 |
| TinyJIT 冷启动进程 | 3.673 | 4.170 |

结论：**宿主应常驻并直接使用 IPC 协议连接 Zygote 服务端**；shell-only
agent 使用 `tinyjit-ipc-cli`；`tj --zygote-call` 只适合人工/脚本调试。
（`tinyjit-ipc-cli` 行为 100 次交错测量，其余行为 `bench/STARTUP.md` 的
30 次测量；详细口径见 [bench/IPC_CLI.md](../bench/IPC_CLI.md)。）

## 9. 快速验证流程

```sh
# 终端 1：启动预热父进程
./tj --zygote /tmp/tinyjit.sock examples/zygote_app.tj

# 终端 2：调试调用或常驻 Python 客户端
./tj --zygote-call /tmp/tinyjit.sock add_task --arg 5
./tinyjit-ipc-cli /tmp/tinyjit.sock add_task --arg 5
TINYJIT_SOCKET=/tmp/tinyjit.sock ./tinyjit-ipc-cli add_task --arg 5
python3 examples/zygote_client.py /tmp/tinyjit.sock add_task --arg 5
python3 examples/zygote_client.py /tmp/tinyjit.sock greet_task --str-arg tiny
```

验证隔离性：

```sh
./tj --zygote-call /tmp/tinyjit.sock add_task --arg 5   # 5
./tj --zygote-call /tmp/tinyjit.sock add_task --arg 7   # 7，不是 12
```

停止服务端后，socket 文件会被清理；也可以使用 `SIGTERM`/`SIGINT` 正常退出。

## 10. AI agent supervisor 如何通过 IPC 启动和使用

如果 AI agent 本身是一个 Python/Node/Go/Java supervisor，推荐把 TinyJIT Zygote
当作一个**常驻子进程**管理，而不是每个任务重新执行 `tj`：

```text
agent 启动阶段：
    spawn ./tj --zygote <socket> app.tj
    等待 socket 出现
    创建常驻 ZygoteClient

agent 运行阶段（每个任务）：
    client.call("task_fn", int_args=[...], str_arg="...")
    读取 captured stdout / result / error

agent 退出或异常阶段：
    terminate zygote 子进程；等待退出；必要时 kill
    清理临时 socket 目录
```

仓库提供了可直接运行的参考实现
`examples/agent_supervisor.py`，它封装了启动、等待 socket 就绪、调用和清理：

```sh
python3 examples/agent_supervisor.py
```

核心用法：

```python
from examples.agent_supervisor import TinyJitZygoteSupervisor

with TinyJitZygoteSupervisor("examples/zygote_app.tj") as zygote:
    out, result = zygote.call("add_task", int_args=[5])
    print(out.decode(), result.decode())

    out, result = zygote.call("greet_task", str_arg="agent")
    print(out.decode(), result.decode())
```

`TinyJitZygoteSupervisor` 做了这些事：

1. 创建 `0700` 临时目录和 socket 路径；
2. 以 `./tj --zygote SOCKET app.tj` 启动常驻父进程；
3. 轮询 socket 文件就绪，并检查父进程是否提前退出；
4. 复用同一个 `ZygoteClient` 执行任意多个任务；
5. 退出时 `terminate -> wait -> kill` 清理父进程和 socket 目录。

在生产环境中，也可以让 systemd/launchd/supervisor 托管 `tj --zygote` 进程，
agent 只负责连接固定 socket 路径（这样 agent 重启不会影响 Zygote 服务）。

### 重要：任务源码是否需要动态编译

当前 Zygote 服务的 Program 在启动 `app.tj` 时已经固定，因此任务函数必须在
`app.tj` 中预先定义。适合的 AI agent 设计是：

- 在 `app.tj` 中提供通用的受控函数，例如 `run_task(spec_json)`、文件操作、
  JSON 解析、HTTP 请求、FFI 包装函数等；
- 每个任务只通过 IPC 传入参数，子进程执行对应函数并返回结果。

如果 agent 每次都要运行**全新的任意 `.tj` 源码**，当前 Zygote 模式不支持在
服务端动态编译该源码；此时可以：

1. 用普通冷启动 `./tj task.tj`（每个任务单独编译，适合需要强隔离的场景）；或
2. 让固定 `app.tj` 内置一个任务解释器/有限操作集合，由参数驱动；或
3. 后续扩展一个在子进程中 compile 任务源码的模式。

另外，当前服务端没有内置任务超时/取消；不可信或可能死循环的 agent 任务应由
外层 worker/sandbox 管理，超时时直接回收对应 Zygote worker 进程或使用 OS
级 rlimit/容器限制。
