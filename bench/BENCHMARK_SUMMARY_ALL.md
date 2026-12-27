# TinyJIT / preview_1 — 全 Benchmark 汇总

> 本文件汇总本长会话中 `preview_1` 做过的全部 benchmark 与对比实验。
> 数据截至 **2026-12-26**；最新一次重跑是 KMP-5000 whole-flow（见
> `bench/results/`）。
>
> 测试机：Apple M1 Pro（10 核，32 GB），macOS 26.5 (25F71)，arm64。
> 工具链：Apple clang 17.0.0、rustc 1.101.0-nightly、Go 1.22.4、Zig 0.15.2、
> Bun 1.1.21、Node.js v24.8.0、Lua 5.4.6、LuaJIT 2.1.1795877850、
> Python 3.12.6、QuickJS 2026-06-04、Java 20、.NET 8。
>
> 单位：时间用 `s` / `ms`；内存统一写 **MiB**（`1 MiB = 1,048,576 B`），
> 数值沿用源报告的舍入结果。`MB` 与 `MiB` 在各原始报告中偶尔混写，跨表
> 1–2% 的舍入差异不影响结论。唯一例外是 NBody 脚本直接按 `1e6 B` 输出
> “MB”（见第 11 节）。

![BinaryTrees peak RSS comparison](BENCHMARK_MEMORY_SUMMARY.png)

> 单张图汇总全部场景：见 [BENCHMARK_ALL_SCENARIOS.md](BENCHMARK_ALL_SCENARIOS.md)
> 与 [`BENCHMARK_ALL_SCENARIOS.png`](BENCHMARK_ALL_SCENARIOS.png)。
> 想要直接看 TinyJIT 在 **CPU 与内存** 上的一对一优势对比，见
> [TINYJIT_ADVANTAGE.md](TINYJIT_ADVANTAGE.md)（图：
> [`TINYJIT_ADVANTAGE.png`](TINYJIT_ADVANTAGE.png)；C/Zig/Rust/Go
> 仅运行 vs 编译+运行拆分图：
> [`TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png`](TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png)）。

## 0. 一页结论

1. **内存**：在全部已测 benchmark 中，TinyJIT 的峰值 RSS 都处在最低一档：
   BinaryTrees raw 输入 18 为 **10.39 MiB**（QuickJS 230.52、Node 437.31、
   Bun 151.66）；JSON SerDe `canada 15` 为 **77.6 MiB**（全部对比语言最低）；
   HTTP Server 输入 3000 为 **1.9 MiB**（Rust 79.3、Go 146.0、Node 317.5）；
   KMP-5000 whole-flow 总进程内存为 **123.19 MiB**（全部实现最低）。
2. **速度**：TinyJIT 在大输入/真实负载上明显快于 CPython / Ruby / Lua 5.4 /
   QuickJS；对 C / C++ / Rust / Go / Zig 等 AOT 语言，纯计算任务通常慢
   1.5–20x，但在 **BinaryTrees raw** 上已比同轮 C++ 快 1.20–1.22x、比 Rust
   快 1.12–1.13x，在 **HTTP Server** 和 **JSON SerDe** 上处于同一量级；
   KMP-5000 whole-flow 里 TinyJIT **总 CPU 第一（0.942 s）**，比 LuaJIT
   （1.422 s）低约 34%。
3. **JIT 收益**：相对自身解释器，JIT 通常带来 2.0–4.9x 提速；Mandelbrot 通过
   guarded f64 loop promotion 达到 **85.2x**（11.57 s → 135.8 ms），同时把
   堆分配从 1.95 亿次降到 6,016 次、GC 从 184,719 次降到 6 次。
4. **共享缓存**：KMP-5000 whole-flow 中 30 个 client 共享 3,511,280 B
   `ModuleArtifact` + 50,504 B 共享 JIT native code（`jit_hits=87`,
   `jit_misses=4`, `jit_puts=4`, 无 eviction）；相对 standalone：
   wall **-64.7%**、总 CPU **-87.4%**、并发峰值内存 **-94.6%**、总进程内存
   **-93.3%**。Phase A/B 优化把同一 workload 从 0.641 s / 2.635 s CPU /
   254.4 MiB peak / 267.8 MiB total 降到 0.338 s / 0.955 s / 97.9 MiB /
   123.4 MiB。
5. **编译 vs 运行**：KMP-5000 全流程里 C/Zig/Go/Rust 的主要成本是编译：
   整个流程 CPU 中 **99.07%–99.85%** 花在 package 构建 + 30 个 task 的
   compile/link，30 个 task 的纯 run-only CPU 只有 **0.117–0.163 s**。这也是
   TinyJIT shared cache 能在 whole-flow 总 CPU 上超过编译语言的原因。
6. **启动 / IPC**：Zygote IPC 读本机信息 + `/etc/hosts` 的中位延迟
   **0.519 ms**，比冷启动 TinyJIT（4.170 ms）快约 8x、比 C/C++/Rust 冷进程
   （约 3.1–3.3 ms）快约 6x；常驻宿主直连 IPC 的空任务约 0.591 ms。
   `tinyjit-ipc-cli`（34,240 B）把 shell 路径从 4.766 ms 降到 4.081 ms。
   在带 **100 次随机数文件写读**的 `temp` 综合任务中，Zygote IPC 中位
   **8.664 ms**，快于 C++（13.206）、Rust（12.156）、Go（12.874）、
   QuickJS（13.132）、Bun（27.421）、Python（43.725）、Node（49.659 ms）；
   常驻父进程 RSS 仅 **1.61 MiB**，冷 TinyJIT 参考 **1.92 MiB**。
7. **LuaJIT**：LuaJIT 仍是内存/启动/小负载上的强力对手；它在 KMP-5000
   whole-flow 的 wall（0.236 s）和 peak concurrent memory（46.88 MiB）上
   快于/低于 TinyJIT，但在总 CPU（1.422 vs 0.942 s）和总进程内存
   （223.28 vs 123.19 MiB）上落后。

---

## 1. 总览：所有 benchmark 速查

### 1.1 经典单程序 benchmark

“TinyJIT 结果”为对应轮次里 TinyJIT 的最好时间与峰值 RSS；“最快时间”和
“最低 RSS”是该 benchmark 对比表中的最优实现（不同轮次/实现集合不同）。

| Benchmark | 输入 | TinyJIT 结果（time / peak RSS） | 最快时间 | 最低 RSS | 详细报告 |
| --- | --- | --- | --- | --- | --- |
| BinaryTrees（raw_ptr/raw_slice JIT） | 15 | **150 ms / 3.30 MiB** | Bun 60 ms | TinyJIT 3.30 MiB | [BINARYTREES.md](BINARYTREES.md) |
| BinaryTrees（raw_ptr/raw_slice JIT） | 18 | **1570 ms / 10.39 MiB** | Bun 570 ms | TinyJIT 10.39 MiB | [BINARYTREES.md](BINARYTREES.md) |
| BinaryTrees（默认 GC 对象 JIT，广覆盖语言轮） | 15 | 0.20 s / 5.4 MiB | Bun AOT --minify 0.05 s | C++ 3.4 MiB | [BINARYTREES.md](BINARYTREES.md) |
| BinaryTrees（默认 GC 对象 JIT，广覆盖语言轮） | 18 | 2.16 s / 29.5 MiB | Java 20 0.39 s | C++ 17.5 MiB | [BINARYTREES.md](BINARYTREES.md) |
| NSieve | 10 | 615.9 ms / 11.7 MiB | Rust 48.3 ms | C++ `vector<bool>` 2.6 MiB | [NSIEVE.md](NSIEVE.md) |
| NSieve | 12 | 2594.7 ms / 40.9 MiB | C 288.0 ms | C++ `vector<bool>` 7.5 MiB | [NSIEVE.md](NSIEVE.md) |
| Mandelbrot | 1000 | 135.8 ms / 2.2 MiB | C 63.8 ms | C/C++ 1.5 MiB | [MANDELBROT.md](MANDELBROT.md) |
| Mandelbrot | 5000 | 3098.4 ms / 5.4 MiB | C 1441.7 ms | C/C++ 4.4 MiB | [MANDELBROT.md](MANDELBROT.md) |
| MerkleTrees | 15 | 0.64 s / 7.7 MiB | Bun 0.08 s | TinyJIT 7.7 MiB | [MERKLETREES.md](MERKLETREES.md) |
| MerkleTrees | 17 | 2.92 s / 30.9 MiB | Java 0.34 s | Rust 27.0 MiB | [MERKLETREES.md](MERKLETREES.md) |
| Matrix add + multiply | N=512 | 1.85 s / 7.9 MiB | C++/Rust 0.09 s | C++ 5.6 MiB | [MATRIX.md](MATRIX.md) |
| JSON SerDe | sample 5000 | **40 ms / 9.4 MiB** | TinyJIT 40 ms | TinyJIT 9.4 MiB | [JSON_SERDE.md](JSON_SERDE.md) |
| JSON SerDe | canada 15 | 660 ms / **77.6 MiB** | Bun 0.33 s | TinyJIT 77.6 MiB | [JSON_SERDE.md](JSON_SERDE.md) |
| LRU | 100 500000 | 0.20 s / 1.69 MiB | Rust 0.02 s | C++ 1.36 MiB | [LRU.md](LRU.md) |
| LRU | 1000 1000000 | 0.40 s / 1.72 MiB | Rust 0.05 s | C++ 1.52 MiB | [LRU.md](LRU.md) |
| LRU | 1000 3000000 | 1.17 s / 1.70 MiB | Rust 0.15 s | C++ 1.52 MiB | [LRU.md](LRU.md) |
| K-Nucleotide | 250000_in | 0.17 s / 6.53 MiB | Rust 0.02 s | C++ 4.12 MiB | [KNUCLEOTIDE.md](KNUCLEOTIDE.md) |
| K-Nucleotide | 2500000_in | 1.69 s / 50.19 MiB | Rust 0.20 s | Rust 24.44 MiB | [KNUCLEOTIDE.md](KNUCLEOTIDE.md) |
| HTTP Server | 500 | 0.02 s / 1.8 MiB（JIT） | Rust 0.01 s | TinyJIT 解释器 1.7 MiB | [HTTP_SERVER.md](HTTP_SERVER.md) |
| HTTP Server | 3000 | 0.10 s / 1.9 MiB（JIT） | Rust 0.08 s | TinyJIT 解释器 1.7 MiB | [HTTP_SERVER.md](HTTP_SERVER.md) |
| NBody（TinyJIT-only 记录） | 1000 | 30 ms / 2.7 MB（JIT） | 未保留多语言表 | 未保留多语言表 | [nbody.py](nbody.py) |

### 1.2 并发 / 共享缓存 / 启动 / JIT 原生对比

