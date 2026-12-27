# KMP-5000 whole-flow benchmark（30 clients × same KMP function / different inputs）

本 benchmark 比较整个流程（package 构建/加载 + 30 个并行 client 执行 KMP 任务）
的 wall、CPU 与 memory 使用量，包括最大并发峰值、总量与平均。

本版按新要求修改工作负载：**30 个 client（job）使用不同的参数/输入，但都调用同一个
KMP 函数 `kmp_000`**；每个 client 仍加载完整 5000 函数 package。

## 1. 设计

* 每个语言 package 仍包含 **5000 个名字不同的自包含 KMP 函数**
  （`kmp_000` … `kmp_4999`），所有 runtime 都加载完整 package；
* 30 个 client 使用不同输入：
  * job id `j = 0..29` 决定 pattern 长度 `m = 16 + (j % 33)`、pattern/text
    的 LCG seed 与内容；
  * job `j` 仍按 exact partition 获得 166/167 次调用额度
    （30 个 job 合计 **5000 次 KMP 调用**），但每次调用都指向同一个函数
    `kmp_000`（`coverage=1/5000 (same fid=0)` 被执行，5000/5000 函数被加载）；
  * 因此 30 个 client 计算的是同一段 KMP 机器码/函数逻辑，但每次的
    text/pattern 参数不同；
* **C / Rust / Go**：
  * 先构建完整 5000 函数 package 为可复用库（C `.o`、Rust `.rlib`、Go package）；
  * 再为 30 个不同输入并行生成/编译/链接独立 task binary 并立即运行；
    每个 binary 都链接完整 5000 函数 package，循环中固定调用 `kmp_000`；
  * package 构建一次成本 + 30 次 task compile/link + 30 次 run 全部计入整个流程；
* **Python / Lua 5.4 / LuaJIT / Bun / Node.js**：
  * 30 个 runtime 进程并行加载完整源码 package 并调用同一个 `kmp_000`；
  * LuaJIT 不使用预编译 bytecode；Python 不使用 `.pyc`
    （`PYTHONDONTWRITEBYTECODE=1`）；Lua 5.4 不使用 `luac`；
* **TinyJIT shared cache+JIT**：
  * 启动一个 `--cache-daemon`，首次请求把完整 5000 函数 package + worker
    编译为一个 **3,511,280 B** `ModuleArtifact`（`misses=1, hits=29, compiles=1`）；
  * 30 个 `tj --cache-socket` client 共享同一个 fd/mmap artifact；
  * Scheme C 共享 JIT native-code cache 同时缓存 `kmp_000` / `run_job` 等实际
    执行函数的 `JITB` 机器码 blob，以及一个特殊 `STPK` 共享 cold/数值 stub pack；
    不同输入若产生不同 feedback signature 则自然形成不同 variant；并发 miss 由
    daemon singleflight（`WAIT` + 1 ms 重试）合并，只编译一次；
* **TinyJIT standalone**：30 个进程各自编译 package + JIT 执行，作为不共享基线；
* 所有语言每个 job 输出与 C 参考逐字节一致。

### 测量指标定义

整个流程从 package 构建/启动开始到 30 个任务全部结束：

| 指标 | 含义 |
| --- | --- |
| `flow wall` | 整个流程 wall makespan |
| `CPU_tot` | 所有 package 构建 + task 编译/链接 + task 运行 + TinyJIT daemon 的 user+sys CPU 总和 |
| `CPU_avg` | `CPU_tot / 30`（平均每任务 CPU） |
| `CPU_maxT` | 单 task 最大 CPU（该 task 的 compile+link+run CPU） |
| `CPU_maxP` | 单进程最大 CPU（如 package 编译器/rlib 构建进程） |
| `peakMem` | 整个流程中**并发常驻内存最大峰值**：每 5 ms 采样所有活跃进程树 RSS 之和的最大值 |
| `avgConcM` | 时间加权平均并发常驻内存 |
| `totMem` | 所有进程 `ru_maxrss` 总和（package 构建 + 30 task compile/link + 30 run + daemon） |
| `avgM/task` | `totMem / 30` |
| `maxProcM` | 单进程最大 RSS |

