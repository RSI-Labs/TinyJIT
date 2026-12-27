# KMP package + 100-job shared cache benchmark

本 benchmark 对比同一套确定性 KMP 工作负载：

* TinyJIT：`stdlib/std/kmp.tj` 作为可复用 package；100 个并发 KMP script job
  （不同 `--arg` job id，不同 text/pattern）在**同一个** Phase 2
  `--cache-daemon` 的内存缓存中共享同一个已编译 KMP artifact（包含 `std/kmp`
  package 展开后的 bytecode/常量/函数元数据），通过共享 fd + mmap 读取；
* 独立实现：C / Rust / Go / Python / Bun / Node.js / Lua 5.4 / LuaJIT 2.1
  各自一份 KMP 算法，分别以 100 个并发 CLI 进程运行同样的 100 个不同 job；
* 额外保留 TinyJIT standalone（100 个进程各自读取/编译，不走共享 cache）作为
  cache 对比基线。

所有实现的每个 job stdout 都必须与 C 参考实现逐字节一致。

## 1. TinyJIT KMP package

`stdlib/std/kmp.tj` 导出：

```text
bytes_of(text: string) -> byte_array
build_prefix_bytes(pat: byte_array) -> int_array
search_bytes_from(text, pat, pi, start) -> int
search_bytes(text, pat, pi) -> int
count_bytes(text, pat, pi) -> int
prefix_function(pattern: string) -> int_array
search_from(text, pattern, start) -> int
search(text: string, pattern: string) -> int
count(text: string, pattern: string) -> int
kmp_prefix / kmp_search / kmp_count
```

实现要点：

* 前缀表使用 `int_array`（29-bit 内联整数）而非 `i32_array`，避免读取/回退
  `pi[j-1]` 时反复分配堆数值对象；`byte_array` 存放 text/pattern，JIT 对无符号
  字节读写走内联 fast path；
* 高频调用者可复用 `bytes_of` + `build_prefix_bytes` 的结果，调用
  `count_bytes(text_bytes, pat_bytes, pi)`，避免重复转换与重复建表；
* `search_bytes_from` 从 `start` 位置重新扫描，返回 0-based 首次匹配下标或 -1；
  `count_bytes` 支持重叠匹配，空 pattern 计数为 0；O(n+m) 时间、O(m) 额外内存；
* 优化 `i32_array -> int_array` 后，单 worker（`repeats=8, text_len=262144`）
  堆分配次数从 `1,847,539` 降到 `20`，GC 次数从 `1077` 降到 `4`，单进程
  CPU 从约 `0.19 s` 降到约 `0.05 s`。

## 2. 工作负载与协议

`bench/kmp.tj` 与所有 `bench/kmp_ports/kmp.*` 使用完全相同的确定性生成器和
KMP 算法：

* job id `0..99`；
* `m = 16 + (job % 33)`，pattern 由 LCG
  `state = (state * 37 + 17) % 1000003` 生成字节 `97 + state % 4`；
* text 长度 `262144` B：每个 block 生成 `97` 个 LCG 随机字节，然后原样追加
  pattern，使每个 job 具有明确的匹配位置与不同内容；
* 先构建一次 prefix table，再重复执行 `repeats = 8` 次 KMP count；
  最后再执行一次 KMP search；
* 输出 `<job> <accumulated_hits> <first_index>`。

100 个 script job 使用同一个 `bench/kmp.tj` worker 路径，通过不同 `--arg` job id
获得不同的 text/pattern 工作负载。这样 100 个并发 script invocation 可以命中同一个
Phase 2 artifact cache key（canonical script path + cwd + TJ_PATH），从而真正共享
同一个包含 `std/kmp` package 的编译产物和共享 mmap 页；如果改成 100 个内容不同的
独立 `.tj` 文件，当前 `import` 是编译期展开模型，每个根脚本会各自生成 artifact，
不会共享同一份编译产物（但 Phase 1 源文件/展开缓存仍共享 `std/kmp` 源）。

运行参数：

```sh
python3 bench/kmp_compare.py \
  --jobs 100 --repeats 8 --text-len 262144 --runs 2
```

环境：

* Apple M1 Pro，32 GB，macOS 26.5 (25F71)，arm64，10 CPU cores；
* Apple clang 17.0.0 (`-O3`)、rustc 1.101.0-nightly (`-O`)、Go 1.22.4；
* Python 3.12.6、Bun 1.1.21、Node.js v24.8.0、Lua 5.4.6、LuaJIT 2.1.1795877850；
* TinyJIT 使用 `--jit-threshold 4`，`tj` 以默认 `-O2` 构建；
* 下列数值为 2 次 run 的中位数；wall 是从同时 spawn 100 个进程到全部 reap
  完成的 makespan；CPU 是每个进程 `wait4` 的 user+sys 合计（TinyJIT shared
  cache 包含 daemon CPU）；RSS 是每个进程的 `ru_maxrss` 峰值，`sum RSS` 为
  100 个进程之和（**shared pages 在每个进程中重复计数，是上界**）；
  MB 按 `1,048,576 B` 计算。

## 3. 结果