| 实验 | TinyJIT 结果 | 对比/备注 | 详细报告 |
| --- | --- | --- | --- |
| KMP-100（小 package，100 并发 job） | shared cache：2.119 s wall / 7.913 s CPU / 281.30 MiB sum RSS / 2.86 MiB max RSS | C 0.393 s / 1.261 s / 159.55 MiB；LuaJIT 1.429 s / 2.391 s / 486.73 MiB；相对 standalone CPU -2.5%、sum RSS -7.6% | [KMP.md](KMP.md) |
| KMP-500（500 函数，100 runtime × 5 函数） | shared cache+JIT：0.618 s wall / 4.481 s CPU / 325.10 MiB sum RSS / client median 3.16 MiB | 相对 standalone CPU -29.7%、sum RSS -70.2%、client median -70.8%；C 0.182 s / 0.766 s / 150.76 MiB | [KMP500.md](KMP500.md) |
| KMP-5000 exact-partition（5000 函数各执行一次，30 并发，编译成本计入） | shared cache+JIT：**0.680 s total wall / 2.934 s total CPU / 372.11 MiB total mem** | 总 CPU 第 2（LuaJIT 2.113 s），总内存第 3（LuaJIT 258.28、Lua 5.4 290.80 MiB）；C/Rust/Go 按 30 次独立 script 重编译计 | [KMP5000.md](KMP5000.md) |
| KMP-5000 whole-flow same-function（最新，30 client 同函数不同输入） | **0.340 s wall / 0.942 s CPU / 98.06 MiB peak conc / 123.19 MiB total mem** | CPU 第 1、总内存第 1；wall 第 2（LuaJIT 0.236 s）；peak conc 第 2（LuaJIT 46.88 MiB） | [KMP5000_FLOW.md](KMP5000_FLOW.md)、[results](results/kmp5000_flow_same_function_all.md) |
| **TinyJIT Advantage Benchmark（一对一 CPU + Memory）** | **CPU 第 1（0.942 s）/ 总内存第 1（123.19 MiB）** | 对 9 种语言逐一比较：CPU 优势 1.51–173.96x、总内存优势 1.81–75.13x；peak conc 第 2（LuaJIT 更低）、wall 第 2（LuaJIT 更快） | [TINYJIT_ADVANTAGE.md](TINYJIT_ADVANTAGE.md)、[TINYJIT_ADVANTAGE.png](TINYJIT_ADVANTAGE.png) |
| KMP-5000 C/Zig/Go/Rust compile-vs-run | 纯 run-only CPU 仅 **0.117–0.163 s**；compile+run CPU 18.056–163.636 s | 编译占整个 flow CPU 的 **99.07%–99.85%**；编译/运行 CPU 倍数 148–1002x | [TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png](TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png)、[结果](results/tinyjit_advantage_compile_vs_run.md) |
| 启动：读本机信息 + `/etc/hosts` | Zygote IPC **0.519 ms** 中位；冷进程 4.170 ms；Zygote noop 0.498 ms | C 3.109、C++ 3.206、Rust 3.251、Go 4.072、QuickJS 4.844、Bun 20.474、Python 30.524、Node 38.650、Java 63.743 ms | [STARTUP.md](STARTUP.md) |
| `tinyjit-ipc-cli` shell 调用 | **4.081 ms** 中位（100 次交错） | 优于 `tj --zygote-call` 4.766 ms；常驻宿主直连 IPC 0.591 ms；`/usr/bin/true` 基线 2.814 ms；二进制 34,240 B | [IPC_CLI.md](IPC_CLI.md) |
| temp：启动 + 100 次随机数文件写读 | Zygote IPC **8.664 ms** 中位；父进程 RSS **1.61 MiB**；冷进程 12.799 ms / 1.92 MiB | C++ 13.206、Rust 12.156、Go 12.874、QuickJS 13.132、Bun 27.421、Python 43.725、Node 49.659 ms | [temp/RESULTS.md](../temp/RESULTS.md) |
| dkvilo/tinyjit 共同循环微基准（2 亿次迭代） | 1.12 s / 1.54 MiB（完整语言 + JIT 进程） | dkvilo 手写发射：65.6 ms / 1.39 MiB；dkvilo 是约 1,000 行的 ARM64 指令发射库，无语言/对象/GC，不能直接跑 binarytrees | [DKVILO_COMPARE.md](DKVILO_COMPARE.md) |

---

## 2. BinaryTrees

来源：<https://programming-language-benchmarks.vercel.app/problem/binarytrees>
；详细报告：[BINARYTREES.md](BINARYTREES.md)。

### 2.1 最新 raw_ptr/raw_slice JIT 轮次（best / median ms，峰值 RSS MiB）

同一轮（输入 15 跑 5 次、输入 18 跑 3 次，stdout 逐字节一致）：

| 实现 | 输入 15 最好 / 中位 (ms) | 输入 15 RSS (MiB) | 输入 18 最好 / 中位 (ms) | 输入 18 RSS (MiB) |
| --- | ---: | ---: | ---: | ---: |
| **TinyJIT raw_ptr/raw_slice（JIT）** | **150.0 / 150.0** | **3.30** | **1570.0 / 1570.0** | **10.39** |
| TinyJIT GC object（JIT baseline） | 230.0 / 230.0 | 5.36 | 2460.0 / 2470.0 | 24.28 |
| C++ `clang++ -O3` | 180.0 / 180.0 | 3.36 | 1910.0 / 1910.0 | 17.45 |
| Rust `rustc -O` | 170.0 / 170.0 | 3.62 | 1750.0 / 1760.0 | 17.69 |
| Bun 1.1.21（JIT） | 60.0 / 60.0 | 67.22 | 570.0 / 570.0 | 151.66 |
| Node.js 24.8.0 | 90.0 / 90.0 | 69.77 | 650.0 / 650.0 | 437.31 |
| QuickJS 2026-06-04 | 700.0 / 700.0 | 27.09 | 7860.0 / 7880.0 | 230.52 |

要点：

- raw 版本用非 GC arena（输入 15 为 1 MiB、输入 18 为 8 MiB），节点占两个
  `int` 槽；JIT 内联 raw 索引、函数入口 wrapper 解码、`(p + off)[idx]` 融合，
  并为 raw 自递归函数生成 **native fast recursive entry**（每层 80 B native
  frame，不建立 VM frame）。
- 相对自身 raw 解释器：输入 15 约 **12.5x**、输入 18 约 **12.1x** 加速；
  相对 TinyJIT GC object JIT：快 **1.53x / 1.57x**，RSS 低 **38% / 57%**。
- 同轮相对 C++：快 **1.20x / 1.22x**；相对 Rust：快 **1.13x / 1.12x**；
  输入 18 RSS 比 C++/Rust 低约 **40%**。
- 仍比 Bun/Node 慢 **1.67–2.75x**，但峰值 RSS 低 **14.6–42.1x**；
  比 QuickJS 快 **4.7x / 5.0x**，RSS 低 **8.2x / 22.2x**。
- 内部统计：VM 堆历史峰值只有 **384 B**，分配 **60 / 74** 次，
  GC **9 / 13** 次，GC 辅助峰值 296 B，JIT 代码 19,712 B（32 KiB 映射），
  值栈峰值 996 B / 1,148 B。

### 2.2 默认 GC 对象 JIT 的多语言参考轮（更广语言覆盖）

> 这一轮可执行文件/脚本使用默认 GC 对象 TinyJIT（不是上面的 raw 模式），
> 旨在与更多语言横向比较；与 2026-12-26 最新代码的轮次差异见原报告。
> 表中时间的单位为秒、内存为源报告 MB（按 1 MiB 基准舍入）。

| 实现 | 输入 15 时间 (s) | 输入 15 RSS (MiB) | 输入 18 时间 (s) | 输入 18 RSS (MiB) |
| --- | ---: | ---: | ---: | ---: |
| Java 20 | 0.09 | 167.4 | 0.39 | 1141.5 |
| JS Bun 1.1 JIT（源码） | 0.06 | 70.6 | 0.55 | 148.6 |
| JS Bun 1.1 AOT --minify | 0.05 | 68.0 | 0.56 | 144.7 |
| JS Bun 1.1 AOT | 0.06 | 68.6 | 0.56 | 161.4 |
| TS Deno 2.4 | 0.08 | 79.4 | 0.64 | 373.2 |
| JS Node 24 | 0.09 | 69.8 | 0.65 | 414.8 |
| C# .NET 8 | 0.13 | 51.1 | 1.13 | 111.4 |
| Go 1.22 | 0.16 | 11.7 | 1.65 | 43.1 |
| Rust | 0.16 | 3.6 | 1.79 | 17.7 |
| **TinyJIT（JIT）** | **0.20** | **5.4** | **2.16** | **29.5** |
| Zig 0.15 | 0.21 | 5.4 | 2.22 | 33.5 |
| Swift 6.2 | 0.23 | 9.6 | 2.51 | 37.7 |
| Python 3.12 | 0.54 | 19.4 | 5.96 | 47.5 |
| TinyJIT（`--no-jit`） | 0.65 | 5.4 | 6.99 | 29.5 |
| Ruby 2.6 | 0.73 | 34.5 | 7.15 | 121.6 |
| QuickJS 2026-06-04 | 0.69 | 27.1 | 7.49 | 230.5 |
| Lua 5.4 | 0.71 | 15.0 | 7.93 | 122.0 |

补充结论（来自同报告的其他轮次）：

- GC 对象版 JIT 相对自身解释器：输入 15 **3.25x**（0.65 → 0.20 s），输入
  18 **3.24x**（6.99 → 2.16 s）。
- 相对 QuickJS：输入 15 快约 **3.45x**、RSS 低约 **5.0x**；输入 18 快约
  **3.47x**、RSS 低约 **7.8x**。
- Bun AOT（`bun build --compile --minify`，约 52 MB 产物）相对 Bun 源码只快
  约 0–17%，内存约 -3%，仍是嵌入 Bun/JSC 运行时的 standalone executable；
  TinyJIT 在输入 15/18 约慢 3.8x，但 RSS 低约 4.7–11.9x。
- 另一轮 9 配置复测（Go/C++/Rust/Node/Bun 源码与 AOT/Python/TinyJIT JIT 与
  解释器）的数值与本表存在约 0–15% 的轮次/运行时波动（例如该轮 TinyJIT
  输入 15 为 233.3 ms、输入 18 为 2460.4 ms），完整数据见原报告“本次 9 配置复测”。
- PLB 网站 2025-08-01 的数据是在 AMD EPYC 7763（x86_64，4 核）上生成的，
  不并入本机排名；网站数据见原报告“网站已发布结果”。

---

## 3. NSieve

来源：<https://programming-language-benchmarks.vercel.app/problem/nsieve>
；详细报告：[NSIEVE.md](NSIEVE.md)。

TinyJIT 使用 `byte_array` / `u8_array`（1 B/元素）；输入 12 最大数组约
39.06 MiB。所有实现 stdout 与 C 参考逐字节一致。

