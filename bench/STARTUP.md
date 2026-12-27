# 简单程序启动速度对比（本机信息 + 读文件）

## 工作负载

每个实现做同样的事情：

1. 读取本机 OS 信息（统一映射为 `macos` / `linux`）；
2. 读取当前工作目录；
3. 读取并验证 PID（要求 `> 0`）；
4. 读取 `/etc/hosts` 全部内容（本机 379 字节）；
5. 输出三行并退出：

```text
macos
/Users/xinranwang/ZCodeProject/tinyjit/preview_1
379 35 49 35
```

第三行是文件长度以及首字节/中间字节/末字节，所有实现输出逐字节一致。

源码位于 `bench/startup_ports/`，驱动脚本为 `bench/startup_compare.py`。

## 测量协议

- 机器：Apple M1 Pro，macOS arm64；
- 每个冷启动目标先预热 2 次，再测量 30 次；
- 时间：Python `perf_counter` 包裹子进程执行（包含进程启动和 Python
  `subprocess` 开销；所有冷启动实现使用同一套驱动的开销）；
- `TinyJIT Zygote IPC`：Python 作为常驻客户端进程，通过 Unix domain socket
  直接发送请求帧、等待响应，不启动新的 `tj` 客户端进程，测量服务端
  `accept + fork + 子进程执行 + IPC` 的端到端延迟；
- `TinyJIT Zygote CLI`：每次执行 `tj --zygote-call ...`，包含客户端进程启动；
- `TinyJIT Zygote noop IPC`：同一路径调用空的 `noop_task()`，用于估计 fork+IPC
  固定开销；
- 父进程已在启动前完成应用预加载，不把服务启动时间计入单次任务。

## 结果（30 次）

| 实现 | 最好 (ms) | 中位数 (ms) | 平均 (ms) |
| --- | ---: | ---: | ---: |
| **TinyJIT Zygote IPC** | **0.433** | **0.519** | **0.528** |
| TinyJIT cold process | 3.673 | 4.170 | 4.165 |
| TinyJIT Zygote CLI | 4.529 | 5.050 | 5.311 |
| C (clang -O2) | 2.817 | 3.109 | 3.216 |
| C++ (clang++ -O2) | 2.833 | 3.206 | 3.225 |
| Rust (rustc -O) | 2.827 | 3.251 | 3.292 |
| Go | 3.566 | 4.072 | 4.078 |
| Java | 60.924 | 63.743 | 65.141 |
| Node.js | 37.546 | 38.650 | 38.795 |
| Bun | 18.846 | 20.474 | 20.482 |
| Deno | 25.499 | 26.952 | 27.210 |
| QuickJS | 4.184 | 4.844 | 4.899 |
| Python | 28.424 | 30.524 | 31.777 |
| TinyJIT Zygote noop IPC | 0.376 | 0.498 | 0.512 |

## 分析

1. **Zygote IPC 是当前最快的热路径**

   直接通过 Unix socket 调用预热父进程时，单次任务端到端中位数约
   **0.52 ms**，比冷启动 TinyJIT（4.17 ms）快约 **8x**，也比本机
   C/C++/Rust 冷进程（~3.1–3.3 ms）快约 **6x**。这部分优势来自：

   - 不再每次解析/编译源码；
   - VM、常量和模块已经物化；
   - 已加载的共享库/JIT 代码页/只读字节码通过 COW 复用；
   - 子进程只承担 fork、设置参数、读 `/etc/hosts`、输出和退出。

2. **固定开销主要是 fork + IPC**

   空任务 `noop_task` 的中位数约 **0.50 ms**，与读取文件的任务几乎相同。
   这说明在当前 page cache 命中条件下，读 `/etc/hosts`（379 B）和本机信息
   只占几十微秒量级，绝大部分时间花在 accept、fork、COW 页建立、进程退出
   和 socket 往返上。

3. **CLI 客户端模式不能体现 Zygote 启动优势**

   `tj --zygote-call ...` 每次仍要启动一个新的 `tj` 客户端进程，因此中位数
   约 **5.05 ms**，甚至略高于冷启动 TinyJIT（4.17 ms）。如果要获得 Zygote
   的亚毫秒延迟，agent supervisor/宿主应保持常驻客户端连接（如 benchmark 中
   的 Python IPC 路径），而不是每个任务重新执行一次 `tj` CLI。完整 IPC
   客户端实现与协议见 `docs/ZYGOTE_IPC.md`。

   如果 agent 只能通过 shell 每次执行一个命令，请使用独立的极薄客户端
   `tinyjit-ipc-cli`（不链接 VM/compiler，约 34 KB）；在当前机器 100 次
   交错测试中它把中位延迟从 `tj --zygote-call` 的 **4.766 ms** 降到
   **4.081 ms**（约省 0.68 ms），但仍高于常驻宿主直连约 0.59 ms。详见
   [bench/IPC_CLI.md](IPC_CLI.md)。

4. **冷进程对比**

   - TinyJIT 冷启动约 **3.7 ms 最好 / 4.2 ms 中位数**，与 C++/Rust/Go/C 接近；
   - QuickJS 约 4.2 ms 最好，与 TinyJIT 同量级；
   - Node.js / Bun / Deno / Python 约 19–38 ms，主要成本是运行时启动；
   - Java 约 61 ms。

   注意冷进程测量包含 Python `subprocess` 创建子进程的固定成本，适合在同一
   驱动下互相对比；Zygote IPC 不启动新 OS 进程，因此两种方法的绝对值不能简单
   当作“完全同口径”的差值。

## 复现

```sh
make
python3 bench/startup_compare.py --runs 30
```

服务端应用是 `bench/startup_ports/startup_zygote.tj`，普通 TinyJIT 程序是
`bench/startup_ports/startup.tj`。
