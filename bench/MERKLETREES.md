# Programming Language Benchmarks — merkletrees

来源：<https://programming-language-benchmarks.vercel.app/problem/merkletrees>

## Benchmark 协议

`bench.yaml`：

- 单元测试：输入 `9`、`10`（输出 `9_out`、`10_out`）
- 正式测试：输入 `15`、`17`

规则：

- 叶子节点存 `value = 1`，非叶节点只有左右子节点；
- 每个节点是一个自引用二叉树对象（4 个字段：`hash, value, left, right`），
  不能用数组/arena 替代；
- 构造时不计算 hash，之后自底向上计算并写回每个节点的 `hash`；
- `check` 验证每个节点的 hash 都已计算；
- 输出 stretch tree、各深度所有树 root hash 之和、long-lived tree。

TinyJIT 实现：`bench/merkletrees.tj`，输出已与官方 `9_out`、`10_out` 以及
Rust/C++/Go/Java/JS/Python 实现逐字节对比一致。

## TinyJIT 实现要点

- 节点对象是 4 字段对象：header + 2 个 key cell + 4 个对齐 value cell = 7 cells
  = **28 B/节点**（100% 复用堆布局，没有额外 Node header）。
- `make_tree` 自递归走原生 `BL` 快速路径；`cal_hash` / `check_tree` 递归访问
  `hash/value/left/right` 并原地写回 `hash`。
- stretch tree 封装在 `stretch_line()` 函数中，返回后其 frame 弹出，GC 不会把
  已死亡的 stretch tree 误当作 top-level 根长期保留；这使输入 17 的堆峰值从
  32.7 MB 降到 21.8 MB，RSS 从 45.5 MB 降到 30.9 MB。
- 默认非移动 mark-sweep + free list：输入 17 仅 94 次 GC、GC 辅助缓冲峰值 384 B。

## 本机实测（Apple M1 Pro）

方法：Apple M1 Pro（10 核）、32 GB、macOS 26.5 arm64；`/usr/bin/time -l`
测 wall time 和 peak RSS，3 次取最好值/最大值（输入 17 的 Python 只跑 1 次）。
参考实现直接使用 PLB 仓库源码；PLB 没有 C++ merkletrees，因此 C++ 使用
`bench/merkletrees.cpp`（`clang++ -O3`，`unique_ptr<Node>` 管理节点）。

### 输入 15

| 实现 | 时间 | 峰值 RSS |
| --- | ---: | ---: |
| JS Bun 1.1 | 0.08 s | 75.9 MB |
| Java 20 | 0.11 s | 178.9 MB |
| JS Node 24 | 0.11 s | 94.0 MB |
| C# .NET 8 | 0.19 s | 68.3 MB |
| C++（unique_ptr） | 0.20 s | 8.8 MB |
| Rust | 0.20 s | 8.0 MB |
| Go 1.22 | 0.24 s | 15.2 MB |
| **TinyJIT（JIT）** | **0.64 s** | **7.7 MB** |
| TinyJIT（`--no-jit`） | 1.29 s | 7.6 MB |
| Python 3.12 | 3.34 s | 41.6 MB |

### 输入 17

| 实现 | 时间 | 峰值 RSS |
| --- | ---: | ---: |
| Java 20 | 0.34 s | 926.7 MB |
| JS Bun 1.1 | 0.35 s | 113.7 MB |
| JS Node 24 | 0.37 s | 230.6 MB |
| C# .NET 8 | 0.69 s | 105.0 MB |
| Rust | 0.95 s | 27.0 MB |
| C++（unique_ptr） | 0.96 s | 30.9 MB |
| Go 1.22 | 1.10 s | 41.3 MB |
| **TinyJIT（JIT）** | **2.92 s** | **30.9 MB** |
| TinyJIT（`--no-jit`） | 6.15 s | 30.9 MB |
| Python 3.12 | 26.64 s | 116.7 MB |

TinyJIT 自身的 JIT 收益：输入 15 为 **2.02x**（1.29 s → 0.64 s），
输入 17 为 **2.11x**（6.15 s → 2.92 s）。