| 实现 | 输入 10 最好 / 中位 (ms) | 输入 10 RSS (MiB) | 输入 12 最好 / 中位 (ms) | 输入 12 RSS (MiB) |
| --- | ---: | ---: | ---: | ---: |
| **TinyJIT JIT（`byte_array`）** | **615.9 / 616.7** | **11.7** | **2594.7 / 2600.6** | **40.9** |
| TinyJIT（`--no-jit`） | 2790.3 / 2843.3 | 11.5 | 11380.6 / 11383.7 | 40.8 |
| C（clang -O3，`unsigned char`） | 48.6 / 49.4 | 13.6 | 288.0 / 289.4 | 69.8 |
| C++（clang++ -O3，`vector<bool>`） | 99.9 / 102.1 | 2.6 | 391.4 / 391.8 | 7.5 |
| Rust（rustc -O，`Vec<bool>`） | 48.3 / 49.1 | 13.8 | 293.5 / 296.5 | 69.9 |
| Go 1.22.4（`[]bool`） | 51.1 / 54.5 | 21.6 | 299.5 / 301.2 | 72.8 |
| Java 20（`boolean[]`） | 123.3 / 127.6 | 59.8 | 382.1 / 383.8 | 111.6 |
| Node.js 24.8.0（`Uint8Array`） | 110.1 / 110.2 | 61.6 | 443.0 / 473.7 | 113.4 |
| Bun 1.1.21（`Uint8Array`） | 81.5 / 81.8 | 47.3 | 382.9 / 396.4 | 98.5 |
| Deno 2.4.0（`Uint8Array`） | 102.0 / 102.4 | 71.9 | 430.1 / 430.3 | 123.1 |
| QuickJS 2026-06-04（`Uint8Array`） | 1417.1 / 1421.1 | 16.8 | 5955.7 / 5967.1 | 51.0 |
| Python 3.12.6（list） | 2659.4 / 2685.3 | 151.7 | 12119.5 / 12178.0 | 562.5 |
| LuaJIT 2.1（table） | 217.7 / 224.4 | 225.9 | 1031.2 / 1043.6 | 897.9 |
| Lua 5.4.6（table） | 1846.4 / 1875.2 | 644.9 | 8105.9 / 8287.2 | 2564.9 |

结论：

- JIT 相对解释器提速 **4.53x / 4.39x**。
- TinyJIT 比 QuickJS 快 **2.30x / 2.30x**、比 Python 快 **4.32x / 4.67x**、
  比 Lua 5.4 快 **3.00x / 3.12x**；比 C/C++/Rust/Go 慢约 **6.6–12.8x**，
  比 LuaJIT 慢约 **2.5–2.8x**。
- 输入 12 峰值 RSS **40.9 MiB**，低于 QuickJS 51.0、Node 113.4、Bun 98.5、
  Deno 123.1、Java 111.6、Python 562.5、LuaJIT 897.9、Lua 5.4 2564.9，
  甚至低于实测 C/Rust 的约 70 MiB（大数组释放后由分配器保留）；
  只有 C++ `vector<bool>`（7.5 MiB）因 1 bit/元素位压缩而更低。
- 内部统计：JIT 函数 1/4；原生代码 5,264 B；堆峰值 used/capacity
  `10,240,176 / 10,256,384 B`（输入 10）与 `40,960,164 / 40,976,384 B`
  （输入 12）；GC 4 次；GC 辅助峰值 288 B；值栈峰值 104 B。

---

## 4. Mandelbrot

来源：<https://programming-language-benchmarks.vercel.app/problem/mandelbrot>
；详细报告：[MANDELBROT.md](MANDELBROT.md)。

本地对比为等价标量实现（无 SIMD/OpenMP）；输入 5000 时慢实现未完整重复。
已知 MD5 已逐一校验（输入 1/200/500/1000/5000）。

| 实现 | 输入 1000 最好 / 中位 (ms) | 输入 1000 RSS (MiB) | 输入 5000 最好 / 中位 (ms) | 输入 5000 RSS (MiB) |
| --- | ---: | ---: | ---: | ---: |
| **TinyJIT JIT** | **135.8 / 137.1** | **2.2** | **3098.4 / 3104.2** | **5.4** |
| TinyJIT 解释器 | 11574.4 / 11575.4 | 1.9 | — | — |
| C（clang -O3） | 63.8 / 65.4 | 1.5 | 1441.7 / 1441.7 | 4.4 |
| C++（clang++ -O3） | 65.0 / 65.0 | 1.5 | 1633.4 / 1633.4 | 4.4 |
| Rust（rustc -O） | 67.1 / 67.1 | 1.8 | 1630.5 / 1630.5 | 7.6 |
| Go 1.22.4 | 106.3 / 107.4 | 3.7 | 2568.5 / 2568.5 | 6.7 |
| Java 20 | 133.2 / 133.7 | 44.7 | 1460.9 / 1460.9 | 47.8 |
| Node.js 24.8.0 | 104.9 / 113.0 | 47.2 | 1617.4 / 1617.4 | 53.1 |
| Bun 1.1.21 | 95.0 / 98.3 | 34.0 | 1584.7 / 1584.7 | 39.6 |
| Deno 2.4.0 | 100.1 / 127.0 | 56.6 | 1469.1 / 1469.1 | 62.0 |
| QuickJS 2026-06-04 | 1602.2 / 1609.2 | 2.5 | — | — |
| Python 3.12.6 | 1787.4 / 1804.8 | 17.8 | — | — |

浮点循环优化前后（输入 1000）：

| 指标 | 优化前 | 当前版本 |
| --- | ---: | ---: |
| JIT 函数耗时 | 9273.8 ms | **135.8 ms** |
| 堆分配次数 | 195,259,328 | **6,016** |
| GC 次数 | 184,719 | **6** |
| JIT 代码大小 | 12,376 B | **10,824 B** |
| 堆峰值 used | 187,636 B | **157,864 B** |

结论：

- Guarded f64 loop promotion 让最内层循环 0 次堆分配、0 次 GC，热变量保存在
  `d8–d15`，退出循环才按需装箱；JIT 相比解释器提速约 **85.2x**，比
  QuickJS 快 **11.8x**、比 Python 快 **13.2x**。
- 输入 1000 的 135.8 ms 已接近 Java（133.2 ms），约为 C/C++/Rust 的
  **2.0–2.1x**，约为 Go/Node/Bun/Deno 的 **1.3–1.4x**。
- 输入 5000 为 3098.4 ms / 5.4 MiB：与 Node/Bun/Java/C++/Rust 处同一量级
  （约慢 1.9–2.1x，Go 慢约 1.2x）；RSS 仅高于 C/C++（4.4 MiB），低于
  Go（6.7）、Rust（7.6）、Bun（39.6）、Java（47.8）、Node（53.1）、
  Deno（62.0）。

---

## 5. MerkleTrees

来源：<https://programming-language-benchmarks.vercel.app/problem/merkletrees>
；详细报告：[MERKLETREES.md](MERKLETREES.md)。

规则要求每个节点是 4 字段自引用对象（`hash, value, left, right`），不能
退化成数组/arena。TinyJIT 节点 28 B/节点（header + 2 key cell + 4 对齐 value
cell = 7 cells）。

| 实现 | 输入 15 时间 (s) | 输入 15 RSS (MiB) | 输入 17 时间 (s) | 输入 17 RSS (MiB) |
| --- | ---: | ---: | ---: | ---: |
| JS Bun 1.1 | 0.08 | 75.9 | 0.35 | 113.7 |
| Java 20 | 0.11 | 178.9 | 0.34 | 926.7 |
| JS Node 24 | 0.11 | 94.0 | 0.37 | 230.6 |
| C# .NET 8 | 0.19 | 68.3 | 0.69 | 105.0 |
| C++（`unique_ptr`） | 0.20 | 8.8 | 0.96 | 30.9 |
| Rust | 0.20 | 8.0 | 0.95 | 27.0 |
| Go 1.22 | 0.24 | 15.2 | 1.10 | 41.3 |
| **TinyJIT（JIT）** | **0.64** | **7.7** | **2.92** | **30.9** |
| TinyJIT（`--no-jit`） | 1.29 | 7.6 | 6.15 | 30.9 |
| Python 3.12 | 3.34 | 41.6 | 26.64 | 116.7 |

结论：

- JIT 相对解释器提速 **2.02x / 2.11x**；输入 15 的 7.7 MiB 是本地最低，
  输入 17 的 30.9 MiB 与 C++ 持平（Rust 27.0 更低）。
- 速度慢于 Rust/C++/Go 约 **3.0–3.2x**（输入 17），快于 Python 约
  **9.1x**；当轮瓶颈是 4 字段对象 get/set 尚未全内联（当时仅 2 字段对象
  分配完全内联），以及 `cal_hash → get_hash` 非自递归调用仍经 `vm_call`
  （输入 17 约 3,032 万次派发）。后续 README 的 JIT 概览记录了 1–4 字段
  对象内联和普通数组内联，但本题未在新代码上重跑。
- 内部统计：JIT 函数 6/7；原生代码 10,408 B（1 个 16 KiB 页）；堆历史峰值
  21,792,372 B；值栈峰值 984 B；GC 94 次；GC 辅助峰值 384 B。

---

## 6. Matrix add + multiply（自包含，不是 PLB 题目）

详细报告：[MATRIX.md](MATRIX.md)。`N = 512`，flat `int32` 矩阵；
`D = A + B`，`C = A * B`，总计 `512^3 = 134,217,728` 次乘加；
输出固定为 `359280 876277`（所有实现已核对）。

| 实现 | 时间 (s) | 峰值 RSS (MiB) |
| --- | ---: | ---: |
| C++（`vector<int32_t>`） | **0.09** | **5.6** |
| Rust（`Vec<i32>`） | **0.09** | **5.7** |
| Go 1.22（`[]int32`） | 0.14 | 8.8 |
| Java 20（`int[]`） | 0.14 | 44.4 |
| C# .NET 8（`int[]`） | 0.17 | 43.7 |
| JS Bun 1.1（`Int32Array`） | 0.24 | 38.8 |
| JS Node 24（`Int32Array`） | 0.27 | 50.9 |
| **TinyJIT（JIT）** | **1.85** | **7.9** |
| TinyJIT（`--no-jit`） | 8.98 | 7.8 |
| Python 3.12（list） | 23.39 | 32.7 |

结论：

- TinyJIT JIT 相比自身解释器提速 **4.85x**；比 Python 快约 **12.6x**；
  比 C++/Rust 慢约 **20.5x**（当轮 JIT 尚未把普通数组 `GETIDX/SETIDX`
  全部内联，内层循环每轮 3 次数组访问仍走 runtime helper，循环变量也每次
  读写 4 B VM 槽；后续 JIT 已扩展普通数组/typed-array 内联，但该题未重跑）。
