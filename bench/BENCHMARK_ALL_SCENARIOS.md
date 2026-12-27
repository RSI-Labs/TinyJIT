# TinyJIT 全场景 Benchmark 汇总

![TinyJIT All-Scenario Benchmark Summary](BENCHMARK_ALL_SCENARIOS.png)

> 一张图汇总本会话中做过的全部 benchmark，用 TinyJIT 的数据和所有场景逐一对比。
> 测试机：Apple M1 Pro（10 核，32 GB），macOS 26.5 arm64；数据时间：
> 2026-12-24 – 26（不同场景来自各自的最新轮次，**不是同一次运行**）。
> 高清原图：[BENCHMARK_ALL_SCENARIOS.png](BENCHMARK_ALL_SCENARIOS.png) /
> [SVG](BENCHMARK_ALL_SCENARIOS.svg)。

## 一页结论

- **内存优势**：TinyJIT 在 10 个经典/应用场景对比卡中，有 **4 个场景峰值 RSS
  最低**（BinaryTrees raw 18、JSON SerDe sample 5000、JSON SerDe canada 15、
  HTTP Server 3000），其余多数也在最低的 1.1–1.5x 范围内；在 KMP-5000
  whole-flow 中，TinyJIT 的**总进程内存 123.19 MiB 为 10 种语言最低**。
- **KMP-5000 whole-flow 双第一**：TinyJIT 共享缓存 + 共享 JIT native code
  模式在 10 种语言中 **Total CPU 第 1（0.942 s）**、**总内存第 1
  （123.19 MiB）**；对比 LuaJIT 少 33.8% CPU / 44.8% 内存，对比 C 少 95.0%
  CPU / 94.3% 内存，对比 Python 少 97.4% CPU / 98.7% 内存。
- **启动与 Agent I/O**：Zygote IPC 读本机信息 + `/etc/hosts` 中位
  **0.519 ms**（冷启动 TinyJIT 4.170 ms、C 3.109 ms、Node 38.650 ms）；
  temp 100 次随机数文件读写中位 **8.664 ms**（C++ 13.206、Rust 12.156、
  Bun 27.421、Python 43.725、Node 49.659 ms），常驻父进程 RSS 仅
  **1.61 MiB**。
- **JIT 自身收益**：相对解释器，BinaryTrees raw 12.1x、NSieve 4.39x、
  Mandelbrot 85.2x、MerkleTrees 2.11x、Matrix 4.85x；Mandelbrot 同时把
  堆分配从 1.95 亿次降到 6,016 次、GC 从 184,719 次降到 6 次。
- **编译 vs 运行**：C/Zig/Rust/Go 的 30 个已编译 binary 仅运行时 CPU 只要
  0.117–0.163 s、总内存 40.30–107.11 MiB（纯运行原生更快）；但完整
  compile+run 全流程 CPU 膨胀到 **18.056–163.636 s**、总内存
  **2,178–7,413 MiB**，TinyJIT whole-flow 比它们少 **19.2–173.8x CPU** /
  **17.7–60.2x 总内存**。
- **诚实边界**：C/C++/Rust/Zig 等 AOT 语言在纯单进程计算上仍常比 TinyJIT
  快 1.2–20x，部分位压缩/低开销布局也更省内存（如 C++ `vector<bool>`）；
TinyJIT 的最强场景是**极低内存、极低启动/共享开销、多隔离任务的 agent
  胶水运行时与大型共享 package**。

## 经典 / 应用场景一览（TinyJIT vs 当场景最优对手）

完整卡片见图片 Section 01；每张卡的时间与内存分别与“该场景最快时间”和
“最低峰值 RSS 的对手”比较。数值沿用源报告精度（MB/MiB 统一按
`1 MiB = 1,048,576 B` 记）。

