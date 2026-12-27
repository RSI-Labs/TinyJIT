# TinyJIT Advantage Benchmark — Memory & CPU 一对一对比

![TinyJIT Advantage Benchmark](TINYJIT_ADVANTAGE.png)

> 这个 benchmark 用**同一个完整流程**把 TinyJIT 与另外 9 种实现逐一对比
> **总 CPU** 与 **总内存**。结果：
>
> - **Total CPU：TinyJIT 0.942 s，10 个实现中第 1**
>   （比第 2 名 LuaJIT 少 33.8%，比 Go 少 99.4%）
> - **Total process memory：TinyJIT 123.19 MiB，10 个实现中第 1**
>   （比第 2 名 LuaJIT 少 44.8%，比 Python 少 98.7%）
> - **Peak concurrent memory：98.06 MiB，第 2**（LuaJIT 46.88 MiB 更低）
> - **Wall time：0.340 s，第 2**（LuaJIT 0.236 s 更快）
> - **编译型语言（C / Zig / Rust / Go）**：另见下方“仅运行 vs 编译+运行”拆分
>   图表与数据；它们仅运行（已有 binary）时 CPU/内存低于 TinyJIT 全流程，
>   但加上编译后全流程 CPU/内存比 TinyJIT 高 19.2–173.8x / 17.7–60.2x。
>
> 全场景单图汇总见：[BENCHMARK_ALL_SCENARIOS.md](BENCHMARK_ALL_SCENARIOS.md) /
> [`BENCHMARK_ALL_SCENARIOS.png`](BENCHMARK_ALL_SCENARIOS.png)。

## 1. Benchmark 定义

底层 benchmark 是 `bench/kmp5000_flow.py` 的
**KMP-5000 whole-flow same-function**：

- 每个语言加载完整 **5000 个不同名字 KMP 函数**的 package
  （`kmp_000` … `kmp_4999`）；
- **30 个并发 client** 使用不同的 text/pattern 输入，但都调用同一个
  `kmp_000`；每个 client 执行 166/167 次，合计 5000 次调用；
- 测量从 package 构建/加载、编译/链接、运行到全部 client 结束的**整个流程**：
  - **C / Rust / Go / Zig**：先构建 5000 函数 package 库，再并行编译/链接
    30 个不同 task binary 并运行；编译/链接 CPU 与编译器 RSS 全部计入；
  - **Bun / Node.js / Lua 5.4 / LuaJIT / Python**：30 个进程各自从源码加载
    完整 package 并运行（Python 不用 `.pyc`、Lua 不用 `luac`、LuaJIT 不用
    `luajit -b` 预编译 bytecode）；
  - **TinyJIT**：`--cache-socket` + 全优化模式：daemon 把 package 编成
    **3,511,280 B** `ModuleArtifact`，30 个 client 通过共享 fd/mmap 读取；
    Scheme C 共享 JIT native code（`kmp_000` 等 4 entries，共
    **50,504 B**，`jit_hits=87, jit_misses=4, jit_puts=4`，无 eviction）
    与共享 `STPK` stub pack；并发 miss 由 singleflight 合并为一次编译。

这是一个**偏 TinyJIT 目标场景**的 benchmark：大型共享 package + 许多隔离的
短任务 + 内存受限的 agent/runtime。选择它是因为它能同时公平地测量所有语言的
“完整流程 CPU” 与 “完整流程内存”；不是纯单进程计算题的排名（见第 5 节）。

配置：`--functions 5000 --runtimes 30 --per-runtime 167 --repeats 1
--text-len 4096 --workload same-function`。

环境：Apple M1 Pro（10 核，32 GB），macOS 26.5 arm64，2026-12-26 最新实测。
数据来源：
[`kmp5000_flow_same_function.json`](results/kmp5000_flow_same_function.json)
与
[`kmp5000_flow_same_function_tinyjit.json`](results/kmp5000_flow_same_function_tinyjit.json)；
合并结果见
[`kmp5000_flow_same_function_all.md`](results/kmp5000_flow_same_function_all.md)。

### 1.1 编译型语言：仅运行 vs 编译+运行（C / Zig / Rust / Go）

![C/Zig/Rust/Go run-only vs compile+run](TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png)

为回答“C/Zig/Go/Rust 仅运行与编译+运行分别是什么水平”，`bench/kmp5000_flow.py`
新增了**纯运行阶段**（30 个已编译 task binary 并发执行，无编译器进程活跃），
并在 2026-12-26 重新运行了这 4 种语言（`results/kmp5000_flow_c_zig_go_rust_compile_vs_run.json`）：

