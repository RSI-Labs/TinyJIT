# Programming Language Benchmarks — lru

来源：<https://programming-language-benchmarks.vercel.app/problem/lru>

## Benchmark 协议

PLB `bench/algorithm/lru/bench.yaml`：

- 单元测试：`10 1000`、`77 7777`、`100 10000`
- 正式输入：`100 500000`、`1000 1000000`、`1000 3000000`
- 参数：`size`（LRU 容量）和 `n`（迭代次数）
- LCG：`A=1103515245, C=12345, M=2^31`，两个独立 seed `0` 和 `1`
- 每轮：
  1. `n0 = rng0.next() % (size * 10)`，`lru.put(n0, n0)`
  2. `n1 = rng1.next() % (size * 10)`，若 `lru.get(n1)` 命中则 `hit++`，否则 `missed++`
- 输出：`hit` 和 `missed` 两行

TinyJIT 实现位于 `bench/lru.tj`。官方 3 个单元测试的输出全部一致：

```text
10 1000   -> 74, 926
77 7777   -> 764, 7013
100 10000 -> 952, 9048
```

## TinyJIT 实现要点

TinyJIT 当前没有通用哈希表内置函数，而本 benchmark 的 key 范围固定为
`[0, size * 10)`，因此使用直接索引 + 双向链表：

- `index = array(size * 10, -1)`：key 到节点下标的直接映射；
- `prev` / `next`：容量为 `size` 的双向链表，头部是最久未使用；
- `keys` / `vals`：节点保存的 key/value；
- `get`/`put` 都是 O(1)，且不需要 `malloc` 或哈希表扩容；
- LCG 用 `i64` 计算，保证 `A * seed + C` 不溢出并保持与 JS BigInt / Rust
  u32 溢出语义一致的模 `2^31` 结果。

为了传入 `size n` 两个参数，CLI 的 `--arg N` 改为可重复，新增
`arg(0)` / `arg(1)` 形式；`arg()` 仍兼容原有单参数行为。

3M 输入 `1000 3000000` 的 TinyJIT 内部统计：

| 指标 | 数值 |
| --- | ---: |
| JIT native code | 12,128 B（1 个 16 KiB 代码页） |
| 堆容量历史峰值 | 90,144 B |
| 堆分配次数 | 24,000,010 |
| GC 次数 | 13,876 |
| GC 辅助缓冲峰值 | 8,192 B |
| 值栈峰值 | 112 B |
| 峰值 RSS | 1.70 MB |

## 本机实测（Apple M1 Pro）

方法：Apple M1 Pro、32 GB、macOS 26.5 arm64；`/usr/bin/time -l` 测 wall time
和 peak RSS；每个实现每个输入跑 3 次，取最好时间和最大峰值 RSS；所有输出均
校验一致。

版本：TinyJIT 默认 JIT、QuickJS 2026-06-04、Node 24.8、Bun 1.1.21、Rust 1.101
（官方 `1.rs` + `hashbrown`，Cargo release）、C++20（`bench/lru.cpp`，
`std::list + unordered_map`，`clang++ -O3`）、Python 3.12（官方 `1.py`，
`OrderedDict`）。

### 输入 `100 500000`

| 实现 | 最好时间 | 峰值 RSS |
| --- | ---: | ---: |
| Rust | 0.02 s | 1.53 MB |
| C++ | 0.05 s | 1.36 MB |
| Node.js | 0.16 s | 49.36 MB |
| **TinyJIT** | **0.20 s** | **1.69 MB** |
| QuickJS | 0.31 s | 2.14 MB |
| Python | 0.32 s | 15.62 MB |
| Bun | 0.33 s | 115.84 MB |

### 输入 `1000 1000000`

| 实现 | 最好时间 | 峰值 RSS |
| --- | ---: | ---: |
| Rust | 0.05 s | 1.72 MB |
| C++ | 0.10 s | 1.52 MB |
| **TinyJIT** | **0.40 s** | **1.72 MB** |
| Node.js | 0.58 s | 52.23 MB |
| QuickJS | 0.64 s | 2.23 MB |
| Python | 0.66 s | 17.42 MB |
| Bun | 2.56 s | 121.36 MB |

### 输入 `1000 3000000`

| 实现 | 最好时间 | 峰值 RSS |
| --- | ---: | ---: |
| Rust | 0.15 s | 1.72 MB |
| C++ | 0.31 s | 1.52 MB |
| **TinyJIT** | **1.17 s** | **1.70 MB** |
| Node.js | 1.60 s | 59.45 MB |
| QuickJS | 1.94 s | 2.23 MB |
| Python | 1.96 s | 17.52 MB |
| Bun | 7.39 s | 125.11 MB |

## 分析

- **速度**：Rust 最快，C++ 第二；TinyJIT 在 3M 输入上为 1.17 s，快于
  Node（1.60 s）、QuickJS（1.94 s）、Python（1.96 s）和 Bun（7.39 s），
  但慢于 Rust/C++。
- **内存**：C++/Rust/TinyJIT 都在 1.4–1.7 MB 左右；TinyJIT 的数组固定为
  `size * 10 + 4 * size` 个 4 B cell，3M 输入堆峰值只有约 88 KiB，RSS 主要
  是进程基线。QuickJS 约 2.2 MB，Python 约 15–18 MB，Node 约 49–59 MB，
  Bun 约 116–125 MB。
- **TinyJIT 特点**：LRU 的 `get/put` 逻辑完全由 JIT 编译后的字节码循环执行，
  `arg(i)`、数组读写和 `i64` LCG 都在同一 16 KiB 代码页内完成。当前 3M 输入
  的主要额外开销来自 LCG 每轮产生的 `i64` 堆对象和 1.3 万次 GC；如果后续把
  i64 算术结果更多保留在寄存器/槽中，或避免每轮分配临时数值对象，还能进一步
  提速。
- **口径**：TinyJIT 使用直接索引表（利用 key 范围 `[0, size*10)`），而 JS/Python/
  Rust/C++ 参考实现使用哈希表或 `OrderedDict`；这是 TinyJIT 当前没有通用哈希
  表内置函数下的等价 O(1) 实现。Bun 的 1M/3M 时间明显慢于同版本 Node，主要来自
  其 `Map.delete/set` 路径和运行时差异。

## 复现

```sh
cd /Users/xinranwang/ZCodeProject/tinyjit
make
make lru

# 单独跑 TinyJIT：
./tj --arg 10 --arg 1000 bench/lru.tj
./tj --arg 100 --arg 500000 bench/lru.tj
./tj --arg 1000 --arg 3000000 bench/lru.tj
./tj --json --arg 1000 --arg 3000000 bench/lru.tj >/dev/null
```

参考实现可从 PLB 仓库的 `bench/algorithm/lru/` 获取（`1.js`、`1.py`、`1.rs`）。
QuickJS 使用 `bench/lru_quickjs.js`（仅把 `process.argv[2]/[3]` 替换为
`scriptArgs[1]/[2]`）；C++ 使用本仓库的 `bench/lru.cpp`。