| 场景 | 输入 / 模式 | TinyJIT 时间 | 最快对手时间 | TinyJIT 峰值 RSS | 最低对手 RSS |
| --- | --- | ---: | ---: | ---: | ---: |
| BinaryTrees | depth 18 · raw_ptr JIT | 1.57 s | Bun 0.57 s | **10.39 MiB（#1）** | C++ 17.45 MiB |
| NSieve | 12 · byte_array | 2.59 s | C 0.288 s | 40.90 MiB | C++ bitset 7.50 MiB |
| Mandelbrot | 5000 · f64 loop JIT | 3.10 s | C 1.44 s | 5.40 MiB | C 4.40 MiB |
| MerkleTrees | 17 · 4-field objects | 2.92 s | Java 0.34 s | 30.90 MiB | Rust 27.00 MiB |
| Matrix add × mul | N=512 · flat arrays | 1.85 s | C++/Rust 0.09 s | 7.90 MiB | C++ 5.60 MiB |
| JSON SerDe sample | sample 5000 | **40 ms（#1）** | Bun 60 ms | **9.40 MiB（#1）** | Go 19.60 MiB |
| JSON SerDe canada | canada 15 · 2.1 MB | 660 ms | Bun 330 ms | **77.60 MiB（#1）** | Go 111.60 MiB |
| LRU | 1000 3000000 · direct-index | 1.17 s | Rust 0.15 s | 1.70 MiB | C++ 1.52 MiB |
| K-Nucleotide | 2500000_in · 25 MB | 1.69 s | Rust 0.20 s | 50.19 MiB | Rust 24.44 MiB |
| HTTP Server | 3000 requests | 100 ms | Rust 80 ms | **1.90 MiB（#1）** | C++ Boost 10.20 MiB |

> NBody 1000：仓库仅有 TinyJIT-only 记录（JIT 30 ms / 2.7 MB；无多语言对比
> 表），未在卡片中与对手比较，记录于图片页脚。

## 并发 / 共享缓存 / 全流程

### KMP-5000 whole-flow（10 语言，最新实测）

5000 个不同名字 KMP 函数全部加载，30 个并发 client 各执行 166/167 次
`kmp_000`（共 5000 次调用）；C/Rust/Go/Zig 计入 package 构建 + 30 个 task
compile/link；Python/Lua/LuaJIT/Bun/Node 从源码加载完整 package（无
`.pyc`/`luac`/`luajit -b`）。完整表格见
[kmp5000_flow_same_function_all.md](results/kmp5000_flow_same_function_all.md)：

| 实现 | Total CPU (s) | Total memory (MiB) | Peak conc. memory (MiB) | Wall (s) |
| --- | ---: | ---: | ---: | ---: |
| **TinyJIT shared cache+JIT** | **0.942** | **123.19** | 98.06 | 0.340 |
| LuaJIT 2.1 (source) | 1.422 | 223.28 | 46.88 | 0.236 |
| Bun 1.1.21 | 2.321 | 1,309.89 | 999.88 | 0.423 |
| Lua 5.4.6 (source) | 2.973 | 290.91 | 189.16 | 0.385 |
| Node.js 24.8.0 | 3.071 | 1,845.25 | 1,581.56 | 0.411 |
| C (clang -O3) | 18.826 | 2,167.56 | 1,232.84 | 21.500 |
| Zig 0.15.2 | 27.432 | 5,373.52 | 2,996.91 | 25.952 |
| Python 3.12 (source) | 36.141 | 9,255.56 | 8,836.42 | 6.742 |
| Rust (rustc -O) | 50.861 | 4,951.25 | 4,200.27 | 49.008 |
| Go 1.22.4 | 163.808 | 7,268.33 | 6,891.61 | 28.672 |

### KMP 各代共享缓存收益（TinyJIT shared vs standalone）

| 版本 | 总 CPU 变化 | 内存变化 | 说明 |
| --- | ---: | ---: | --- |
| KMP-100（小 package） | −2.5% | sum RSS −7.6% | artifact 4,768 B；小包收益有限 |
| KMP-500（500 函数） | −29.7% | sum RSS −70.2%，client median −70.8% | artifact 369,216 B，`jit_funcs=6/503` |
| KMP-5000 exact-partition | −78.4% | sum RSS −85.2%，median −88.4% | artifact 3,686,336 B，每 runtime 只 JIT 167/5003 函数 |
| KMP-5000 whole-flow | −87.4% | total memory −93.3%，peak concurrent −94.6% | 3,511,280 B artifact + 50,504 B 共享 JIT native code（87 hits / 4 misses） |

### C / Zig / Rust / Go：run-only vs compile+run（2026-12-26 重跑）

| 语言 | Run-only CPU (s) | Compile+run CPU (s) | Compile+run / run-only CPU | Run-only total mem (MiB) | Compile+run total mem (MiB) | Compile+run / run-only mem |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| C (clang -O3) | 0.122 | 18.056 | 148.1x | 40.30 | 2,178.36 | 54.1x |
| Zig 0.15.2 | 0.117 | 27.647 | 235.5x | 41.92 | 4,898.91 | 116.9x |
| Rust (rustc -O) | 0.122 | 50.247 | 411.1x | 45.28 | 4,972.69 | 109.8x |
| Go 1.22.4 | 0.163 | 163.636 | 1001.5x | 107.11 | 7,412.56 | 69.2x |