- **Run only**：30 个已构建的 task binary 并发运行；CPU 为 30 个运行进程
  user+sys 总和，内存为 30 个运行进程 peak RSS 之和（MiB）；
- **Compile + run**：完整流程 = 一次 5000 函数 package 构建 + 30 个 task
  compile/link + run；内存为所有编译/运行进程 peak RSS 之和；
- **TinyJIT reference**：完整流程（共享 3.51 MB artifact + 共享 JIT code +
  30 个 client）= **0.942 s CPU / 123.19 MiB total memory / 98.06 MiB peak
  concurrent memory**。

| 语言 | Run-only CPU (s) | Compile+run CPU (s) | Compile+run / Run-only CPU | Run-only total memory (MiB) | Compile+run total memory (MiB) | Compile+run / Run-only memory | TinyJIT 全流程相对该语言 Compile+run 的优势（CPU / 内存） |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| C (clang -O3) | 0.122 | 18.056 | **148.1x** | 40.30 | 2,178.36 | **54.1x** | **19.17x / 17.68x** |
| Zig 0.15.2 | 0.117 | 27.647 | **235.5x** | 41.92 | 4,898.91 | **116.9x** | **29.36x / 39.77x** |
| Rust (rustc -O) | 0.122 | 50.247 | **411.1x** | 45.28 | 4,972.69 | **109.8x** | **53.36x / 40.37x** |
| Go 1.22.4 | 0.163 | 163.636 | **1001.5x** | 107.11 | 7,412.56 | **69.2x** | **173.78x / 60.17x** |

读图要点：

- **仅运行时**：C/Zig/Rust/Go 的 30 个 task 合计 CPU 仅 **0.117–0.163 s**、
  总内存 **40.30–107.11 MiB**，比 TinyJIT 全流程（含 daemon 编译）的
  0.942 s / 123.19 MiB 分别低约 **5.8–8.0x CPU** 与 **1.15–3.06x 内存**；
  原生 AOT binary 的纯运行性能当然更强。
- **编译 + 运行时**：编译成本占绝对主导，C/Zig/Rust/Go 的 CPU 较仅运行
  膨胀 **148–1002x**，总内存膨胀 **54–117x**；整个全流程的 CPU/总内存
  比 TinyJIT 高 **19.2–173.8x / 17.7–60.2x**。
- 编译 + 运行的峰值并发内存也远高于 TinyJIT 的 98.06 MiB：C 939.28、
  Zig 2,950.67、Rust 4,658.11、Go 6,944.34 MiB；TinyJIT 的 daemon 编译峰值
  仅 53.92 MiB（含 fork 编译器子进程，idle 后约 1.5 MiB）。
- 详细逐项拆分（package build / 30 task compile / compile RSS / run-only /
  compile+run）见
  [`results/tinyjit_advantage_compile_vs_run.md`](results/tinyjit_advantage_compile_vs_run.md)
  与 [`results/kmp5000_flow_c_zig_go_rust_compile_vs_run.md`](results/kmp5000_flow_c_zig_go_rust_compile_vs_run.md)。

> 口径说明：本小节的 C/Zig/Rust/Go 数值来自上述带纯 run-only 阶段的独立
> breakdown 重跑，与第 2 节 all-language 基线轮存在约 1–5% 的正常轮次波动；
> TinyJIT 参考值仍来自全优化共享模式轮次。

## 2. 一对一 Memory & CPU 对比

`CPU advantage` = 对手 total CPU / TinyJIT total CPU（>1 表示 TinyJIT 更省
CPU）；`Memory advantage` = 对手 total memory / TinyJIT total memory（>1 表示
TinyJIT 更省内存）。按对手内存劣势从大到小排列：