- 内存 7.9 MiB 仅高于 C++（5.6）和 Rust（5.7），低于 Go（8.8）、Python
  （32.7）、Bun（38.8）、C#（43.7）、Java（44.4）、Node（50.9）。
- 四个矩阵理论最小 32-bit 数据量正好 **4 MiB**；TinyJIT 堆分配 4,194,320 B
  与理论值一致，堆容量 4,718,608 B，分配 4 次、GC 3 次、GC 辅助峰值 256 B、
  值栈峰值 96 B、原生代码 5,264 B。

---

## 7. JSON SerDe

来源：<https://programming-language-benchmarks.vercel.app/problem/json-serde>
；详细报告：[JSON_SERDE.md](JSON_SERDE.md)。

| 实现 | sample 5000 最好 / 中位 (ms) | sample RSS (MiB) | canada 15 最好 / 中位 (ms) | canada RSS (MiB) |
| --- | ---: | ---: | ---: | ---: |
| **TinyJIT（JIT）** | **40 / 40** | **9.4** | **660 / 670** | **77.6** |
| TinyJIT（`--no-jit`） | 40 / 40 | 9.3 | 670 / 670 | 77.0 |
| Bun 1.1 | 60 / 60 | 52.5 | 330 / 330 | 201.9 |
| Rust 1.101（serde_json） | 50 / 50 | 73.1 | 370 / 380 | 607.4 |
| Node 24 | 80 / 80 | 77.4 | 450 / 460 | 325.7 |
| Go 1.22 | 100 / 100 | 19.6 | 520 / 520 | 111.6 |
| Deno 2.4 | 110 / 110 | 100.3 | 980 / 980 | 502.8 |
| Python 3.12 | 150 / 150 | 45.1 | 1250 / 1260 | 249.1 |
| Ruby 2.6 | 230 / 230 | 52.7 | 1480 / 1500 | 165.7 |

结论：

- `sample 5000`：TinyJIT 40 ms 为本地最快，9.4 MiB 为本地最低。
- `canada 15`：TinyJIT 660 ms 快于 Python（1.25 s）、Deno（0.98 s）、
  Ruby（1.48 s），慢于 Bun（0.33 s）、Rust（0.37 s）、Node（0.45 s）、
  Go（0.52 s）；峰值 RSS **77.6 MiB 为本地最低**（Go 111.6、Bun 201.9、
  Python 249.1、Node 325.7、Rust 607.4）。
- 大堆使用 `PROT_NONE` 虚拟保留 + 按页 `mprotect` 提交，避免“新映射 + 复制 +
  释放旧映射”造成峰值接近两倍；堆峰值 67.0 MB 与 RSS 77.6 MiB 接近。
- `canada 15` 的循环只有 16 次、低于默认 JIT 阈值 64，所以 native code 为
  0 B，主要耗时在 C runtime 的浮点最短往返序列化（约 9.2 万个不同值用
  `snprintf`/`strtod` 找最短表示，带 131,072 槽有界缓存）；`sample 5000`
  的 JIT native code 为 3,400 B，GC 19 次，堆峰值 7,421,952 B。

---

## 8. LRU

来源：<https://programming-language-benchmarks.vercel.app/problem/lru>
；详细报告：[LRU.md](LRU.md)。

> 口径说明：TinyJIT 当前没有通用哈希表 builtin，利用 key 范围
> `[0, size*10)` 使用直接索引数组 + 双向链表（等价 O(1)）；Rust/C++/Python
> 等参考实现使用哈希表或 `OrderedDict`。属于同协议、不同数据结构的对比。

| 实现 | `100 500000` 最好时间 / RSS | `1000 1000000` 最好时间 / RSS | `1000 3000000` 最好时间 / RSS |
| --- | ---: | ---: | ---: |
| Rust | **0.02 s / 1.53 MiB** | **0.05 s / 1.72 MiB** | **0.15 s / 1.72 MiB** |
| C++ | 0.05 s / **1.36 MiB** | 0.10 s / **1.52 MiB** | 0.31 s / **1.52 MiB** |
| Node.js | 0.16 s / 49.36 MiB | 0.58 s / 52.23 MiB | 1.60 s / 59.45 MiB |
| **TinyJIT** | **0.20 s / 1.69 MiB** | **0.40 s / 1.72 MiB** | **1.17 s / 1.70 MiB** |
| QuickJS | 0.31 s / 2.14 MiB | 0.64 s / 2.23 MiB | 1.94 s / 2.23 MiB |
| Python | 0.32 s / 15.62 MiB | 0.66 s / 17.42 MiB | 1.96 s / 17.52 MiB |
| Bun | 0.33 s / 115.84 MiB | 2.56 s / 121.36 MiB | 7.39 s / 125.11 MiB |

结论：

- 输入 3M：TinyJIT 1.17 s 快于 Node（1.60 s）、QuickJS（1.94 s）、
  Python（1.96 s）、Bun（7.39 s）；慢于 Rust（0.15 s，7.8x）与 C++
  （0.31 s，3.8x）。
- 内存 1.70 MiB 与 C++/Rust 同量级，远低于 Node（59.45）、Bun（125.11）、
  Python（17.52），略低于 QuickJS（2.23）。
- TinyJIT 3M 内部统计：JIT native code 12,128 B；堆容量峰值 90,144 B；
  分配 24,000,010 次；GC 13,876 次；GC 辅助峰值 8,192 B；值栈峰值 112 B。

---

## 9. K-Nucleotide

来源：<https://programming-language-benchmarks.vercel.app/problem/knucleotide>
；详细报告：[KNUCLEOTIDE.md](KNUCLEOTIDE.md)。

| 实现 | `250000_in` 最好时间 / RSS | `2500000_in` 最好时间 / RSS |
| --- | ---: | ---: |
| Rust（PLB `8.rs`） | **0.02 s** / 11.53 MiB | **0.20 s / 24.44 MiB** |
| C++20（自写） | 0.03 s / **4.12 MiB** | 0.28 s / 25.42 MiB |
| Bun | 0.11 s / 36.98 MiB | 0.93 s / 75.02 MiB |
| Node.js | 0.15 s / 58.08 MiB | 1.14 s / 167.47 MiB |
| **TinyJIT** | **0.17 s / 6.53 MiB** | **1.69 s / 50.19 MiB** |
| Python 3.12 | 0.23 s / 37.64 MiB | 1.37 s / 53.22 MiB |
| QuickJS | 0.25 s / 15.28 MiB | 2.54 s / 120.30 MiB |

结论：

- 2.5M 输入：TinyJIT 1.69 s 介于 Python（1.37 s）与 QuickJS（2.54 s）之间，
  快于 QuickJS（1.50x）；慢于 Rust/C++（6.0–8.5x）、Bun（1.82x）、Node
  （1.48x）。
- 内存：250000_in 的 6.53 MiB 仅次于 C++（4.12）；2500000_in 的 50.19 MiB
  略低于 Python（53.22），明显低于 Node（167.47）和 QuickJS（120.30），
  高于 Rust/C++（约 24–25 MiB）。主要占用来自 25 MB 原始文件字符串 +
  `str_slice`/`str_replace` 临时字符串；流式 FASTA 读取还能继续降低。
- 口径：JS 用内置 `indexOf`，Python 使用 fork 多进程，C++/TinyJIT 为自写
  计数；TinyJIT 使用 `read_file`/`str_slice`/`str_replace`/`str_count`
  C 级扫描，语言层负责排序与定点百分比输出。

---

## 10. HTTP Server

来源：<https://programming-language-benchmarks.vercel.app/problem/http-server>
；详细报告：[HTTP_SERVER.md](HTTP_SERVER.md)。

TinyJIT 使用 kqueue/epoll + 非阻塞 socket + 语言级 HTTP/JSON 状态机，
并发连接窗口固定为 128（其他语言常一次挂起全部 n 个请求）；该 benchmark
主要受内核网络/系统调用影响，同协议但不同并发实现。

| 实现 | 输入 500 时间 (s) | 输入 500 RSS (MiB) | 输入 3000 时间 (s) | 输入 3000 RSS (MiB) |
| --- | ---: | ---: | ---: | ---: |
| Rust axum/hyper | **0.01** | 15.9 | **0.08** | 79.3 |
| **TinyJIT JIT** | **0.02** | **1.8** | **0.10** | **1.9** |
| TinyJIT 解释器 | 0.01 | 1.7 | 0.13 | 1.7 |
| Go 1.22 | 0.03 | 40.3 | 0.22 | 146.0 |
| Bun 1.1 JIT | 0.06 | 43.5 | 0.16 | 61.3 |
| C++ Boost.Beast | 0.07 | 4.3 | 0.23 | 10.2 |
| Bun 1.1 AOT --minify | 0.12 | 41.3 | 0.16 | 59.5 |
| Python 3.12 | 0.27 | 31.0 | 1.19 | 36.5 |
| Node 24 | 0.39 | 82.1 | 1.14 | 317.5 |

结论：

- 输入 3000：TinyJIT 0.10 s 比 Rust 慢约 **1.25x**，但快于 Bun（1.6x）、
  Go（2.2x）、C++（2.3x）、Node（11.4x）、Python（11.9x）；RSS 1.9 MiB
  比 Rust 低约 **42x**、比 Go 低约 **77x**、比 Node 低约 **167x**。
- JIT 与解释器速度接近（0.10 vs 0.13 s），说明负载主要在系统调用/网络；
  原生代码 18,688 B（7 个函数，2 个 chunk / 32 KiB 映射），堆峰值
  28,456 B，GC 347 次，值栈峰值 216 B。
- Bun AOT 在该 benchmark 相对 Bun JIT 无明显优势（3000 均为 0.16 s）。
- 网站 EPYC 参考数据见原报告；Rust/C++ 的具体实现差异（boost 8 worker 等）
  也见原报告。

---

## 11. NBody

来源：<https://programming-language-benchmarks.vercel.app/problem/nbody>；
仓库脚本：[nbody.py](nbody.py)、实现：[nbody.tj](nbody.tj)。

仓库没有保留 NBody 的多语言对比报告文件；现有记录如下：

- `docs/PREVIEW_1.md` 的历史回归表（同机、原 `tj` vs `preview_1`）：

| 工作负载 | 原 tj | preview_1 |
| --- | ---: | ---: |
| nbody 1000 | 0.02 s / 1.83 MB | 0.03 s / 2.09 MB |

- 本汇总在 2026-12-26 用当前构建补跑 `python3 bench/nbody.py 1000`：

| 模式 | 最好 / 中位 (ms) | 峰值 RSS（脚本 `1e6` 输出） |
| --- | ---: | ---: |
| TinyJIT JIT | 30.0 / 30.0 | 2.7 MB |
| TinyJIT 解释器 | 30.0 / 30.0 | 2.0 MB |

