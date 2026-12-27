# binarytrees benchmark 对比

题目与测试参数来自
[Programming Language Benchmarks — binarytrees](https://programming-language-benchmarks.vercel.app/problem/binarytrees)
和其仓库的 `bench/bench.yaml`：

- 正式测试输入：`15`、`18`
- 单元测试输入：`6`、`10`（TinyJIT 的 `10` 已加入 `tests/cases/13_binarytrees_10.tj`）
- 算法：`make_tree` / `check_tree`，包含 stretch tree、long-lived tree，以及
  `iterations = 2^(max_depth - depth + 4)` 的树循环

TinyJIT 实现位于 `bench/binarytrees_15.tj`、`bench/binarytrees_18.tj`，输出已分别与仓库中的
Node `1.js`、Python `1.py` 对比一致（`15`、`18` 以及官方 `6_out`、`10_out`）。

## 内存总结图（English labels）

下图汇总 Apple M1 Pro / macOS 26.5 arm64 上 BinaryTrees depth 15 与 depth 18 的
peak RSS；TinyJIT 使用 `raw_ptr/raw_slice`（非 GC raw arena）JIT 模式，在两组
已测输入中均为最低峰值内存。生成脚本：`bench/benchmark_memory_summary.py`。

![BinaryTrees peak RSS comparison](BENCHMARK_MEMORY_SUMMARY.png)

## Raw memory（`raw_ptr` / `raw_slice`）版本对比

新增 `bench/binarytrees_raw_15.tj`、`bench/binarytrees_raw_18.tj`：不再为每个树节点分配
GC 对象，而是用 `raw_alloc<int>` 一次性分配非 GC arena，`raw_ptr_of` 得到
`raw_ptr<int>` 视图：

- arena slot 0 保存 bump allocator 的 top index；
- 每个节点占用两个 `int` 槽（`left`/`right` 子节点下标，0 表示 nil）；
- stretch tree 使用整块 arena；
- long-lived tree 建好后记录 `preserved_top`，每一棵临时树从该位置复用 arena、重置
  bump top，避免重复分配/释放；
- 最后用 `raw_free_memory(arena)` 手动释放整块内存。

### 本轮 Raw JIT specialization 优化

在保持 4 B 值槽、16 B raw wrapper、无 per-object 额外元数据的前提下，JIT 增加了：

1. **raw type feedback + guarded loop specialization**
   - `GETIDX/SETIDX/PROP/ADD/SUB` 反馈新增 `0x50 | kind`（raw_ptr）与 `0x60 | kind`
     （raw_slice）；
   - 循环头一次性校验 raw marker、元素 kind、非空地址与 slice 长度，并把 64-bit base
     提升到 `x13/x15`、长度提升到 `w14/w16`；循环体内直接 `base + idx * scale`，
     guard 失败进入 cold deopt 回到解释器。
2. **函数入口 raw wrapper 解码提升**
   - `check_tree(base, node)` 这类热点函数在入口一次性把参数 `base` 解码为
     `x22`（64-bit 地址）、`w23`（slice 长度）、`w24`（valid），函数体内所有 raw
     访问复用；失败时 `w24=0` 自动回退普通 cold helper；只在实际使用时保存/恢复
     `x22..x24`（24 B）。
3. **`(p + off)[idx]` 融合，消除临时 raw_ptr wrapper 分配**
   - 对 `ADD tmp, raw_ptr, off` 紧接单次使用的 `GETIDX/SETIDX ..., tmp, idx` 做
     peephole 融合：直接在 24 B native scratch（base/off/kind/valid）里记录解码结果，
     访问时计算 `base + (off + idx) * scale`，不再调用 `heap_make_raw_ptr`；
   - cold 回退按 `base + off * elem_size` 重建 raw_ptr 再套用 `idx`，保证越界、类型
     错误、宽索引和堆分配失败边与解释器逐字节一致（`tests/cases/52_raw_fused_ptr_arith.tj`）。
4. **扩展内联 raw 元素类型到 2-cell 数值**
   - 现在内联支持 `int/i8/i16/u8/u16/i32/u32/f32` 八种元素；
     `i32/u32/f32` 读取时复用 `small_free2` 或 young bump 内联分配 2-cell
     `HJ_I32/HJ_U32/HJ_F32` 对象，写入时直接解包匹配类型的值；
   - `i64/u64/f64`、越界/null/负索引/宽索引、写值类型不匹配仍走 cold helper。
5. **调用约定与寄存器分配**
   - IR 线性扫描寄存器分配使用 `x9..x15`；跨 `OP_CALL` 且使用次数 >= 8 的区间分配
     `x25..x28`（callee-saved，按需在 prologue/epilogue 保存），直接调用前后 spill/
     reload 活跃寄存器；
   - identity/常量叶子函数在调用点直接内联，不建立 VM/native frame；
   - VM frame nil-fill 使用成对 `STP W` 写两个槽；可能保留 stale GC root 的
     skip-nilfill 分析已禁用，确保 GC 根集合安全。
6. **Native fast recursive entry（寄存器传参、摆脱每层 VM frame）**
   - 对“简单、无循环、仅直接 self 递归、raw wrapper 不变、无非堆/无逃逸参数”的
     raw 递归函数（如 `make_tree` / `check_tree`）生成专用入口：
     - normal-ABI boundary thunk（64 B native frame）在入口一次解码 raw wrapper，
       校验其他标量参数非 heap，把一个 wrapper root slot 压入 VM 值栈（满时调用
       `tj_rt_fast_push_root` 扩容），然后以 `w0..w3 = args`、`x22/w23/w24 =
       decoded raw base/len/valid`、`w25 = root slot` 调用内部入口；
     - 内部入口直接使用 **native stack slot 数组**（`x20 = sp + 16`）作为字节码
       局部寄存器，彻底跳过每层递归的 VM callee frame 建立、`vm->sp`/`stack_peak`
       更新与 `stack_cap` 检查；参数经 `w0..w3` 寄存器传递，self-call 直接 `BL`
       内部入口；
     - 每层 native frame 仅 80 B（`nregs=12/13`：16 B 固定区 + 48/64 B 槽），
       内部递归不消费 VM 值栈；
     - 任何 guard 失败、越界、类型不匹配、溢出或除法错误统一走
       `tj_rt_fast_deopt`：把 native 槽拷贝回 VM 栈帧、把 heap-tag 槽（只可能是
       raw wrapper 副本）刷新为 boundary root slot 中的最新 wrapper、然后从当前
       bytecode PC 继续解释执行；调用返回后恢复 ABI（包含 `x22..x25` 的完整 64-bit
       保存/恢复）；
     - 只允许所有分支前向的 DAG（无循环），因此不需要 OSR stub；不支持该模式的函数
       自动保持通用 JIT 路径。

同机（Apple M1 Pro / macOS 26.5 arm64）使用 `/usr/bin/time -l` 计时和 peak RSS；
输入 15 跑 5 次、输入 18 跑 3 次，所有实现 stdout 逐字节一致。C++ 使用
`clang++ -std=c++20 -O3 -DNDEBUG bench/binarytrees.cpp`，Rust 使用
`rustc -O bench/binarytrees.rs`（PLB 5.rs），Bun 1.1.21 / Node.js 24.8.0 运行
`bench/binarytrees_bun.js`，QuickJS 2026-06-04 运行 `bench/binarytrees_quickjs.js`：
重复运行在 150–160 ms（输入 15）/ 1570–1600 ms（输入 18）附近波动，峰值 RSS 稳定
在 3.30–3.34 / 10.39–10.42 MiB。

| 实现 | 输入 15 最好 / 中位 (ms) | 输入 15 峰值 RSS (MiB) | 输入 18 最好 / 中位 (ms) | 输入 18 峰值 RSS (MiB) |
| --- | ---: | ---: | ---: | ---: |
| **TinyJIT raw_ptr/raw_slice（JIT）** | **150.0 / 150.0** | **3.30** | **1570.0 / 1570.0** | **10.39** |
| TinyJIT GC object（JIT baseline） | 230.0 / 230.0 | 5.36 | 2460.0 / 2470.0 | 24.28 |
| C++ clang++ -O3 | 180.0 / 180.0 | 3.36 | 1910.0 / 1910.0 | 17.45 |
| Rust rustc -O | 170.0 / 170.0 | 3.62 | 1750.0 / 1760.0 | 17.69 |
| Bun 1.1.21（JIT） | 60.0 / 60.0 | 67.22 | 570.0 / 570.0 | 151.66 |
| Node.js 24.8.0 | 90.0 / 90.0 | 69.77 | 650.0 / 650.0 | 437.31 |
| QuickJS 2026-06-04 | 700.0 / 700.0 | 27.09 | 7860.0 / 7880.0 | 230.52 |

相对关系和内部统计：

| 指标 | 输入 15 raw | 输入 18 raw |
| --- | ---: | ---: |
| 相对本轮前 raw baseline（230 / 2420 ms） | 1.53x 快 | 1.54x 快 |
| 相对 TinyJIT GC object 时间 | 1.53x 快 | 1.57x 快 |
| 相对 C++ / Rust 时间 | 1.20x / 1.13x 快 | 1.22x / 1.12x 快 |
| 相对 Bun / Node 时间 | 2.50x / 1.67x 慢 | 2.75x / 2.41x 慢 |
| 相对 C++ / Rust 峰值 RSS | 低 1.8% / 8.8% | 低 40.5% / 41.3% |
| 相对 Bun / Node 峰值 RSS | 低 20.4x / 21.1x | 低 14.6x / 42.1x |
| VM 堆历史峰值 | **384 B**（GC object 为 2,998,272 B） | **384 B**（GC object 为 22,855,680 B） |
| VM 堆分配次数 | **60**（GC object 为 6,444,438） | **74**（GC object 为 68,332,276） |
| GC 次数 | **9**（GC object 为 122） | **13**（GC object 为 155） |
| GC 辅助峰值 | 296 B | 296 B |
| JIT 代码 / 映射 | 19,712 B / 32 KiB | 19,712 B / 32 KiB |
| 值栈峰值 | 996 B | 1,148 B |

说明：

- raw arena 大小由最大深度决定：`2 * (max_nodes + 1)` 个 `int`（4 B），输入 15 为
  `2 * 2^17 * 4 B = 1 MiB`，输入 18 为 `2 * 2^20 * 4 B = 8 MiB`；`raw_alloc`
  的内存不在 GC 堆内，因此 JSON 的 VM `heap.peak_capacity_bytes` 只有约 384 B，
  而峰值 RSS 仍包含 arena（输入 18 约 10.41 MiB）。
- raw 版本相对 GC object 版本：输入 15 快 1.53x、RSS 低 38%；输入 18 快 1.57x、
  RSS 低 57%。本轮 native fast recursive entry 后，raw 版本在输入 15/18 上分别比
  C++ 快 1.20x / 1.22x、比 Rust 快 1.13x / 1.12x，同时输入 18 的峰值 RSS 比二者
  低约 40%；相对 Bun/Node 仍慢 1.67–2.75x（都带完整优化 JIT/GC 运行时），但内存低
  14.6–42.1x；相对 QuickJS 快 4.7x / 5.0x、内存低 8.2x / 22.2x。
- raw 版本 `--no-jit` 解释器仍受 cold helper 主导：输入 15 约 1.88 s / 2.83 MiB，
  输入 18 约 18.94 s / 9.84 MiB；JIT raw specialization + native fast recursive
  entry 后相对自身解释器提速约 12.5x（15）/ 12.1x（18）。
- 内部统计：raw JIT 编译函数 5/5、JIT 调用 156（15）/ 160（18），`jit.calls`
  仍为 156 / 160（fast recursive self-call 不再经过 C `vm_call`，所以统计口径不变）；
  堆分配从数百万降到几十次，GC 只剩少量启动/元数据对象触发。
  binarytrees 热点函数内部没有可特化的简单循环，因此 `loop_specs=0`；本轮收益来自
  函数入口 wrapper 解码提升、`raw_ptr` 索引内联、native fast recursive entry
  （raw loop specialization 由 `51_raw_jit_loop_2cell`、
  `54_raw_loop_hoist_fallback` 覆盖）。
- 剩余与 Bun/Node 的 1.7–2.8x 速度差主要来自其多层优化 JIT 会做完整 SSA 寄存器
  分配、内联、去虚拟化和更激进的类型推断；TinyJIT 仍受“4 B tagged value、
  canonical VM 槽 + 按需 deopt、小 native frame”的内存优先约束。相对 C++/Rust，
  native fast recursive entry 已把 raw binarytrees 从慢 1.07–1.16x 反超到快
  1.12–1.22x，同时输入 18 内存低 40%。

## 最新 7 实现复测

同机重跑 QuickJS、Node、Bun、TinyJIT、C++、Rust、Python；每个输入跑 3 次，
取最好 wall time 和最大峰值 RSS，所有输出均与官方 `10_out` / Node 输出校验一致。

| 实现 | 输入 15 时间 | 输入 15 峰值 RSS | 输入 18 时间 | 输入 18 峰值 RSS |
| --- | ---: | ---: | ---: | ---: |
| TinyJIT（默认 JIT） | 0.23 s | 4.8 MB | 2.66 s | 23.8 MB |
| QuickJS 2026-06-04 | 0.71 s | 27.1 MB | 7.81 s | 230.5 MB |
| Node.js 24.8 | 0.10 s | 70.0 MB | 0.68 s | 417.6 MB |
| Bun 1.1.21 | 0.06 s | 67.7 MB | 0.55 s | 162.4 MB |
| C++（`bench/binarytrees.cpp`，`clang++ -O3`） | 0.19 s | 3.4 MB | 1.91 s | 17.5 MB |
| Rust（PLB `5.rs`，`rustc -O`） | 0.18 s | 3.6 MB | 1.78 s | 17.7 MB |
| Python 3.12 | 0.56 s | 19.6 MB | 6.25 s | 47.4 MB |

口径说明：QuickJS/Node/Bun 使用 PLB `1.js` 语义的脚本，`const stretchTree`
在整个 `main` 期间保持引用；TinyJIT、C++、Rust、Python 在打印 stretch tree
校验值后即释放该树。因此 JS 引擎的峰值 RSS 还包含这棵额外存活的树。

## 本次 9 配置复测（M1 Pro / arm64）

同一台 Apple M1 Pro（32 GB，macOS arm64）上重新运行，所有实现使用 PLB
`binarytrees` 的输入 `15` 和 `18`，并对每个输入把全部实现的 stdout 与 Node
校验值逐字节比对，全部一致。版本：Go `1.22.4`（PLB `1.go`）、C++
`clang++ 17 -O3 -DNDEBUG`（`bench/binarytrees.cpp`）、Rust `1.101.0-nightly`
（PLB `5.rs`，`rustc -O`）、Node.js `24.8.0`（PLB `1.js`）、Bun `1.1.21`
（PLB `1.js` 源码及 `bun build --compile --minify` AOT 52 MB 产物）、Python
`3.12.6`（PLB `1.py`）、TinyJIT 默认 JIT 与 `--no-jit` 解释器。

计时使用 Python `perf_counter` 包裹 `/usr/bin/time -l` 子进程（包含进程启动与
运行时初始化）；内存使用 `/usr/bin/time -l` 的 `maximum resident set size`。
输入 15 测 5 次取最好/中位数，输入 18 测 3 次取最好/中位数，内存取多次峰值。

### 输入 15

| 实现 | 最好时间 (ms) | 中位数 (ms) | 峰值 RSS (MB) | 相对 TinyJIT 时间 | 相对 TinyJIT 内存 |
| --- | ---: | ---: | ---: | ---: | ---: |
| TinyJIT（JIT） | 233.3 | 234.8 | 4.9 | 1.00x | 1.00x |
| TinyJIT（`--no-jit`） | 784.7 | 789.0 | 4.8 | 3.36x 慢 | 0.98x |
| Go 1.22.4 | 170.1 | 173.5 | 11.5 | 1.37x 快 | 2.35x |
| C++ clang++ -O3 | 184.6 | 186.1 | 3.4 | 1.26x 快 | 0.69x |
| Rust rustc -O | 175.2 | 176.3 | 3.6 | 1.33x 快 | 0.73x |
| Node.js 24.8.0 | 98.3 | 100.8 | 69.8 | 2.37x 快 | 14.2x |
| Bun 1.1.21（源码） | 63.8 | 68.1 | 67.6 | 3.66x 快 | 13.8x |
| Bun 1.1.21（AOT） | 60.5 | 60.7 | 65.1 | 3.86x 快 | 13.3x |
| Python 3.12.6 | 536.1 | 540.7 | 19.1 | TinyJIT 快 2.30x | TinyJIT 省 3.9x |

输入 15 中 TinyJIT JIT 相比自身解释器提速 **3.36x**；峰值 RSS 4.9 MB 仅高于
Rust/C++，约为 Node/Bun 的 1/13～1/14。

### 输入 18

| 实现 | 最好时间 (ms) | 中位数 (ms) | 峰值 RSS (MB) | 相对 TinyJIT 时间 | 相对 TinyJIT 内存 |
| --- | ---: | ---: | ---: | ---: | ---: |
| TinyJIT（JIT） | 2460.4 | 2470.4 | 23.8 | 1.00x | 1.00x |
| TinyJIT（`--no-jit`） | 8173.3 | 8251.9 | 23.7 | 3.32x 慢 | 1.00x |
| Go 1.22.4 | 1632.9 | 1633.4 | 42.3 | 1.51x 快 | 1.78x |
| C++ clang++ -O3 | 1904.9 | 1905.1 | 17.5 | 1.29x 快 | 0.74x |
| Rust rustc -O | 1761.8 | 1792.7 | 17.7 | 1.40x 快 | 0.74x |
| Node.js 24.8.0 | 644.5 | 647.9 | 409.7 | 3.82x 快 | 17.2x |
| Bun 1.1.21（源码） | 568.9 | 577.3 | 144.1 | 4.33x 快 | 6.05x |
| Bun 1.1.21（AOT） | 556.6 | 566.8 | 137.8 | 4.42x 快 | 5.79x |
| Python 3.12.6 | 5939.7 | 5947.5 | 47.1 | TinyJIT 快 2.41x | TinyJIT 省 1.98x |

输入 18 中 TinyJIT JIT 相比解释器提速 **3.32x**；它在速度上快于 Python，
慢于 Go/C++/Rust 约 1.3–1.5x、慢于 Node/Bun AOT 约 3.8–4.4x；峰值 RSS 23.8 MB
低于 Go（42.3 MB）和 Python（47.1 MB），远低于 Node（409.7 MB）和 Bun AOT
（137.8 MB），仅高于 Rust（17.7 MB）和 C++（17.5 MB）。

### TinyJIT 内部统计（本次复测）

| 指标 | 输入 15 | 输入 18 |
| --- | ---: | ---: |
| JIT 编译函数 | 5 / 5 | 5 / 5 |
| 原生代码 / 映射 | 11,736 B / 16,384 B | 11,736 B / 16,384 B |
| JIT 调用 / 解释器调用 | 131,010 / 196 | 1,048,538 / 194 |
| 值栈峰值 | 624 B | 720 B |
| 堆历史峰值 | 2,998,272 B | 22,855,680 B |
| 堆分配次数 | 6,444,438 | 68,332,276 |
| GC 次数 / 辅助峰值 | 77 / 384 B | 110 / 384 B |

## 本机同条件对比（Apple M1 Pro）

测试机：Apple M1 Pro（10 核）、32 GB 内存、macOS 26.5 arm64。

方法：

- 时间：`/usr/bin/time -l` 的 wall time，取多次运行中的最好值；`18` 中耗时较长的
  Python/Ruby/Lua/TinyJIT interpreter 运行 1 次，其余运行 3 次。
- 内存：`/usr/bin/time -l` 的 maximum resident set size（峰值 RSS）。
- 参考实现：除 Zig 0.15 的 stdout API 做了等价的编译适配外，直接使用
  `hanabi1224/Programming-Language-Benchmarks` 仓库
  `bench/algorithm/binarytrees/` 中的源码（Java `2.java`、C# `1.cs`、Rust `5.rs`、
  Go `1.go`、Zig `1.zig`、Swift `1.swift`、JS `1.js`、TS `1.ts`、Python `1.py`、
  Ruby `1.rb`、Lua `1.lua`）。
- 版本：TinyJIT 默认 JIT（threshold 64）、Java 20、.NET 8、Rust nightly 1.101、
  Go 1.22、Zig 0.15、Swift 6.2、Node 24、Bun 1.1、Deno 2.4、CPython 3.12、
  Ruby 2.6（无 YJIT）、Lua 5.4（无 LuaJIT）、QuickJS 2026-06-04（Homebrew
  arm64 bottle，非 quickjs-ng）。QuickJS 使用 `bench/binarytrees_quickjs.js`，
  仅把 `process.argv[2]` 换成 QuickJS 的 `scriptArgs[1]`，算法与 `1.js` 相同。
  Bun 使用 `bench/binarytrees_bun.js`，AOT 模式为
  `bun build --compile`（Bun 1.1.21 的 standalone executable，可选 `--minify`），
  产物约 52 MB，本质仍是嵌入 Bun/JSC 运行时，不是把 JS 静态编译成独立机器码。

### 输入 15

| 语言 / 运行时 | 时间 | 峰值 RSS |
| --- | ---: | ---: |
| JS Bun 1.1 AOT --minify | 0.05 s | 68.0 MB |
| JS Bun 1.1 JIT（源码） | 0.06 s | 70.6 MB |
| JS Bun 1.1 AOT | 0.06 s | 68.6 MB |
| TS Deno 2.4 | 0.08 s | 79.4 MB |
| Java 20 | 0.09 s | 167.4 MB |
| JS Node 24 | 0.09 s | 69.8 MB |
| C# .NET 8 | 0.13 s | 51.1 MB |
| Rust | 0.16 s | 3.6 MB |
| Go 1.22 | 0.16 s | 11.7 MB |
| **TinyJIT（JIT）** | **0.20 s** | **5.4 MB** |
| Zig 0.15 | 0.21 s | 5.4 MB |
| Swift 6.2 | 0.23 s | 9.6 MB |
| Python 3.12 | 0.54 s | 19.4 MB |
| TinyJIT（`--no-jit`） | 0.65 s | 5.4 MB |
| QuickJS 2026-06-04 | 0.69 s | 27.1 MB |
| Lua 5.4 | 0.71 s | 15.0 MB |
| Ruby 2.6 | 0.73 s | 34.5 MB |

### 输入 18

| 语言 / 运行时 | 时间 | 峰值 RSS |
| --- | ---: | ---: |
| Java 20 | 0.39 s | 1141.5 MB |
| JS Bun 1.1 JIT（源码） | 0.55 s | 148.6 MB |
| JS Bun 1.1 AOT --minify | 0.56 s | 144.7 MB |
| JS Bun 1.1 AOT | 0.56 s | 161.4 MB |
| TS Deno 2.4 | 0.64 s | 373.2 MB |
| JS Node 24 | 0.65 s | 414.8 MB |
| C# .NET 8 | 1.13 s | 111.4 MB |
| Go 1.22 | 1.65 s | 43.1 MB |
| Rust | 1.79 s | 17.7 MB |
| **TinyJIT（JIT）** | **2.16 s** | **29.5 MB** |
| Zig 0.15 | 2.22 s | 33.5 MB |
| Swift 6.2 | 2.51 s | 37.7 MB |
| Python 3.12 | 5.96 s | 47.5 MB |
| TinyJIT（`--no-jit`） | 6.99 s | 29.5 MB |
| Ruby 2.6 | 7.15 s | 121.6 MB |
| QuickJS 2026-06-04 | 7.49 s | 230.5 MB |
| Lua 5.4 | 7.93 s | 122.0 MB |

TinyJIT 自身的 JIT 收益：

| 输入 | interpreter | JIT | JIT 加速 |
| ---: | ---: | ---: | ---: |
| 15 | 0.65 s | 0.20 s | 3.25x |
| 18 | 6.99 s | 2.16 s | 3.24x |

## 网站已发布结果（仅作参考）

网页数据生成于 2025-08-01，环境是 **AMD EPYC 7763（x86_64，4 核）**，
与本机 Apple M1 Pro/arm64 不同，不能把 TinyJIT 的本机秒数直接插进网站排名。
下面摘录网站表格中的代表行。

### 网站输入 15（部分）

| 语言 / 运行时 | 时间 | 峰值内存 |
| --- | ---: | ---: |
| Nim 2.2.4 | 64 ms | 6.9 MB |
| V/clang+gc 0.4.11 | 70 ms | 4.6 MB |
| Dart 3.8.2 | 75 ms | 43.0 MB |
| Haxe/cpp 4.3.6 | 88 ms | 25.6 MB |
| PyPy 3.11.13 | 95 ms | 68.3 MB |
| Bun 1.2.19 | 99 ms | 76.3 MB |
| Crystal 1.17.0 | 104 ms | 11.0 MB |
| .NET AOT 9.0.303 | 115 ms | 38.9 MB |
| Java 21 | 120 ms | 168.1 MB |
| Rust 4.rs / 1.88.0 | 121 ms | 5.8 MB |
| Deno 2.4.3 | 128 ms | 80.8 MB |
| Node 24.4.1 | 128 ms | 81.6 MB |
| Zig 0.14.1 | 150 ms | 7.0 MB |
| TinyGo 0.38.0 | 152 ms | 5.0 MB |
| LuaJIT 2.1.0-beta3 | 290 ms | 15.9 MB |
| Ruby/YJIT 3.4.5 | 504 ms | 20.3 MB |
| CPython 3.13.5 | 734 ms | 12.9 MB |

### 网站输入 18（部分）

| 语言 / 运行时 | 时间 | 峰值内存 |
| --- | ---: | ---: |
| Java 21 | 460 ms | 574.1 MB |
| Java 23 | 470 ms | 624.4 MB |
| Graal/JVM 17.0.8 | 480 ms | 640.7 MB |
| Kotlin/JVM 21 | 500 ms | 578.4 MB |
| Nim 2.2.4 | 685 ms | 36.3 MB |
| Dart 3.8.2 | 711 ms | 80.9 MB |
| V/clang+gc 0.4.11 | 784 ms | 22.1 MB |
| Bun 1.2.19 | 924 ms | 173.9 MB |
| .NET AOT 9.0.303 | 940 ms | 167.7 MB |
| Deno 2.4.3 | 1040 ms | 395.3 MB |
| Node 24.4.1 | 1057 ms | 455.9 MB |
| PyPy 3.11.13 | 1165 ms | 96.8 MB |
| Rust 4.rs / 1.88.0 | 1259 ms | 33.8 MB |
| Zig 0.14.1 | 1735 ms | 49.0 MB |
| TinyGo 0.38.0 | 1726 ms | 51.9 MB |
| LuaJIT 2.1.0-beta3 | 3513 ms | 173.0 MB |
| Ruby/YJIT 3.4.5 | 4961 ms | 109.4 MB |
| CPython 3.13.5 | timeout | 41.0 MB |
| Ruby 3.4.5 | timeout | 70.0 MB |
| Lua 5.4.7 | timeout | 105.0 MB |
| PHP 8.2.29 | timeout | 141.5 MB |

网站表格中 timeout 行的 `time(user)` 约 5 s，说明该测试的有效超时上限约为 5 秒。
TinyJIT 在本机的输入 18 已降到 2.16 s，低于 5 s 上限；但 CPU 架构和机器不同，
仍不应把本机秒数直接插入网站排名。

## TinyJIT 内部统计（输入 18）

`./tj --json bench/binarytrees_18.tj` 在运行结束时的关键数据：

| 指标 | 数值 |
| --- | ---: |
| JIT 编译函数 | 5 / 5 |
| 原生代码大小 | 6,568 B（共享 1 个 16 KiB 可执行页） |
| `vm_call` 派发次数 | 1,048,538（其余递归走原生 `BL` 快速路径） |
| 值栈峰值 | 720 B（180 × 4 B 槽） |
| 堆历史峰值 | 21,792,372 B（约 20.8 MiB） |
| 堆分配次数 | 68,332,276 |
| GC 次数 | 115（默认非移动 sweep；0 次 fallback compaction） |
| GC 辅助缓冲峰值 | 384 B（worklist + free list；forwarding 表未分配） |
| 运行结束堆容量 | 21,792,372 B |
| 峰值 RSS | 29.5 MB |

解释：

- **内存**：TinyJIT 输入 15 为 5.4 MB，仅次于 Rust 的 3.6 MB、与 Zig 的 5.4 MB 持平；
  输入 18 为 29.5 MB，仅高于 Rust 的 17.7 MB，低于 Zig 33.5 MB、Swift 37.7 MB、
  Go 43.1 MB、CPython 47.5 MB、.NET 111 MB、Bun 147 MB、Deno 373 MB、Node 415 MB、
  Java 1141 MB。
- **速度**：输入 15 为 0.20 s，快于 CPython（0.54 s）、Lua（0.71 s）、Ruby（0.73 s），
  接近 Zig（0.21 s）/Swift（0.23 s）；输入 18 为 2.16 s，快于 Zig（2.22 s）、
  Swift（2.51 s）、CPython（5.96 s）、Ruby（7.15 s）、Lua（7.93 s），接近 Go（1.65 s）
  /Rust（1.79 s），但仍慢于 JS/Java/C# 等实现。
- **JIT 收益**：自身对比为 3.25x（输入 15）和 3.24x（输入 18）。相比本轮优化前
  （输入 15：1.21 s / 8.8 MB / 716 GC；输入 18：7.52 s / 71.7 MB / 392 GC），
  输入 15 提速 6.05x，输入 18 提速 3.48x，峰值 RSS 分别下降 39% 和 59%。
- **对比 QuickJS 2026-06-04**：TinyJIT JIT 在输入 15 为 0.20 s / 5.4 MB，
  QuickJS 为 0.69 s / 27.1 MB（TinyJIT 快 3.45x，峰值 RSS 低约 5.0x）；
  输入 18 TinyJIT 为 2.16 s / 29.5 MB，QuickJS 为 7.49 s / 230.5 MB
  （TinyJIT 快 3.47x，峰值 RSS 低约 7.8x）。即使 TinyJIT 关掉 JIT 用解释器，
  输入 15/18 的 0.65 s / 6.99 s 也略快于 QuickJS 的 0.69 s / 7.49 s。
- **对比 Bun 1.1 AOT（`bun build --compile --minify`）**：输入 15 为 0.05 s /
  68.0 MB，输入 18 为 0.56 s / 144.7 MB；同版本 Bun 直接跑源码为 0.06 s /
  70.6 MB 和 0.55 s / 148.6 MB，AOT 打包带来的速度提升只有约 0–17%，内存变化
  约 -3%，并没有质变。同一轮对比中 TinyJIT 为 0.19 s / 5.7 MB 和
  2.15 s / 30.9 MB，分别慢约 3.8x/3.84x，但峰值 RSS 低约 11.9x/4.7x；
  两者是不同的取舍。
- **本轮优化的关键**：
  1. GC 默认改为非移动 mark-sweep + 合并 free list，不再在每次 GC 时搬移
     long-lived tree 或重写全部引用；仅碎片化时回退压缩。输入 18 的 GC 次数从
     392 降到 115，GC 辅助内存从 24.3 MB 降到 384 B。
  2. JIT 内联 2 字段对象分配与属性读取，并让对象 value 自然对齐；
  3. 自递归调用生成原生 `BL` 快速路径，直接复用 4 字节 VM 槽建立 frame，使
     `vm_call` 派发从 1.37 亿降到约 105 万；
  4. 调整堆收缩滞后阈值，避免“收缩→扩容→再 GC”抖动。

## 复现

```sh
cd tinyjit
make
make binarytrees
```

单独运行：

```sh
./tj bench/binarytrees_15.tj
./tj bench/binarytrees_18.tj
./tj --no-jit bench/binarytrees_18.tj
./tj --json bench/binarytrees_18.tj >/dev/null

# raw_ptr / raw_slice arena 对比
python3 bench/binarytrees_raw.py
./tj bench/binarytrees_raw_15.tj
./tj bench/binarytrees_raw_18.tj

# C++ / Rust / Bun / Node 对比
clang++ -std=c++20 -O3 -DNDEBUG bench/binarytrees.cpp -o /tmp/bt_cpp
rustc -O bench/binarytrees.rs -o /tmp/bt_rust
bun bench/binarytrees_bun.js 15
node bench/binarytrees_bun.js 15
```

网站原始页面与数据：

- <https://programming-language-benchmarks.vercel.app/problem/binarytrees>
- <https://github.com/hanabi1224/Programming-Language-Benchmarks>