TinyJIT 输入 17 的 JIT 内部统计：

| 指标 | 数值 |
| --- | ---: |
| JIT 编译函数 | 6 / 7（一次性的 `stretch_line` 未编译） |
| 原生代码 | 10,408 B，1 个 16 KiB 代码页 |
| 堆历史峰值 | 21,792,372 B（约 20.8 MiB） |
| 值栈峰值 | 984 B |
| GC 次数 | 94 |
| GC 辅助缓冲峰值 | 384 B |
| tracked allocation | 21,812,502 B |
| 峰值 RSS | 30.9 MB |

## 网站发布数据（参考）

2025-08-01，AMD EPYC 7763 x86_64 4 核。

### 输入 15（部分）

| 实现 | 时间 | 峰值内存 |
| --- | ---: | ---: |
| Dart 3.8.2 | 85 ms | 43.8 MB |
| Nim 2.2.4 | 95 ms | 11.0 MB |
| Bun 1.2.19 | 112 ms | 82.8 MB |
| .NET AOT 9.0.303 | 134 ms | 59.6 MB |
| OCaml 5.3.0 | 146 ms | 21.7 MB |
| Rust 1.rs / 1.88.0 | 160 ms | 9.9 MB |
| Zig 0.14.1 | 179 ms | 11.0 MB |
| TinyGo 0.38.0 | 206 ms | 11.6 MB |
| CPython 3.13.5 | 3001 ms | 37.4 MB |

### 输入 17（部分）

| 实现 | 时间 | 峰值内存 |
| --- | ---: | ---: |
| Dart 3.8.2 | 324 ms | 63.8 MB |
| Kotlin/JVM 21 | 386 ms | 680.7 MB |
| Java 23 | 397 ms | 536.3 MB |
| Bun 1.2.19 | 455 ms | 138.2 MB |
| Nim 2.2.4 | 460 ms | 36.3 MB |
| .NET AOT 9.0.303 | 517 ms | 121.6 MB |
| Deno 2.4.3 | 559 ms | 229.3 MB |
| Node 24.4.1 | 563 ms | 231.0 MB |
| Rust 1.rs / 1.88.0 | 709 ms | 33.8 MB |
| Zig 0.14.1 | 860 ms | 41.0 MB |
| Go 1-m.go 1.24.5 | 1436 ms | 35.2 MB |
| CPython 3.13.5 | timeout | 94.1 MB |

## 分析

- **速度**：输入 15 TinyJIT 0.64 s，慢于 Rust/C++ 的 0.20 s（约 3.2x），
  但快于 Python 的 3.34 s；输入 17 TinyJIT 2.92 s，慢于 Rust 0.95 s /
  C++ 0.96 s（约 3.1x），快于 Python 26.64 s（约 9.1x）。在网站 EPYC 数据中，
  TinyJIT 本机绝对时间 2.92 s 低于约 5 s 超时线，但跨硬件不能直接排名。
- **内存**：输入 15 TinyJIT 7.7 MB 是本地表中最低（Rust 8.0、C++ 8.8）；
  输入 17 为 30.9 MB，与 C++ 的 30.9 MB 基本持平，略高于 Rust 27.0 MB，
  低于 Go 41.3 MB、C# 105 MB、Bun 113.7 MB、Node 230.6 MB、Java 926.7 MB。
- **瓶颈**：merkletrees 的每个节点是 4 字段对象，当前 JIT 只对 2 字段对象
  内联了 OBJ/GETPROP，所以 4 字段访问仍走 C helper；`cal_hash` 对
  `get_hash` 的非自递归调用也走 `vm_call`（输入 17 约 3032 万次派发）。
  这是它比 Rust/C++ 慢约 3x 的主要原因，也是后续最直接的优化方向。

## 复现

```sh
cd tinyjit
make
make merkletrees
./tj --arg 17 bench/merkletrees.tj
./tj --no-jit --arg 17 bench/merkletrees.tj

clang++ -std=c++20 -O3 -DNDEBUG bench/merkletrees.cpp -o /tmp/mt_cpp
/tmp/mt_cpp 17
```