`./tj --arg 1000 --json bench/nbody.tj` 当前内部统计：原生代码 36,864 B
（2/5 函数 JIT）、堆峰值 1,296 B、分配 280,430 次、GC 24,680 次、GC 辅助
峰值 680 B、tracked allocation 56,650 B。由于数值小且主要耗时在 builtin/
浮点装箱路径，JIT 与解释器 wall 接近；NBody 的完整多语言横向表未落盘，
这里不补造数据。

---

## 12. KMP 系列（100 / 500 / 5000）

KMP 经历了四代设计，口径差异很大，**不能把不同代数字互相对比**：

| 代际 | 设计 | 报告 |
| --- | --- | --- |
| KMP-100 | `stdlib/std/kmp.tj` 小 package，100 个并发 job | [KMP.md](KMP.md) |
| KMP-500 | 每语言 500 个不同名字 KMP 函数，100 runtime × 5 函数覆盖 500/500 | [KMP500.md](KMP500.md) |
| KMP-5000 exact-partition | 5000 个函数，30 runtime 各执行 166/167 个函数覆盖 5000/5000；编译成本计入；另有 C/Rust/Go 每 script 重编译 | [KMP5000.md](KMP5000.md) |
| KMP-5000 whole-flow same-function | 5000 函数全部加载，30 client 不同输入但都调用 `kmp_000` 共 5000 次调用；整个流程 wall/CPU/并发采样内存 | [KMP5000_FLOW.md](KMP5000_FLOW.md)、[results](results/kmp5000_flow_same_function_all.md) |

### 12.1 KMP-100（100 并发 job）