| 实现 | wall (s) | total CPU (s) | CPU/job (ms) | sum peak RSS (MB) | max RSS (MB) | median RSS (MB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| C (clang -O3) | 0.393 | 1.261 | 12.61 | 159.55 | 1.61 | 1.59 |
| Rust (rustc -O) | 0.530 | 1.352 | 13.52 | 178.12 | 1.78 | 1.78 |
| Go 1.22.4 | 0.546 | 1.432 | 14.32 | 373.38 | 3.94 | 3.73 |
| Python 3.12.6 | 6.596 | 28.218 | 282.18 | 1614.10 | 16.48 | 16.16 |
| Bun 1.1.21 | 1.352 | 4.838 | 48.38 | 3210.87 | 36.13 | 32.07 |
| Node.js 24.8.0 | 2.283 | 7.891 | 78.91 | 4488.52 | 45.28 | 44.88 |
| Lua 5.4.6 | 5.082 | 18.234 | 182.34 | 861.12 | 8.96 | 8.55 |
| LuaJIT 2.1 | 1.429 | 2.391 | 23.91 | 486.73 | 4.88 | 4.87 |
| TinyJIT standalone | 2.049 | 8.112 | 81.12 | 304.56 | 3.12 | 3.05 |
| **TinyJIT shared cache** | **2.119** | **7.913** | **79.13** | **281.30** | **2.86** | **2.80** |

### TinyJIT shared cache 细节

```text
cache daemon: misses=1 hits=99 compiles=1 entries=1 bytes=4768
              daemon CPU=0.018 s RSS=1.84 MB
sample worker runtime (one job, cache hit):
              program=4455 B, heap=278528 B, stack=224 B,
              jit_map=49152 B, tracked=336042 B
```

* daemon 只编译 1 次（`compiles=1, entries=1`），KMP package 与其 worker
  bytecode 打包为一个 **4,768 B** artifact；其余 99 个并发 worker 全部
  `--cache-socket` hit，经由同一个共享 fd `mmap(MAP_SHARED)` 读取；
* 同时 Phase 1 cache 在 daemon 内存中只保存一份 `std/kmp.tj` raw/expanded
  source 与路径解析结果，100 个 job 不会重复读取或展开 package 文件；
* standalone 与 shared cache 对比（同为 100 jobs）：
  * total CPU：`8.112 s -> 7.913 s`（约 `-2.5%`，包含 daemon `0.018 s`）；
  * sum RSS：`304.56 MB -> 281.30 MB`（约 `-7.6%`）；
  * max RSS：`3.12 MB -> 2.86 MB`（约 `-8.3%`）；
  * 共享 artifact 只需要 1 份 4,768 B，而不是 100 个进程各自编译一份
    KMP bytecode/元数据；daemon 自身 RSS 仅 `1.84 MB`。

## 4. 与 C 的对比与分析

**TinyJIT shared cache vs 100 个 C CLI（同 100 个 job）**：

| 指标 | TinyJIT shared cache | C (clang -O3) | 比值 |
| --- | ---: | ---: | ---: |
| wall makespan | 2.119 s | 0.393 s | 5.40x |
| total CPU | 7.913 s | 1.261 s | 6.27x |
| sum peak RSS | 281.30 MB | 159.55 MB | 1.76x |
| max single RSS | 2.86 MB | 1.61 MB | 1.78x |

解释：

1. **CPU**：C 的 KMP 是直接数组索引的机器码，100 个进程总计只要 `1.26 s`
   CPU；TinyJIT 的 `count_bytes` 虽然是 ARM64 JIT 化的 `byte_array`/`int_array`
   内联循环，但仍有 tagged value、类型 guard、数组边界/类型检查、函数调用
   约定和每进程 JIT 编译开销，约 `79 ms/job`。作为参考，它快于 Python
   (`282 ms/job`) 和 Lua 5.4 (`182 ms/job`)，接近 Node.js (`79 ms/job`)，
   慢于 C/Rust/Go/LuaJIT。
2. **内存**：单 `tj` 进程的运行时/VM/JIT/栈/heap 基线约 `2.8 MB` RSS，而
   C 小二进制约 `1.6 MB`；100 个进程的 sum RSS 中主要是 100 份 per-process
   基线，而不是 KMP package 本身（artifact 只有 4.8 KB）。因此在这个小型
   package + 256 KiB 输入的 workload 下，TinyJIT sum RSS 仍高于 C；cache
   共享带来的是相对 standalone TinyJIT 的约 7–8% 内存下降，以及 1 次编译
   替代 100 次 package 展开/编译。
3. **shared pages 计数说明**：macOS `ru_maxrss` 会对每个进程计入其映射的共享
   可执行页/动态库页/共享 artifact 页。`sum RSS` 对 C 和 TinyJIT 都是上界；
   真正独占物理内存远低于 sum RSS。本文同时给出 `max RSS`（单进程峰值）和
   daemon RSS，避免只看 sum RSS 产生误判。

## 5. 复现

```sh
cd preview_1
make -j4
make test

# 完整 100-job benchmark（runs=2 约 45 秒）
./bench/kmp.sh --jobs 100 --repeats 8 --text-len 262144 --runs 2

# 只跑 TinyJIT shared cache + C（更快）
./bench/kmp.sh --jobs 100 --repeats 8 --text-len 262144 \
  --languages c,tinyjit,tinyjit-cache

# 查看共享 cache 指标
./tj --cache-daemon /tmp/tinyjit-cache.sock &
./tj --cache-socket /tmp/tinyjit-cache.sock --json \
  bench/kmp.tj --arg 0 --arg 8 --arg 262144 >/dev/null
./tj --cache-stats /tmp/tinyjit-cache.sock
```

相关文件：

* `stdlib/std/kmp.tj`：TinyJIT KMP package；
* `bench/kmp.tj`：共享 package 的 TinyJIT benchmark worker；
* `bench/kmp_ports/kmp.c|rs|go|py|js|lua`：独立语言实现；
* `bench/kmp_compare.py` / `bench/kmp.sh`：并发 benchmark 与指标收集；
* `tests/cases/56_kmp_package.tj` / `.out`：KMP package 回归测试。