说明：RSS 对共享页在每个进程中重复计数，`totMem`/`peakMem` 都是上界；
`peakMem` 是实际并发运行时的瞬时总和峰值。

## 2. 环境

* Apple M1 Pro，32 GB，macOS 26.5 (25F71)，arm64，10 CPU cores；
* Apple clang 17.0.0 (`-O3`)、rustc 1.101.0-nightly (`-O`)、Go 1.22.4；
* Python 3.12.6、Bun 1.1.21、Node.js v24.8.0、Lua 5.4.6、
  LuaJIT 2.1.1795877850；
* 运行参数：
  `--functions 5000 --runtimes 30 --per-runtime 167 --repeats 1 --text-len 4096 --workload same-function`。

## 3. 结果

| 实现 | flow wall (s) | CPU_tot (s) | CPU_avg/task (s) | CPU_maxT (s) | CPU_maxP (s) | peakMem (MB) | avgConcM (MB) | totMem (MB) | avgM/task (MB) | maxProcM (MB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| C (clang -O3) | 21.616 | 18.739 | 0.625 | 0.142 | 14.891 | 1181.53 | 288.03 | 2172.03 | 72.40 | 747.27 |
| Rust (rustc -O) | 47.090 | 49.124 | 1.637 | 0.306 | 40.475 | 3990.52 | 706.85 | 4966.17 | 165.54 | 1271.17 |
| Go 1.22.4 | 35.738 | 226.521 | 7.551 | 8.349 | 8.342 | 6936.17 | 2249.59 | 7390.47 | 246.35 | 357.05 |
| Python 3.12 (source) | 5.944 | 34.048 | 1.135 | 1.168 | 1.168 | 9760.66 | 5746.98 | 10004.98 | 333.50 | 337.47 |
| Bun 1.1.21 | 0.406 | 2.863 | 0.095 | 0.109 | 0.109 | 987.77 | 511.68 | 1294.23 | 43.14 | 46.14 |
| Node.js 24.8.0 | 0.659 | 3.671 | 0.122 | 0.131 | 0.131 | 1563.55 | 627.38 | 1847.39 | 61.58 | 62.02 |
| Lua 5.4.6 (source) | 0.406 | 3.038 | 0.101 | 0.113 | 0.113 | 277.06 | 166.98 | 291.12 | 9.70 | 9.86 |
| LuaJIT 2.1 (source) | 0.221 | 1.420 | 0.047 | 0.054 | 0.054 | 138.61 | 72.81 | 223.19 | 7.44 | 7.55 |
| TinyJIT standalone（Phase A/B rerun） | 0.958 | 7.569 | 0.252 | 0.271 | 0.271 | 1821.42 | 1342.29 | 1843.92 | 61.46 | 62.83 |
| **TinyJIT shared cache+JIT（Phase A/B rerun）** | **0.338** | **0.955** | **0.032** | **0.029** | **0.219** | **97.89** | **62.77** | **123.42** | **4.11** | **53.75** |

注：其余语言行来自同一台机器上一轮全语言运行；TinyJIT 两行为 Phase A/B 完成后的
单独复测（C 参考实现仍用于逐字节输出校验）。同机 LuaJIT 参考为 wall 0.221 s、
CPU_tot 1.420 s、peakMem 138.61 MB、totMem 223.19 MB。

### TinyJIT shared cache 细节

```text
artifact cache: misses=1 hits=29 compiles=1 entries=1 bytes=3,511,280
JIT code cache: hits=87 misses=4 puts=4 evictions=0
                entries=4 bytes=50,504 max_bytes=67,108,864 (64 MiB)
daemon CPU=0.219 s; wait4 daemon maxrss=53.75 MB (includes fork compiler child;
live idle daemon RSS after compile is ~1.5 MB)
flow wall=0.338 s, CPU_tot=0.955 s, peakMem=97.89 MB, avgConcM=62.77 MB,
totMem=123.42 MB
```

TinyJIT standalone 的 package 编译发生在 30 个进程内（CPU 7.569 s、
peakMem 1821.42 MB、totMem 1843.92 MB）；shared cache 把 package 编译合并为
daemon 一次，30 个 client 通过 mmap 共享 3.51 MB artifact，并通过 Scheme C +
共享 `STPK` 共享同一个 `kmp_000` 的 JIT native code 与全部 cold/数值 stub。
相对 standalone：

| 指标 | standalone | shared cache+JIT | 变化 |
| --- | ---: | ---: | ---: |
| flow wall | 0.958 s | 0.338 s | **-64.7%** |
| CPU_tot | 7.569 s | 0.955 s | **-87.4%** |
| peakMem | 1821.42 MB | 97.89 MB | **-94.6%** |
| avgConcM | 1342.29 MB | 62.77 MB | **-95.3%** |
| totMem | 1843.92 MB | 123.42 MB | **-93.3%** |
| avgM/task | 61.46 MB | 4.11 MB | **-93.3%** |

### Scheme C（共享 JIT native code）在本 workload 下的作用

* 30 个 client 调用同一个 `kmp_000`（以及公共 `run_job`），program hash/函数
  fid 相同；Phase 1/2 的 singleflight 让首个客户端编译并 PUT 后，其余客户端在
  1 ms 重试中直接命中：`jit_hits=87, jit_misses=4, jit_puts=4, jit_entries=4`；
* daemon 只需要保留 **50,504 B** 的 JIT blob（含 stub pack 共 4 entries），没有
  LRU 淘汰；相比优化前 `hits=53/misses=7/puts=7/entries=6/bytes=85,992`，消除了
  30 客户端同时 miss 的重复 codegen；
* 30 个 client 不再各自为 166/167 个不同函数生成 JIT 机器码，主函数代码和
  `STPK` stub pack 都通过 `MAP_SHARED` 只读可执行页复用；缓存命中时客户端本地
  JIT arena 为 0 B（仅 mmap 共享页）；
* 阶段 A 优化：artifact header 预存 `jit_program_hash`、客户端只做一次 header/
  依赖校验；默认信任同用户 daemon（`--cache-verify` 可强制完整 hash）避免每个
  client 重扫 3.5 MB payload；`TjFuncRuntime`/feedback 改为稀疏映射+池化；
* 阶段 B 优化：`Expr` 56→32 B、`Stmt` 48→40 B + daemon 编译子进程关闭 Phase 1
  源缓存，使 5000 函数 package 冷编译峰值 RSS 76.5→53.7 MiB；daemon 异步编译
  期间 `STATS`/其他请求不再阻塞；`--cache-dir` 可在 daemon 重启后直接从磁盘
  mmap artifact（命中时 `compiles=0, misses=0`）；
* 注意：不同输入可能触发不同的 type feedback signature，会生成多个 JIT blob
  变体；若输入差异导致反馈完全不同，仍会按 key 分开缓存、正确 deopt/fallback。

### TinyJIT raw KMP 复测（`--raw-kmp`）

把 TinyJIT package 的 KMP 路径改为 raw 内存，并做了两轮：

1. **纯 raw_slice 版本**：`kmp_XXX(text: raw_slice<u8>, pat: raw_slice<u8>)`，
   函数内每次调用 `raw_alloc<int>(m)`/`raw_free_memory(pi)`；worker 使用
   `raw_alloc<u8>` 的 text/pattern；
2. **raw_ptr + 预分配优化版**：worker 每个 job 只分配一次 raw text/pattern/
   prefix 缓冲（`raw_slice<u8>`/`raw_slice<int>`），在 166/167 次调用外只做一次
   `raw_ptr_of` 得到 `raw_ptr<u8>`/`raw_ptr<int>`，KMP 函数接收
   `(raw_ptr<u8>, n, raw_ptr<u8>, m, raw_ptr<int>)` 并直接做无 bounds-check 的
   raw_ptr 索引，prefix table 跨调用复用，循环结束后统一 `raw_free_memory`。

同时 JIT 的 loop specialization 扩展为最多 **4 个 raw/typed-array root**（前两个
沿用 `x13/x15` 与 `w14/w16`，第三个 base 使用 `x17`，其余 base/len 写入函数帧
尾部 16 B spill 区），以支持 text/pattern/prefix 等多根 raw_ptr 循环；typed
array 还新增了 i32/u32/f32 的 2-cell 数值内联分配特化。

| 实现 | flow wall (s) | CPU_tot (s) | CPU_avg/task (s) | CPU_maxT (s) | CPU_maxP (s) | peakMem (MB) | avgConcM (MB) | totMem (MB) | avgM/task (MB) | maxProcM (MB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| TinyJIT standalone（byte_array/int_array） | 0.958 | 7.569 | 0.252 | 0.271 | 0.271 | 1821.42 | 1342.29 | 1843.92 | 61.46 | 62.83 |
| TinyJIT standalone（纯 raw_slice） | 2.296 | 16.183 | 0.539 | 0.563 | 0.563 | 2915.38 | 2132.11 | 2937.28 | 97.91 | 99.58 |
| TinyJIT standalone（raw_ptr+预分配） | 1.218 | 6.477 | 0.216 | 0.226 | 0.226 | 1841.94 | 1035.46 | 1874.61 | 62.49 | 63.91 |
| TinyJIT shared（byte_array/int_array） | 0.338 | 0.955 | 0.032 | 0.029 | 0.219 | 97.89 | 62.77 | 123.42 | 4.11 | 53.75 |
| TinyJIT shared（纯 raw_slice） | 0.767 | 2.837 | 0.095 | 0.086 | 0.426 | 271.92 | 166.14 | 287.09 | 9.57 | 97.08 |
| **TinyJIT shared（raw_ptr+预分配）** | **0.308** | **1.012** | **0.034** | **0.035** | **0.175** | **100.39** | **59.77** | **125.53** | **4.18** | **56.27** |

优化版 raw shared cache 细节：

```text
artifact cache: misses=1 hits=29 compiles=1 entries=1 bytes=3,641,544
JIT code cache: hits=87 misses=4 puts=4 evictions=0
                entries=4 bytes=43,208 max_bytes=67,108,864
daemon CPU=0.175 s; wait4 daemon maxrss=56.27 MB (includes fork compiler child;
live idle daemon RSS after compile is ~1.5 MB)
```

结果分析：

* 纯 raw_slice 版本数据保留上一轮记录；其瓶颈是每次调用都 `raw_alloc<int>`/
  `raw_free_memory` 和 slice bounds guard；
* 最新 raw_ptr + 预分配版本 shared wall 0.308 s、CPU 1.012 s、peakMem 100.4 MB、
  totMem 125.5 MB；相对 byte_array/int_array 的 shared 版本 CPU +6.0% /
  totMem +1.7%，JIT code cache 为 43,208 B（4 entries，87 hits / 4 misses）；
* raw 版本 artifact 从优化前 3,816,680 B 降到 3,641,544 B（`TjFunc` 从 40 B 缩到
  24 B），单 client heap peak 约 1,296 B，说明 raw 数据确实绕过 GC heap；
* 并发 30 个 client 同时进入 `kmp_000` 的 JIT miss 时，daemon singleflight 把
  重复编译合并为 4 个条目；四根 raw root 的循环特化由
  `tests/cases/57_raw_loop_four_roots.tj` 单独回归覆盖。

## 4. CPU / Memory 排名

### CPU_tot（整个流程 CPU 总量）

```text
TinyJIT shared      0.955 s
LuaJIT              1.420 s
Bun                 2.863 s
Lua 5.4             3.038 s
Node.js             3.671 s
TinyJIT standalone  7.569 s
C                  18.739 s
Python             34.048 s
Rust               49.124 s
Go                226.521 s
```

### peakMem（整个流程最大并发内存峰值）

```text
TinyJIT shared        97.89 MB
LuaJIT               138.61 MB
Lua 5.4              277.06 MB
Bun                  987.77 MB
C                   1181.53 MB
Node.js             1563.55 MB
TinyJIT standalone  1821.42 MB
Rust                3990.52 MB
Go                  6936.17 MB
Python              9760.66 MB
```

### totMem（所有进程峰值 RSS 总和）

```text
TinyJIT shared       123.42 MB
LuaJIT               223.19 MB
Lua 5.4              291.12 MB
Bun                 1294.23 MB
Node.js             1847.39 MB
C                   2172.03 MB
TinyJIT standalone  1843.92 MB
Rust                4966.17 MB
Go                  7390.47 MB
Python             10004.98 MB
```

### 关键结论

1. **TinyJIT shared cache+JIT 在 CPU 与内存上均为第一**：CPU_tot 0.955 s
   （含 daemon 0.219 s），低于 LuaJIT 1.420 s、Bun 2.863 s、Lua 5.4
   3.038 s、Node 3.671 s；peakMem 97.9 MB、totMem 123.4 MB，低于 LuaJIT
   （138.6 / 223.2 MB）；wall 0.338 s 仅慢于 LuaJIT 0.221 s，低于 Bun/Lua
   的 0.406 s（wall 仍受首次冷编译约 0.2 s 影响）。
2. **Scheme C + 共享 STPK + singleflight 有效**：30 个 client 共享同一个
   `kmp_000` 的机器码和 cold/数值 stub，`jit_hits=87`、仅 4 次 miss/put、
   JIT blob 总字节 50,504 B，没有 eviction；相比 standalone CPU_tot -87.4%、
   wall -64.7%、totMem -93.3%。
3. **C/Rust/Go 的 whole-flow 成本仍主要由编译/链接主导**：C 的 `clang`
   package/task compile 使 CPU_maxP 达到 14.891 s；Rust 编译 rlib 与 30 个
   task binary 的 CPU_tot 49.124 s；Go 30 次 `go build` 的 CPU_tot 226.521 s。
4. **Python 源码加载（无 `.pyc`）内存峰值最高**：30 个进程各自加载/编译
   5000 个 `def`，peakMem 9760.7 MB、totMem 10005.0 MB。
5. **阶段 A/B 相对优化前**：本 workload 从 wall 0.641 s / CPU 2.635 s /
   peakMem 254.4 MB / totMem 267.8 MB 降到 0.338 s / 0.955 s / 97.9 MB /
   123.4 MB（CPU -63.8%、peakMem -61.5%、totMem -53.9%）；除了前面的 Phase 1/2
   项，还来自 compact AST、daemon 关闭一次编译源缓存、单次 artifact 校验、
   预计算 `jit_program_hash`、稀疏运行时侧表、daemon 异步编译和可信本地 daemon
   快速校验。
6. **对比更早 exact-partition**：上一版每个 KMP 函数只在一个 client 执行，
   Scheme C 只命中公共 `run_job`（`jit_hits=28, jit_misses=5002`），5002 个
   一次性 blob 约 67 MB 导致 CPU_tot 5.416 s、peakMem 359.8 MB；本版所有
   client 调用同一函数，JIT cache 不再被一次性 blob 淹没（本版数据为
   0.955 s / 97.9 MB）。

## 5. 复现

```sh
cd preview_1
make -j4
make test
make kmp5000-flow
# 等价于默认 same-function workload
./bench/kmp5000_flow.sh --workload same-function \
  --functions 5000 --runtimes 30 --per-runtime 167 \
  --repeats 1 --text-len 4096

# 保留旧版 exact-partition workload 做对比
./bench/kmp5000_flow.sh --workload exact-partition \
  --functions 5000 --runtimes 30 --per-runtime 167 \
  --repeats 1 --text-len 4096 --languages tinyjit-cache

# TinyJIT KMP 使用 raw_slice<u8>/raw_alloc<int> 变体
./bench/kmp5000_flow.sh --workload same-function --raw-kmp \
  --languages tinyjit,tinyjit-cache
```

相关文件：

* `bench/kmp5000_flow.py` / `bench/kmp5000_flow.sh`：whole-flow benchmark
  驱动（支持 `--workload same-function|exact-partition`、30 条并行
  compile+run pipeline、进程树 RSS 采样、CPU/RSS 汇总和 JIT cache 指标）；
* `Makefile` `kmp5000-flow` 目标（默认 same-function）；
* `bench/KMP5000.md`：5000 函数 package 的 exact-partition 单次编译/30 并发
  运行报告；
* `bench/kmp5000_recompile.py`：C/Rust/Go 每个 task 独立 script 生成辅助。