| 实现 | wall (s) | total CPU (s) | CPU/job (ms) | sum peak RSS (MiB) | max RSS (MiB) | median RSS (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| C (clang -O3) | **0.393** | **1.261** | 12.61 | **159.55** | **1.61** | 1.59 |
| Rust (rustc -O) | 0.530 | 1.352 | 13.52 | 178.12 | 1.78 | 1.78 |
| Go 1.22.4 | 0.546 | 1.432 | 14.32 | 373.38 | 3.94 | 3.73 |
| Python 3.12.6 | 6.596 | 28.218 | 282.18 | 1614.10 | 16.48 | 16.16 |
| Bun 1.1.21 | 1.352 | 4.838 | 48.38 | 3210.87 | 36.13 | 32.07 |
| Node.js 24.8.0 | 2.283 | 7.891 | 78.91 | 4488.52 | 45.28 | 44.88 |
| Lua 5.4.6 | 5.082 | 18.234 | 182.34 | 861.12 | 8.96 | 8.55 |
| LuaJIT 2.1 | 1.429 | 2.391 | 23.91 | 486.73 | 4.88 | 4.87 |
| TinyJIT standalone | 2.049 | 8.112 | 81.12 | 304.56 | 3.12 | 3.05 |
| **TinyJIT shared cache** | **2.119** | **7.913** | **79.13** | **281.30** | **2.86** | **2.80** |

细节：100 个并发 job 共享一个 daemon 编译的 4,768 B artifact
（`misses=1, hits=99, compiles=1, entries=1`；daemon CPU 0.018 s、
RSS 1.84 MiB）；相对 standalone：总 CPU -2.5%、sum RSS -7.6%、max RSS
-8.3%。小 package 下 shared cache 收益有限，主要收益在大 package
（KMP-500/5000）下放大。`sum RSS` 会把共享页在每个进程中重复计数，是上界。

### 12.2 KMP-500（500 函数，100 runtime）

| 实现 | wall (s) | total CPU (s) | CPU/runtime (ms) | sum peak RSS (MiB) | max RSS (MiB) | median RSS (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| C (clang -O3) | **0.182** | **0.766** | 7.66 | **150.76** | **1.53** | **1.50** |
| Rust (rustc -O) | 0.261 | 0.812 | 8.12 | 176.81 | 1.78 | 1.77 |
| Go 1.22.4 | 0.253 | 0.873 | 8.73 | 361.31 | 3.81 | 3.62 |
| Python 3.12.6 | 2.137 | 15.719 | 157.19 | 1926.34 | 37.27 | 16.73 |
| Bun 1.1.21 | 0.778 | 5.055 | 50.55 | 3496.38 | 38.11 | 35.00 |
| Node.js 24.8.0 | 1.134 | 7.555 | 75.55 | 4663.00 | 47.19 | 46.63 |
| Lua 5.4.6 | 1.328 | 10.245 | 102.45 | 528.27 | 5.36 | 5.29 |
| LuaJIT 2.1 | 0.325 | 1.714 | 17.14 | 388.96 | 3.99 | 3.88 |
| TinyJIT standalone | 0.903 | 6.376 | 63.76 | 1089.16 | 11.99 | 10.82 |
| **TinyJIT shared cache+JIT** | **0.618** | **4.481** | **44.81** | **325.10** | **10.05*** | **3.16** |

\* max RSS 是 daemon 的 10.03 MiB；client 单进程中位 3.16 MiB。

细节：500-function package + worker 编成 **369,216 B** 单个 artifact
（`misses=1, hits=99, compiles=1, entries=1`）；daemon CPU 0.033 s、
RSS 10.03 MiB；每个 worker 只 JIT 实际调用的 `run_job` + 5 个 KMP 函数
（`jit_funcs=6/503`）。相对 standalone：CPU **-29.7%**、wall **-31.6%**、
sum RSS **-70.2%**、client median RSS **-70.8%**。

### 12.3 KMP-5000 exact-partition（5000 函数各执行一次，30 并发）

以下为 `KMP5000.md` 第 7 节最终 Total 排名表（**C/Rust/Go 使用 30 个不同
script+input 各编译一次**的口径；Python/Lua/LuaJIT 禁止 `.pyc`/`luac`/
`luajit -b` 预编译并从源码加载；TinyJIT shared 的 daemon 编译在 30-run
指标内；TinyJIT standalone 为每个 runtime 自行编译 package）。

| 实现 | 编译模型 | compile wall (s) | compile CPU (s) | compile RSS 总和 (MiB) | 30-run wall (s) | 30-run CPU (s) | 30-run sum RSS (MiB) | **Total wall (s)** | **Total CPU (s)** | **Total memory (MiB)** | median RSS (MiB) | max RSS (MiB) |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| LuaJIT 2.1 | runtime source | — | — | — | 0.300 | 2.113 | 258.28 | 0.300 | **2.113** | **258.28** | 8.62 | 8.91 |
| TinyJIT shared cache+JIT | daemon compile (in run) | — | — | — | 0.680 | 2.934 | 372.11 | 0.680 | **2.934** | **372.11** | 9.75 | 79.91* |
| Lua 5.4.6 | runtime source | — | — | — | 0.377 | 2.982 | 290.80 | 0.377 | **2.982** | **290.80** | 9.68 | 9.86 |
| Bun 1.1.21 | runtime source | — | — | — | 0.682 | 4.969 | 1473.59 | 0.682 | **4.969** | **1473.59** | 48.99 | 51.11 |
| Node.js 24.8.0 | runtime source | — | — | — | 0.691 | 5.262 | 2017.82 | 0.691 | **5.262** | **2017.82** | 65.95 | 76.29 |
| TinyJIT standalone | per-runtime compile | — | — | — | 1.621 | 13.611 | 2520.00 | 1.621 | **13.611** | **2520.00** | 83.99 | 85.72 |
| Python 3.12.6 | runtime source | — | — | — | 5.728 | 33.185 | 9840.03 | 5.728 | **33.185** | **9840.03** | 325.92 | 358.50 |
| Go 1.22.4 | 30× per-script recompile | 27.204 | 227.195 | 10989.66 | 7.089 | 0.261 | 113.17 | 34.293 | **227.456** | **11102.83** | 3.78 | 3.89 |
| C (clang -O3) | 30× per-script recompile | 65.602 | 475.769 | 22046.05 | 0.050 | 0.145 | 42.86 | 65.651 | **475.914** | **22088.91** | 1.42 | 1.47 |
| Rust (rustc -O) | 30× per-script recompile | 203.763 | 1399.831 | 31864.53 | 7.093 | 0.239 | 74.09 | 210.856 | **1400.070** | **31938.62** | 2.47 | 2.48 |

\* TinyJIT 的 max RSS 79.91 MiB 是 daemon 编译峰值；client 中位 9.75 MiB。

单次构建 package + 30 并发运行（不按 per-script 重编译）的编译成本：

| 实现 | 编译 wall (s) | 编译 CPU (s) | 编译器峰值 RSS (MiB) | 30-run wall (s) | 30-run CPU (s) | 30-run sum RSS (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| C | 14.545 | 14.456 | 742.33 | 0.052 | 0.138 | 43.23 |
| Rust | 41.507 | 41.052 | 1281.41 | 0.163 | 0.180 | 74.94 |
| Go | 2.716 | 6.718 | 355.56 | 0.168 | 0.203 | 111.31 |
| TinyJIT shared | —（daemon 0.347 s CPU / 79.78 MiB RSS，计入 30-run） | — | — | 0.680 | 2.934 | 372.11 |
| LuaJIT source | — | — | — | 0.300 | 2.113 | 258.28 |

观察：

- 总 CPU 排名：LuaJIT 2.113 < TinyJIT shared 2.934 < Lua 5.4 2.982 < Bun 4.969
  < Node 5.262 < TinyJIT standalone 13.611 < Python 33.185 < Go 227.456
  < C 475.914 < Rust 1400.070 s。
- 总内存排名：LuaJIT 258.28 < Lua 5.4 290.80 < TinyJIT shared 372.11
  < Bun 1473.59 < Node 2017.82 < TinyJIT standalone 2520.00 < Python 9840.03
  < Go 11102.83 < C 22088.91 < Rust 31938.62 MiB。
- 纯 30-run 阶段 C/Rust/Go 仍最快最小（CPU 0.138/0.180/0.203 s，sum RSS
  43.23/74.94/111.31 MiB）；一旦每个 script/input 都必须重新编译，30 次编译器
  CPU/RSS 远大于 runtime 本身。
- TinyJIT shared 相对 standalone：30-run CPU **-78.4%**、wall **-58.1%**、
  sum RSS **-85.2%**、client median RSS **-88.4%**；共享 artifact
  3,686,336 B，30 个 client 中 29 hit + 1 miss compile，每 runtime 只 JIT
  167/5003 个函数（`jit_code=2,228,520 B`、`jit_map=2,736,128 B`、
  `tracked=6,871,364 B`）。

### 12.4 KMP-5000 whole-flow same-function（最新，2026-12-26 重跑）

来源：`bench/results/kmp5000_flow_same_function_all.md`（基线 9 语言来自
`kmp5000_flow_same_function.json`，TinyJIT 全优化模式来自
`kmp5000_flow_same_function_tinyjit.json`）。

配置：每个 package 5000 函数，30 个并发 client，每个执行 166/167 次
`kmp_000`（合计 5000 次调用），`repeats=1`,`text-len=4096`；不同 client 使用
不同 text/pattern 输入但调用同一个函数。TinyJIT 开启完整优化：`--cache-socket`、
lazy ARM64 JIT、Scheme C 共享 native code + 共享 STPK、module artifact cache
+ singleflight、sparse runtime/feedback 表、compact AST、fast local-daemon
verification。

| 实现 | flow wall (s) | CPU total (s) | CPU avg/task (s) | CPU maxT (s) | CPU maxP (s) | peakMem (MiB) | avgConcM (MiB) | totalMem (MiB) | avgM/task (MiB) | maxProcM (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| C (clang -O3) | 21.500 | 18.826 | 0.628 | 0.143 | 15.060 | 1232.84 | 283.46 | 2167.56 | 72.25 | 742.47 |
| Rust (rustc -O) | 49.008 | 50.861 | 1.695 | 0.334 | 41.869 | 4200.27 | 708.75 | 4951.25 | 165.04 | 1277.38 |
| Go 1.22.4 | 28.672 | 163.808 | 5.460 | 6.408 | 6.399 | 6891.61 | 2772.35 | 7268.33 | 242.28 | 366.73 |
| Zig 0.15.2 | 25.952 | 27.432 | 0.914 | 0.324 | 19.015 | 2996.91 | 548.42 | 5373.52 | 179.12 | 1257.70 |
| Bun 1.1.21 | 0.423 | 2.321 | 0.077 | 0.089 | 0.089 | 999.88 | 558.90 | 1309.89 | 43.66 | 46.19 |
| Node.js 24.8.0 | 0.411 | 3.071 | 0.102 | 0.116 | 0.116 | 1581.56 | 871.72 | 1845.25 | 61.51 | 61.91 |
| Lua 5.4.6 (source) | 0.385 | 2.973 | 0.099 | 0.106 | 0.106 | 189.16 | 116.44 | 290.91 | 9.70 | 9.86 |
| LuaJIT 2.1 (source) | **0.236** | 1.422 | 0.047 | 0.057 | 0.057 | **46.88** | **14.01** | 223.28 | 7.44 | 7.56 |
| Python 3.12 (source) | 6.742 | 36.141 | 1.205 | 1.276 | 1.276 | 8836.42 | 5969.96 | 9255.56 | 308.52 | 328.56 |
| **TinyJIT shared cache+JIT** | **0.340** | **0.942** | **0.031** | **0.028** | **0.214** | **98.06** | **62.17** | **123.19** | **4.11** | **53.92** |

> `peakMem` 是每 5 ms 采样所有活跃进程树 RSS 之和的最大值；`totalMem` 是
> 所有进程 `ru_maxrss` 总和；两者对共享页按进程重复计数，是上界。

TinyJIT 细节：

```text
artifact cache: misses=1 hits=29 compiles=1 entries=1 bytes=3,511,280
JIT code cache: hits=87 misses=4 puts=4 evictions=0 entries=4 bytes=50,504
daemon CPU=0.214 s; wait4 daemon RSS=53.92 MiB
flow wall=0.340 s; CPU_tot=0.942 s; peakMem=98.06 MiB;
avgConcM=62.17 MiB; totMem=123.19 MiB
```

排名：TinyJIT 是 **CPU total 第 1**（0.942 s）和 **totalMem 第 1**
（123.19 MiB）；wall 第 2（仅慢于 LuaJIT 0.236 s）；peakMem 与 avgConcM
第 2（LuaJIT 46.88 / 14.01）；`totalMem` 比 LuaJIT 低约 **45%**，比 C 低
**17.6x**，比 C 的 CPU 低 **20.0x**。

与 `KMP5000_FLOW.md` 中 Phase A/B 复测（`0.338 s / 0.955 s / 97.89 MiB /
123.42 MiB`）相比，本轮重跑差异在 1–2% 内，属于正常波动；两个文件记录的是
同一份全优化代码。

Phase A/B 优化前→后（同 workload）：

| 指标 | 优化前 | Phase A/B 后 |
| --- | ---: | ---: |
| flow wall | 0.641 s | 0.338 s |
| CPU total | 2.635 s | 0.955 s（-63.8%） |
| peakMem | 254.4 MiB | 97.9 MiB（-61.5%） |
| totalMem | 267.8 MiB | 123.4 MiB（-53.9%） |
| JIT cache | 53 hits / 7 misses / 7 puts / 6 entries / 85,992 B | 87 hits / 4 misses / 4 puts / 4 entries / 50,504 B |

### 12.5 KMP-5000 raw 变体（`--raw-kmp`）

同一 KMP-5000 whole-flow same-function workload（Phase A/B rerun）：

| 实现 | flow wall (s) | CPU_tot (s) | peakMem (MiB) | avgConcM (MiB) | totMem (MiB) | avgM/task (MiB) | maxProcM (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| TinyJIT standalone（`byte_array/int_array`） | 0.958 | 7.569 | 1821.42 | 1342.29 | 1843.92 | 61.46 | 62.83 |
| TinyJIT standalone（纯 `raw_slice`） | 2.296 | 16.183 | 2915.38 | 2132.11 | 2937.28 | 97.91 | 99.58 |
| TinyJIT standalone（`raw_ptr` + 预分配） | 1.218 | 6.477 | 1841.94 | 1035.46 | 1874.61 | 62.49 | 63.91 |
| TinyJIT shared（`byte_array/int_array`） | 0.338 | 0.955 | 97.89 | 62.77 | 123.42 | 4.11 | 53.75 |
| TinyJIT shared（纯 `raw_slice`） | 0.767 | 2.837 | 271.92 | 166.14 | 287.09 | 9.57 | 97.08 |
| **TinyJIT shared（`raw_ptr` + 预分配）** | **0.308** | **1.012** | **100.39** | **59.77** | **125.53** | **4.18** | **56.27** |

说明：

- 纯 `raw_slice` 每次调用都 `raw_alloc<int>`/`raw_free_memory` 并带 slice
  bounds guard，因此明显更慢。
- 优化版 `raw_ptr` + 预分配让 worker 每个 job 只分配一次 raw text/pattern/
  prefix 缓冲，在 166/167 次调用之外只做一次 `raw_ptr_of`；JIT loop
  specialization 扩展到最多 4 个 raw root（`x13/x15`、第三根 `x17`、其余
  放函数帧尾部 16 B spill 区）。
- 相对 `byte_array/int_array` shared：wall **-8.9%**（0.308 vs 0.338 s）、
  CPU +6.0%、totMem +1.7%；artifact 3,641,544 B，JIT code cache
  43,208 B（4 entries，87 hits / 4 misses），单 client heap peak 约 1,296 B。

### 12.6 KMP-5000 C / Zig / Go / Rust compile-vs-run 拆分

![C/Zig/Rust/Go run-only vs compile+run](TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png)

来源：`bench/results/kmp5000_flow_c_zig_go_rust_compile_vs_run.md`（2026-12-26
重跑，同一 same-function 配置；`kmp5000_flow.py` 新增**纯 run-only 阶段**：
30 个已构建 task binary 并发运行、无编译器进程活跃）。
`compile_cpu_total_s` = package build CPU + 30 个 task 的 compile/link CPU；
`run-only` 只统计 30 个运行进程；`compile+run` 为包含构建/编译/运行的完整流程。

| 语言 | package build CPU (s) | 30 task compile CPU (s) | compile CPU total (s) | **run-only CPU (s)** | run-only / task (s) | **compile+run flow CPU (s)** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| C (clang -O3) | 14.414 | 3.473 | **17.887** | **0.122** | 0.0041 | 18.056 |
| Zig 0.15.2 | 19.472 | 8.005 | **27.477** | **0.117** | 0.0039 | 27.647 |
| Rust (rustc -O) | 41.841 | 8.209 | **50.050** | **0.122** | 0.0041 | 50.247 |
| Go 1.22.4 | 6.196 | 157.196 | **163.393** | **0.163** | 0.0054 | 163.636 |

| 语言 | compile RSS sum (MiB) | **run-only total mem (MiB)** | **compile+run total mem (MiB)** | compile+run peak conc. (MiB) | run-only max process RSS (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| C | 2,138.02 | **40.30** | **2,178.36** | 939.28 | 1.36 |
| Zig | 4,856.97 | **41.92** | **4,898.91** | 2,950.67 | 1.41 |
| Rust | 4,927.39 | **45.28** | **4,972.69** | 4,658.11 | 1.52 |
| Go | 7,302.89 | **107.11** | **7,412.56** | 6,944.34 | 3.69 |

| 语言 | compile+run / run-only CPU | compile+run / run-only total memory | TinyJIT full-flow 相对 compile+run 的优势（CPU / 总内存） |
| --- | ---: | ---: | ---: |
| C | **148.1x** | **54.1x** | **19.17x / 17.68x** |
| Zig | **235.5x** | **116.9x** | **29.36x / 39.77x** |
| Rust | **411.1x** | **109.8x** | **53.36x / 40.37x** |
| Go | **1001.5x** | **69.2x** | **173.78x / 60.17x** |

结论：

- 30 个 task 的纯 run-only CPU 仅 **0.117–0.163 s**；编译 CPU 是它的
  **146.8x（C）、234.0x（Zig）、409.5x（Rust）、1000.0x（Go）**，占整个
  flow CPU 的 **99.07% / 99.38% / 99.61% / 99.85%**。
- run-only 总内存仅 **40.30–107.11 MiB**，compile+run 升至
  **2,178.36–7,412.56 MiB**（**54.1–116.9x**）；编译+运行峰值并发内存
  939.28–6,944.34 MiB，而 TinyJIT 全流程峰值仅 **98.06 MiB**、总内存
  **123.19 MiB**。
- 仅运行时原生 binary 确实更快更省（比 TinyJIT 全流程 CPU 低 5.76–8.02x、
  总内存低 1.15–3.06x）；但完整编译+运行流程比 TinyJIT 全流程高
  **19.17–173.78x CPU / 17.68–60.17x 总内存**。详细拆分见
  [tinyjit_advantage_compile_vs_run.md](results/tinyjit_advantage_compile_vs_run.md)。

---

## 13. Startup / Zygote IPC / `tinyjit-ipc-cli` / temp 文件 I/O

### 13.1 读本机信息 + 读取 `/etc/hosts` 的简单程序

来源：[STARTUP.md](STARTUP.md)。每项预热 2 次，测 30 次；冷启动包含 Python
`subprocess` 固定成本；TinyJIT Zygote IPC 由常驻 Python 客户端通过 Unix
socket 直连，不启动新 OS 进程。

| 实现 | 最好 (ms) | 中位数 (ms) | 平均 (ms) |
| --- | ---: | ---: | ---: |
| **TinyJIT Zygote IPC** | **0.433** | **0.519** | **0.528** |
| TinyJIT cold process | 3.673 | 4.170 | 4.165 |
| TinyJIT Zygote CLI（`tj --zygote-call`） | 4.529 | 5.050 | 5.311 |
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

要点：noop 0.498 ms 与完整任务 0.519 ms 只差约 0.02 ms，说明固定成本几乎
全在 accept + fork + COW + 退出 + socket 往返；Zygote IPC 比冷启动快约
8x、比 C/C++/Rust 冷进程快约 6x；`tj --zygote-call` 因每次启动完整 `tj`
客户端反而约 5.05 ms，不适合每次 shell 调用。

### 13.2 `tinyjit-ipc-cli`（极薄 Zygote 客户端，34,240 B）

来源：[IPC_CLI.md](IPC_CLI.md)。100 次交错随机执行，含 Python `subprocess`
固定开销；服务端调用空任务 `noop_task()`。

| 路径 | 最好 (ms) | 中位数 (ms) | P90 (ms) | 平均 (ms) |
| --- | ---: | ---: | ---: | ---: |
| `/usr/bin/true` 基线 | 2.246 | 2.814 | 3.384 | 2.869 |
| `tinyjit-ipc-cli --version` | 2.838 | 3.532 | 4.167 | 3.574 |
| **`tinyjit-ipc-cli SOCKET noop_task`** | **3.481** | **4.081** | **4.722** | **4.155** |
| `TINYJIT_SOCKET=SOCKET tinyjit-ipc-cli noop_task` | 3.346 | 4.086 | 4.770 | 4.156 |
| `tj --zygote-call SOCKET noop_task` | 4.149 | 4.766 | 5.520 | 4.898 |
| 常驻 Python 宿主直连 IPC | 0.383 | **0.591** | 0.751 | 0.602 |

要点：`tinyjit-ipc-cli` 中位比完整 `tj` 客户端快 **0.68 ms（约 14%）**，
仅比最小动态链接 C 空进程 `/usr/bin/true` 高约 0.8–1.2 ms；常驻宿主直连
仍是亚毫秒级最低延迟路径。

### 13.3 temp：启动 + 100 次随机数文件写读

来源：[temp/RESULTS.md](../temp/RESULTS.md)（驱动 `temp/benchmark.py`）。
每次运行 100 轮：生成 `0..999999` 随机整数 → 写入 `temp/state.txt` →
立即读回并校验 → 输出 `ok 100`；每次 write/read 都重新 open/close 文件。
每项预热 2 次，测 25 次；TinyJIT IPC 为常驻父进程通过 Unix socket 服务
（`accept + fork + 子进程执行 + IPC`），不启动新的 `tj` 客户端进程。

| 实现 | 最好 (ms) | 中位数 (ms) | 平均 (ms) | 峰值 RSS (MiB) |
| --- | ---: | ---: | ---: | ---: |
| **TinyJIT IPC** | **8.241** | **8.664** | **8.725** | **1.61**（常驻父进程） |
| C++ (clang++ -O2) | 11.202 | 13.206 | 13.290 | **1.42** |
| Rust (rustc -O) | 10.862 | 12.156 | 12.157 | 1.56 |
| Go | 11.261 | 12.874 | 13.019 | 3.83 |
| Python | 41.385 | 43.725 | 44.355 | 15.67 |
| Node.js | 46.943 | 49.659 | 50.164 | 42.89 |
| Bun | 26.257 | 27.421 | 27.804 | 26.84 |
| QuickJS | 12.136 | 13.132 | 13.152 | 2.14 |
| TinyJIT cold（参考） | 11.438 | 12.799 | 13.115 | 1.92 |

要点：TinyJIT IPC 中位比 C++ 快约 **1.52x**、Rust **1.40x**、Go **1.49x**、
QuickJS **1.52x**，比 Bun/Python/Node 快 **3–6x**；约 6–8 ms 主要是
200 次文件 open/read/write/close 和 fork/COW 固定成本，因此相对编译语言
优势被 I/O 稀释到约 1.4–1.5x；RSS 方面 IPC 父进程 1.61 MiB 只略高于
C++（1.42）/Rust（1.56），低于 QuickJS（2.14）、Python（15.67）、
Bun（26.84）、Node（42.89），且 fork 子进程通过 COW 共享父进程只读页，
多任务并发时物理内存不按子进程数线性增长。

---

## 14. 与 dkvilo/tinyjit 的对比

来源：[DKVILO_COMPARE.md](DKVILO_COMPARE.md)。`dkvilo/tinyjit` 是约
1,000 行的单头文件 ARM64 指令发射/JIT 汇编库，没有语言前端、字节码、
解释器、值模型、对象、调用栈、堆或 GC，不能直接跑 binarytrees。

可共同表达的最小循环微基准：外层 10,000 × 内层 20,000（2 亿次迭代），
内层 `sum += i; i++`。

| 指标 | dkvilo/tinyjit（C API 手写发射） | 我们的 TinyJIT（`.tj` 语言 + JIT） |
| --- | ---: | ---: |
| 2 亿次循环执行 | **65.6 ms**（仅 `jit_execute_int`） | 1.12 s（完整进程） |
| 编译/发射 | 0.001 ms（17 条指令；68 B） | 984 B native code |
| 可执行内存 | 4 KiB `mmap` 请求 | 1 个 16 KiB 页映射 |
| 进程峰值 RSS | 1.39 MiB | 1.54 MiB |
| 堆/GC | 无 | 该循环 0 B 堆、0 次 GC |

结论：手写循环快约 17x 是“通用语言 JIT vs 手写最优寄存器循环”的正常差距；
两者在无对象无 GC 的循环上 RSS 都在 1.4–1.5 MiB。此外 dkvilo 上游示例存在
未绑定 forward label 导致无限循环、backward 分支偏移少一条指令、`cmp` 未
支持 `XZR`、JIT 函数不保存 callee-saved 寄存器等缺陷（均记录在原报告）。

---

## 15. 跨 Benchmark 结论

### 15.1 内存

- **TinyJIT 的 RSS 稳定处于最低或次低**：raw BinaryTrees（3.30/10.39 MiB）、
  JSON SerDe（9.4/77.6 MiB）、HTTP Server（1.8/1.9 MiB）、LRU（1.7 MiB）、
  Matrix（7.9 MiB）、NSieve（11.7/40.9 MiB，低于 C/Rust/Go 的大数组实测
  RSS）都印证了 4 B tagged value + 4 B cell 堆 + 紧凑对象布局 + 按需/延迟
  分配 + 非移动 GC 的效果。
- 与 QuickJS 的典型差距：BinaryTrees raw 输入 18 RSS 低 **22.2x**、时间快
  **5.0x**；NSieve 12 RSS 低约 **1.25x**、时间快 **2.3x**；Mandelbrot 1000
  RSS 更低（2.2 vs 2.5 MiB）且快 **11.8x**；LRU 3M RSS 更低（1.70 vs
  2.23 MiB）且快 **1.66x**。具体每次对比的数值见各节。
- 对 C++/Rust 的例外：Mandelbrot / NSieve / Matrix / MerkleTrees 的
  数据布局或位压缩更省内存（C++ `vector<bool>` 7.5 MiB、Matrix C++ 5.6
  MiB、Mandelbrot C/C++ 4.4 MiB、MerkleTrees Rust 27.0 MiB）；TinyJIT
  的优势是动态语言运行时里最低，并在 raw BinaryTrees / JSON SerDe /
  HTTP Server 上达到甚至低于编译语言的峰值 RSS。

### 15.2 速度

- **明显快于**：CPython（约 1.6–13x 视负载）、Ruby、Lua 5.4、QuickJS（2.3–11.8x
  视负载）；在 HTTP Server 上和 Go/Bun 同档，快于 Python/Node。
- **明显慢于 AOT 编译语言的纯计算**：NSieve 慢 C/C++/Rust/Go 约 6.6–12.8x；
  Matrix 慢 C++/Rust 约 20.5x；MerkleTrees 慢 C++/Rust 约 3.0x；
  Mandelbrot 慢 C 约 2.1x（输入 1000）；K-Nucleotide 慢 Rust/C++ 约
  6.0–8.5x。这些差距主要来自通用 tagged value、数组/对象访问 helper、
  类型 guard 与寄存器分配/内联的取舍。
- **已反超/追平**：BinaryTrees raw 比 C++ 快 1.20–1.22x、比 Rust 快
  1.12–1.13x（同轮）；JSON SerDe `sample 5000` 本地最快；HTTP Server
  接近 Rust；KMP-5000 whole-flow 总 CPU 第一。
- **对 LuaJIT**：LuaJIT 在 KMP-5000 flow 的 wall（0.236 vs 0.340 s）和
  peak concurrent memory（46.88 vs 98.06 MiB）上更优，适合短时、单函数、
  低并发的场景；TinyJIT 在总额 CPU（0.942 vs 1.422 s）、总进程内存
  （123.19 vs 223.28 MiB）和可预测的编译/缓存模型上更优，且提供完整语言
  运行时与共享 JIT native code。

### 15.3 JIT 相对自身解释器的提速

| Benchmark | 解释器 | JIT | 加速 |
| --- | ---: | ---: | ---: |
| BinaryTrees GC object（15 / 18） | 0.65 / 6.99 s | 0.20 / 2.16 s | 3.25x / 3.24x |
| BinaryTrees raw（15 / 18） | 1.88 / 18.94 s | 0.15 / 1.57 s | 12.5x / 12.1x |
| NSieve（10 / 12） | 2790.3 / 11380.6 ms | 615.9 / 2594.7 ms | 4.53x / 4.39x |
| Mandelbrot（1000） | 11574.4 ms | 135.8 ms | 85.2x |
| MerkleTrees（15 / 17） | 1.29 / 6.15 s | 0.64 / 2.92 s | 2.02x / 2.11x |
| Matrix（N=512） | 8.98 s | 1.85 s | 4.85x |
| JSON SerDe（sample 5000 / canada 15） | 40 / 670 ms | 40 / 660 ms | 1.0x / 1.02x（C builtin 主导） |
| HTTP Server（500 / 3000） | 0.01 / 0.13 s | 0.02 / 0.10 s | 噪声 / 1.3x（syscall 主导） |
| NBody（1000，当前） | 30.0 ms | 30.0 ms | 1.0x（builtin/装箱主导） |

### 15.4 Shared cache / JIT code cache 收益

| 对比 | CPU | wall | 内存 |
| --- | ---: | ---: | ---: |
| KMP-100：shared vs standalone | -2.5% | +3.4% | sum RSS -7.6%，max -8.3% |
| KMP-500：shared vs standalone | -29.7% | -31.6% | sum RSS -70.2%，client median -70.8% |
| KMP-5000 exact：shared vs standalone | -78.4% | -58.1% | sum RSS -85.2%，median -88.4% |
| KMP-5000 flow：shared vs standalone | -87.4% | -64.7% | peakMem -94.6%，totMem -93.3%，avgConcM -95.3% |
| KMP-5000 flow：Phase A/B vs 优化前 | -63.8% | -47.3%（0.641→0.338） | peakMem -61.5%，totMem -53.9% |

### 15.5 编译 vs 运行

- 纯 run-only 阶段，C/Zig/Go/Rust 的 30 个并发 task 都很快（0.117–0.163 s CPU，
  单进程峰值 RSS 1.36–3.69 MiB）；TinyJIT 30 个 client 自身运行 CPU 也仅
  约 0.031 s/task 量级（含 JIT 命中）。
- 整个流程含构建/编译时，编译语言总 CPU 为 18.056–163.636 s，编译器峰值 RSS
  364–1,279 MiB（compile+run 峰值并发内存 939–6,944 MiB），30 次独立重编译
  更会放大到 110–475 s CPU 和 11–22 GiB
  编译 RSS sum（`KMP5000.md`）；TinyJIT shared cache 只有一次 daemon
  编译（约 50,504 B JIT blob + 3.51 MB artifact），因此在 whole-flow 的
  CPU 与内存总量上占优。

### 15.6 运行时自测微基准（非跨语言）

来源：`README.md` 的“实测内存 / JIT 概览”与 `make bench`（`bench/bench.py`），
是 TinyJIT 自身的回归参考，不与上面的跨语言排名混用。

| 工作负载 | 解释器 (ms) | JIT (ms) | 加速 | JIT code | 栈峰值 | 堆容量 | GC |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `fib(28)` 递归 | 40.6 | 10.1 | 4.01x | 944 B | 796 B | 0 B | 0 |
| 3M 迭代循环 | 121.7 | 44.2 | 2.75x | 928 B | 32 B | 0 B | 0 |
| 30k alloc/churn | 10.4 | 8.5 | 1.23x | 2,520 B | 72 B | 256 B | 7,499 |

- 10 次迭代冷循环：**0 B mapped、0 B native code**（默认阈值 64 不触发 JIT）；
  热 3M 循环：16,384 B 映射、928 B native code。
- `--gc-end` 后 churn：120,001 次分配、7,500 次 GC，最终存活仅 8 B、堆容量
  256 B、GC aux 峰值 384 B、值栈峰值 72 B。
- `bench/layout.tj`：100 整数数组 404 B（4 + 100×4）、30 字段对象 184 B
  （4 + 30×6）、10 个 20 字节字符串 240 B（10×(4+20)），合计堆 payload
  **828 B**（207 cells），堆容量 964 B，值栈峰值 404 B，JIT 映射 0 B。

---

## 16. 口径、限制与不可直接比较项

1. **不同轮次/不同代码版本**：本汇总整合同一台 M1 Pro 上多轮实验结果，
   并非“同一次运行全部语言”。例如 BinaryTrees 有 raw JIT 轮、GC 对象广覆盖
   轮、9 配置复测轮；KMP 有 100/500/5000/flow 四代不同设计。对比时以每节
   标明的轮次为准。
   较早轮次的报告（Matrix / MerkleTrees / JSON SerDe / LRU / K-Nucleotide /
   HTTP Server / BinaryTrees GC 等）反映的是各自保存时的代码与口径；
   README 当前的 JIT 概览还记录了后续加入的优化（f64 循环提升、raw fast
   path、普通数组与 1–4 字段对象内联、Scheme C 共享 JIT 代码等）。除
   KMP-5000 flow 外，这些题目未在最新代码上全部重跑，因此其时间应理解为
   **历史轮次成绩**，瓶颈描述也对应当时代码；最新代码上的 KMP-5000 flow
   见 `bench/results/`。
2. **单位**：`MB`/`MiB` 在各源报告中有混写；本文统一写 MiB，数值沿用源报告
   的舍入结果，跨表 1–2% 的差异不应被解读为性能变化。
3. **RSS 计数**：`ru_maxrss` / `/usr/bin/time -l` 的 peak RSS 对共享库、共享
   artifact、`mmap(MAP_SHARED)` 页按进程重复计数；KMP 的 `sum peak RSS` /
   `totalMem` 是上界；KMP-5000 flow 的 `peakMem` 是每 5 ms 采样活跃进程树
   RSS 之和的最大值，`avgConcM` 是时间加权平均。
4. **算法/实现不等价处**：
   - BinaryTrees raw 使用 `raw_ptr/raw_slice` 非 GC arena，与 GC 对象实现
     不是同一内存模型；raw 结果只在 raw 模式间对比。
   - LRU TinyJIT 使用直接索引数组 + 双向链表（利用 key 范围），其他语言
     使用哈希表/`OrderedDict`。
   - HTTP Server TinyJIT 并发窗口固定 128，其他实现常一次挂起全部 n 个
     连接；且主要成本在网络 syscall。
   - JSON SerDe 的 TinyJIT 使用 C runtime 的 `json_parse`/
     `json_stringify`/`md5_hex`，`canada 15` 甚至低于 JIT 阈值不生成 native
     code；其性能更多反映 builtin 实现。
   - Matrix 是自包含题目，不是 PLB 官方 benchmark。
   - NBody 没有保留多语言对比表；只给出 TinyJIT-only 记录，不编造其他语言
     数字。
   - 编译语言（C/C++/Rust/Go/Zig/Java/C#）默认表为 AOT 预编译运行，
     **只有 KMP-500/KMP-5000 表显式计入编译时间与编译器 RSS**；其他
     benchmark 只统计运行时间与运行 RSS。
   - 解释型语言（LuaJIT/Python/Lua）在 KMP-5000 中禁用预编译
     bytecode/`.pyc`/`luac`，从源码加载。
   - Mandelbrot 本地对比使用等价标量实现（无 SIMD/OpenMP），与 PLB 网站
     上带 SIMD 的提交不同。
5. **硬件不同**：PLB 网站 2025-08-01 数据生成于 AMD EPYC 7763（x86_64，
   4 核），只作为各详细报告里的“参考”，不与 M1 Pro 本机秒数直接排名。
6. **测量精度**：小输入（JSON sample、HTTP 500、NBody 1000）受调度/启动
   噪声影响，最好值可能小于 10 ms 粒度；KMP flow 的 30 并发结果存在
   1–2% 轮次波动（如 0.338 vs 0.340 s）。

---

## 17. 原始报告与数据索引

### 详细报告

- [BINARYTREES.md](BINARYTREES.md)
- [NSIEVE.md](NSIEVE.md)
- [MANDELBROT.md](MANDELBROT.md)
- [MERKLETREES.md](MERKLETREES.md)
- [MATRIX.md](MATRIX.md)
- [JSON_SERDE.md](JSON_SERDE.md)
- [LRU.md](LRU.md)
- [KNUCLEOTIDE.md](KNUCLEOTIDE.md)
- [HTTP_SERVER.md](HTTP_SERVER.md)
- [KMP.md](KMP.md)
- [KMP500.md](KMP500.md)
- [KMP5000.md](KMP5000.md)
- [KMP5000_FLOW.md](KMP5000_FLOW.md)
- [STARTUP.md](STARTUP.md)
- [IPC_CLI.md](IPC_CLI.md)
- [temp/RESULTS.md](../temp/RESULTS.md)
- [DKVILO_COMPARE.md](DKVILO_COMPARE.md)
- [TINYJIT_ADVANTAGE.md](TINYJIT_ADVANTAGE.md) — 一对一 Memory & CPU 对比报告
- [TINYJIT_ADVANTAGE.png](TINYJIT_ADVANTAGE.png) / [TINYJIT_ADVANTAGE.svg](TINYJIT_ADVANTAGE.svg) — 三联对比图
- [TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png](TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png) /
  [.svg](TINYJIT_ADVANTAGE_COMPILE_VS_RUN.svg) — C/Zig/Rust/Go run-only vs compile+run 对比图
- BinaryTrees 峰值内存图：[BENCHMARK_MEMORY_SUMMARY.png](BENCHMARK_MEMORY_SUMMARY.png)
- 运行时自测：[bench.py](bench.py)、[layout.tj](layout.tj)（`make bench`）
- 历史原版 `tj` vs `preview_1` 回归表（binarytrees / nsieve / nbody /
  merkletrees / lru / matrix）：[docs/PREVIEW_1.md](../docs/PREVIEW_1.md)

### 最新机器可读数据

- [bench/results/README.md](results/README.md) — 数据目录说明与复现命令
- [bench/results/environment.json](results/environment.json) — 主机与工具链版本
- [bench/results/kmp5000_flow_same_function_all.md](results/kmp5000_flow_same_function_all.md)
  / `.csv` / 基线 `.json` + `.md` + `.csv` + TinyJIT `.json`
- [bench/results/kmp5000_flow_c_zig_go_rust_compile_vs_run.md](results/kmp5000_flow_c_zig_go_rust_compile_vs_run.md)
  / `.csv` / `.json`
- [bench/results/tinyjit_advantage_kmp5000_flow.md](results/tinyjit_advantage_kmp5000_flow.md)
  / `.csv` / `.json` — 由 [bench/tinyjit_advantage.py](tinyjit_advantage.py) 生成
- [bench/results/tinyjit_advantage_compile_vs_run.md](results/tinyjit_advantage_compile_vs_run.md)
  / `.csv` / `.json` — C/Zig/Rust/Go run-only vs compile+run 详细数据

### 复现入口

```sh
cd preview_1
make -j4
make test

# 经典 benchmark（各脚本会调用对应语言并校验输出）
make binarytrees
make nsieve          # 或 python3 bench/nsieve_compare.py
make mandelbrot      # 或 python3 bench/mandelbrot_compare.py --inputs 1000 --runs 3
make merkletrees
make matrix
make nbody
make json-serde
make lru
make knucleotide
make http-server

# KMP 系列
make kmp
make kmp500
make kmp5000
make kmp5000-recompile
make kmp5000-flow

# Startup / IPC
python3 bench/startup_compare.py --runs 30
python3 bench/ipc_cli_compare.py --runs 100
python3 temp/benchmark.py --runs 25

# 本轮 KMP-5000 whole-flow 重跑
python3 bench/kmp5000_flow.py \
  --functions 5000 --runtimes 30 --per-runtime 167 \
  --repeats 1 --text-len 4096 --workload same-function \
  --languages c,rust,go,bun,node,lua,luajit,python,zig \
  --json-out bench/results/kmp5000_flow_same_function.json

python3 bench/kmp5000_flow.py \
  --functions 5000 --runtimes 30 --per-runtime 167 \
  --repeats 1 --text-len 4096 --workload same-function \
  --languages tinyjit-cache \
  --json-out bench/results/kmp5000_flow_same_function_tinyjit.json

# C/Zig/Go/Rust compile-vs-run 拆分
python3 bench/kmp5000_flow.py \
  --functions 5000 --runtimes 30 --per-runtime 167 \
  --repeats 1 --text-len 4096 --workload same-function \
  --languages c,zig,go,rust \
  --json-out bench/results/kmp5000_flow_c_zig_go_rust_compile_vs_run.json

# 生成 TinyJIT Advantage Benchmark 一对一表格 + 三联图
python3 bench/tinyjit_advantage.py
```