| 对手 | 对手 Total CPU (s) | **TinyJIT CPU 优势** | 对手 Total memory (MiB) | **TinyJIT 内存优势** | 对手 Peak conc. memory (MiB) | TinyJIT peak 比值 | 对手 Wall (s) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Python 3.12 (source) | 36.141 | **38.38x** | 9,255.56 | **75.13x** | 8,836.42 | 90.11x | 6.742 |
| Go 1.22.4 | 163.808 | **173.96x** | 7,268.33 | **59.00x** | 6,891.61 | 70.28x | 28.672 |
| Zig 0.15.2 | 27.432 | **29.13x** | 5,373.52 | **43.62x** | 2,996.91 | 30.56x | 25.952 |
| Rust (rustc -O) | 50.861 | **54.01x** | 4,951.25 | **40.19x** | 4,200.27 | 42.83x | 49.008 |
| C (clang -O3) | 18.826 | **19.99x** | 2,167.56 | **17.60x** | 1,232.84 | 12.57x | 21.500 |
| Node.js 24.8.0 | 3.071 | **3.26x** | 1,845.25 | **14.98x** | 1,581.56 | 16.13x | 0.411 |
| Bun 1.1.21 | 2.321 | **2.46x** | 1,309.89 | **10.63x** | 999.88 | 10.20x | 0.423 |
| Lua 5.4.6 (source) | 2.973 | **3.16x** | 290.91 | **2.36x** | 189.16 | 1.93x | 0.385 |
| LuaJIT 2.1 (source) | 1.422 | **1.51x** | 223.28 | **1.81x** | 46.88 | **0.48x** | 0.236 |
| **TinyJIT shared cache+JIT** | **0.942** | **1.00x（第 1）** | **123.19** | **1.00x（第 1）** | **98.06** | 1.00x（第 2） | 0.340 |

### 排名表（总 CPU 升序）

| 排名 | 实现 | Total CPU (s) | Total memory (MiB) | Peak conc. memory (MiB) | Wall (s) |
| ---: | --- | ---: | ---: | ---: | ---: |
| 1 | **TinyJIT shared cache+JIT** | **0.942** | **123.19** | 98.06 | 0.340 |
| 2 | LuaJIT 2.1 (source) | 1.422 | 223.28 | 46.88 | 0.236 |
| 3 | Bun 1.1.21 | 2.321 | 1,309.89 | 999.88 | 0.423 |
| 4 | Lua 5.4.6 (source) | 2.973 | 290.91 | 189.16 | 0.385 |
| 5 | Node.js 24.8.0 | 3.071 | 1,845.25 | 1,581.56 | 0.411 |
| 6 | C (clang -O3) | 18.826 | 2,167.56 | 1,232.84 | 21.500 |
| 7 | Zig 0.15.2 | 27.432 | 5,373.52 | 2,996.91 | 25.952 |
| 8 | Python 3.12 (source) | 36.141 | 9,255.56 | 8,836.42 | 6.742 |
| 9 | Rust (rustc -O) | 50.861 | 4,951.25 | 4,200.27 | 49.008 |
| 10 | Go 1.22.4 | 163.808 | 7,268.33 | 6,891.61 | 28.672 |

## 3. TinyJIT 的优势从哪里来

1. **总 CPU 更低：编译成本被 30 个 client 共享**
   - daemon 只编译一次 5000 函数 package；30 个 client 中 1 miss + 29 hit，
     `compiles=1`；每个 client 不再重复解析/编译 3.5 MB 级 package。
   - Scheme C 共享 JIT native code：`kmp_000` 等函数的 ARM64 代码以及 cold/
     numeric stub pack 通过 `MAP_SHARED` 只读可执行页复用；JIT cache 仅
     50,504 B，95.6% 命中（87 hits / 91 requests）。cache 命中时 client
     本地 JIT arena 为 0 B，只剩 mmap 共享页。
   - 反观 C/Rust/Zig/Go：纯 run-only 阶段其实极快（30 个 task 合计 CPU 仅
     0.117–0.163 s），但整个流程必须先把 5000 函数 package + 30 个 task
     编译/链接出来，编译 CPU 占整个 flow 的 **99.07%–99.85%**
     （见 `results/kmp5000_flow_c_zig_go_rust_compile_vs_run.md`）。
   - LuaJIT 从源码加载 5000 函数只需 1.422 s CPU，已经非常强，但仍比
     TinyJIT shared 的 0.942 s 多 51%；Bun/Node/Lua 5.4 为 2.3–3.1 s，
     Python 为 36.1 s。

2. **总进程内存更低：大 package 在内存里只有一份**
   - TinyJIT 30 个 client 共享同一份 3.51 MB `ModuleArtifact`（共享 fd +
     mmap），而不是 30 份展开后的 bytecode/常量/函数元数据；本 flow 中平均
     每 task 分摊内存仅 **4.11 MiB**；在另一轮 5000 函数各执行一次的
     exact-partition benchmark 中，client 单进程中位 RSS 约 **9.75 MiB**。
   - `totalMem` 是全部进程 `ru_maxrss` 求和：TinyJIT 为 **123.19 MiB**，
     LuaJIT 为 223.28 MiB、Lua 5.4 为 290.91 MiB、Bun/Node 为 1.3–1.8 GiB、
     C/Rust/Zig/Go 为 2,168–7,268 MiB、Python 为 9,256 MiB。
   - TinyJIT 的 daemon RSS 峰值 **53.92 MiB** 包含 fork 出来的编译器子进程；
     编译结束后常驻 idle daemon RSS 约 **1.5 MiB**（编译子进程退出后释放）。
   - 共享页在多进程 `ru_maxrss` 求和时会重复计数，所以 123.19 MiB 也是上界；
     实际独占物理内存更低，而且所有语言都采用同一保守口径。