完整拆分与解释见 [TINYJIT_ADVANTAGE.md](TINYJIT_ADVANTAGE.md) 与
[tinyjit_advantage_compile_vs_run.md](results/tinyjit_advantage_compile_vs_run.md)。

## 启动 / IPC / Agent I/O

- **简单启动任务**（读本机信息 + `/etc/hosts`，30 次中位）：TinyJIT Zygote
  IPC **0.519 ms**；冷 TinyJIT 4.170 ms；C 3.109 ms；C++ 3.206；Rust 3.251；
  Go 4.072；QuickJS 4.844；Bun 20.474；Python 30.524；Node 38.650；
  Java 63.743 ms。见 [STARTUP.md](STARTUP.md)。
- **`tinyjit-ipc-cli`**（34,240 B）：shell 路径中位 **4.081 ms**，比
  `tj --zygote-call` 的 4.766 ms 快约 14%；常驻宿主直连 IPC 为 0.591 ms。
  见 [IPC_CLI.md](IPC_CLI.md)。
- **temp 100 次随机数文件写读**（25 次中位）：TinyJIT IPC **8.664 ms**；
  Rust 12.156；Go 12.874；C++ 13.206；QuickJS 13.132；Bun 27.421；
  Python 43.725；Node 49.659 ms；常驻父进程 RSS **1.61 MiB**（C++ 1.42、
  Rust 1.56、QuickJS 2.14、Python 15.67、Bun 26.84、Node 42.89）。见
  [temp/RESULTS.md](../temp/RESULTS.md)。

## 指标口径与限制（必读）

1. **不是一次同时运行**：不同场景来自 2026-12-24 至 26 之间各自的轮次；
   同一语言在不同轮次的结果存在 1–5% 的正常波动（例如 KMP-5000 whole-flow
   0.338 vs 0.340 s）。跨场景只作相对量级参考，不能把不同场景的秒数互相
   加减。
2. **不同场景的“Time/Memory”定义不同**：经典卡片使用 wall time（最快）与
   峰值 RSS（最多进程）；KMP whole-flow 使用 CPU total（user+sys，含编译器/
   daemon）与 per-process peak RSS 总和（共享页按进程重复计数，是上界）；
   startup/temp 使用端到端中位延迟；KMP 的 peak conc. memory 是每 5 ms
   采样的活跃进程 RSS 总和峰值。
3. **算法/实现差异**：LRU TinyJIT 使用直接索引数组+双向链表（非通用哈希
   表）；BinaryTrees raw 使用非 GC arena；HTTP Server 并发窗口 128（其他语言
   常一次挂起全部请求）；JSON SerDe 依赖 C runtime builtin（`canada 15`
   低于 JIT 阈值不生成 native code）；Matrix 是自包含题目；PLB 网站 2025-08-01
   数据在 AMD EPYC 上、不并入本机对比。
4. **TinyJIT 不是所有指标都第一**：KMP-5000 whole-flow 的 peak concurrent
   memory（98.06 vs LuaJIT 46.88 MiB）和 wall time（0.340 vs 0.236 s）为
   第 2；经典场景中 C/C++/Rust/Zig 的纯计算时间与部分内存布局也常优于
   TinyJIT。本汇总展示的是实际测得的组合结果，不外推成“所有 workload 第一”。

## 复现与源文件

```sh
cd preview_1

# 重新生成这一张全场景汇总图
python3 bench/benchmark_all_scenarios.py

# 生成细粒度一对一图与 run-only vs compile+run 数据/图
python3 bench/tinyjit_advantage.py
```

- 本汇总图：[BENCHMARK_ALL_SCENARIOS.png](BENCHMARK_ALL_SCENARIOS.png) /
  [SVG](BENCHMARK_ALL_SCENARIOS.svg)
- 全量文字与完整表格：[BENCHMARK_SUMMARY_ALL.md](BENCHMARK_SUMMARY_ALL.md)
- 一对一 CPU/内存优势： [TINYJIT_ADVANTAGE.md](TINYJIT_ADVANTAGE.md)
- 原始数据索引：[bench/results/README.md](results/README.md)
- 各单项报告：`BINARYTREES.md`、`NSIEVE.md`、`MANDELBROT.md`、
  `MERKLETREES.md`、`MATRIX.md`、`JSON_SERDE.md`、`LRU.md`、
  `KNUCLEOTIDE.md`、`HTTP_SERVER.md`、`KMP.md`、`KMP500.md`、`KMP5000.md`、
  `KMP5000_FLOW.md`、`STARTUP.md`、`IPC_CLI.md`、`DKVILO_COMPARE.md`，
  以及 `temp/RESULTS.md`。