3. **TinyJIT 的诚实边界**
   - **Peak concurrent memory** TinyJIT 98.06 MiB 排第 2，LuaJIT 46.88 MiB
     更低（约 0.48x）；原因是 TinyJIT daemon 在流程早期做 5000 函数冷编译，
     瞬时驻留较高，而 LuaJIT 每个进程只保留很小的 trace/原型。
   - **Wall time** TinyJIT 0.340 s 排第 2，LuaJIT 0.236 s 更快；差距主要来自
     daemon 首次把 5000 函数 package 编译成 artifact 的冷启动时间，之后
     client 启动和运行很快。若只比较“包已缓存后的热任务”，TinyJIT 的延迟和
     内存优势会更明显（见 `KMP5000_FLOW.md` 与 `STARTUP.md`）。

## 4. 复现

底层 benchmark（数据文件已保存在 `bench/results/`）：

```sh
cd preview_1
make -j4

# 9 个基线语言（C/Rust/Go/Zig/Bun/Node/Lua/LuaJIT/Python）
python3 bench/kmp5000_flow.py \
  --functions 5000 --runtimes 30 --per-runtime 167 \
  --repeats 1 --text-len 4096 --workload same-function \
  --languages c,rust,go,bun,node,lua,luajit,python,zig \
  --json-out bench/results/kmp5000_flow_same_function.json

# TinyJIT 全优化共享模式
python3 bench/kmp5000_flow.py \
  --functions 5000 --runtimes 30 --per-runtime 167 \
  --repeats 1 --text-len 4096 --workload same-function \
  --languages tinyjit-cache \
  --json-out bench/results/kmp5000_flow_same_function_tinyjit.json

# C/Zig/Rust/Go 的 compile-vs-run 拆分（含纯 run-only 阶段）
python3 bench/kmp5000_flow.py \
  --functions 5000 --runtimes 30 --per-runtime 167 \
  --repeats 1 --text-len 4096 --workload same-function \
  --languages c,zig,go,rust \
  --json-out bench/results/kmp5000_flow_c_zig_go_rust_compile_vs_run.json

# 生成一对一对比表、CSV/JSON 与两张图
python3 bench/tinyjit_advantage.py
```

输出文件：

- [`bench/TINYJIT_ADVANTAGE.png`](TINYJIT_ADVANTAGE.png) /
  [`TINYJIT_ADVANTAGE.svg`](TINYJIT_ADVANTAGE.svg) — 三联图：
  Total CPU、Total memory、以及每种语言逐一对比的 CPU/Memory 优势倍数；
- [`bench/TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png`](TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png) /
  [`TINYJIT_ADVANTAGE_COMPILE_VS_RUN.svg`](TINYJIT_ADVANTAGE_COMPILE_VS_RUN.svg) —
  C/Zig/Rust/Go 的 run-only vs compile+run CPU/Memory 对比图；
- [`bench/results/tinyjit_advantage_kmp5000_flow.md`](results/tinyjit_advantage_kmp5000_flow.md)、
  `.csv`、`.json` — 可机读的完整数据与排名；
- [`bench/results/tinyjit_advantage_compile_vs_run.md`](results/tinyjit_advantage_compile_vs_run.md)、
  `.csv`、`.json` — C/Zig/Rust/Go run-only vs compile+run 详细数据。

## 5. 适用范围（不要外推成“所有 workload 都第一”）

本 benchmark 证明的是：在**大型共享 package + 30 并发隔离任务 + 完整流程
（含构建/编译）**这一 TinyJIT 目标场景下，TinyJIT 的共享缓存 + Zygote/
daemon 架构使它在 **总 CPU** 和 **总进程内存** 上都是 10 种实现中的第 1。

在纯单进程计算题（如 NSieve、Matrix、Mandelbrot）上，AOT 的 C/C++/Rust
仍可能比 TinyJIT 快 2–20x，这是通用 JIT VM 的取舍；TinyJIT 的整体定位是
“极低内存、极低启动/共享开销的 agent 胶水语言运行时”，而不是替代 C++/Rust
做单进程数值内核。各 workload 的完整对比见
[`BENCHMARK_SUMMARY_ALL.md`](BENCHMARK_SUMMARY_ALL.md)。
