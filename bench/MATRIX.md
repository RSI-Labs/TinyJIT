# Matrix 加法 + 乘法 benchmark

这是一个自包含的整数矩阵 benchmark，不是 PLB 网站题目。同一套算法在
TinyJIT、C++、Rust、Go、Java、C#、Bun、Node 和 Python 上实现并对比时间和内存。

## 算法与数据布局

输入规模 `N = 512`（也支持 64/128/256 等）：

```text
size = N * N
A[i] = (i * 7 + 3) % 10
B[i] = (i * 3 + 1) % 10
D = A + B
C = A * B
输出 (sum(D) % 1000003, sum(C) % 1000003)
```

`N=512` 时乘法有 `512^3 = 134,217,728` 次乘加，输出固定为
`359280 876277`（所有实现均已核对）。

所有实现使用一维 flat 数组：

| 语言 | 数据容器 |
| --- | --- |
| TinyJIT | `array(size, 0)`（每个元素 4 B cell） |
| C++ | `std::vector<int32_t>` |
| Rust | `Vec<i32>` |
| Go | `[]int32` |
| Java / C# | `int[]` |
| JS Bun / Node | `Int32Array` |
| Python | `list[int]` |

矩阵乘加不会溢出：每个元素 `A,B <= 9`，`N=512` 时单元素最大和为
`81 * 512 = 41,472`，完全在 int32 和 TinyJIT 29-bit 范围内。

## 本机实测（Apple M1 Pro）

环境：Apple M1 Pro（10 核）、32 GB、macOS 26.5 arm64。
`/usr/bin/time -l` 测 wall time 和 peak RSS；3 次取最好/最大值
（TinyJIT 解释器和 Python 运行 1 次）。

构建：

- C++：`clang++ -std=c++20 -O3 -DNDEBUG`
- Rust：`rustc -C opt-level=3 -C lto=fat -C codegen-units=1`
- Go：`CGO_ENABLED=0 go build`
- Java：`javac`（OpenJDK 20）
- C#：`.NET 8` Release build
- JS：Bun 1.1 / Node 24
- Python：CPython 3.12

### N = 512

| 实现 | 时间 | 峰值 RSS |
| --- | ---: | ---: |
| C++（vector<int32>） | **0.09 s** | **5.6 MB** |
| Rust（Vec<i32>） | **0.09 s** | **5.7 MB** |
| Go 1.22（[]int32） | 0.14 s | 8.8 MB |
| Java 20（int[]） | 0.14 s | 44.4 MB |
| C# .NET 8（int[]） | 0.17 s | 43.7 MB |
| JS Bun 1.1（Int32Array） | 0.24 s | 38.8 MB |
| JS Node 24（Int32Array） | 0.27 s | 50.9 MB |
| **TinyJIT（JIT）** | **1.85 s** | **7.9 MB** |
| TinyJIT（`--no-jit`） | 8.98 s | 7.8 MB |
| Python 3.12（list） | 23.39 s | 32.7 MB |

TinyJIT JIT 相比解释器加速 **4.85x**（8.98 s → 1.85 s）。

### TinyJIT 内部统计（N=512）

| 指标 | 数值 |
| --- | ---: |
| 矩阵堆数据 | 4 × (512² + 1) × 4 B = **4,194,320 B** |
| 堆容量 | 4,718,608 B |
| 堆分配次数 / GC 次数 | 4 / 3 |
| GC 辅助缓冲峰值 | 256 B |
| 值栈峰值 | 96 B |
| JIT 编译函数 | 1 / 1 |
| 原生代码 | 5,264 B，1 个 16 KiB 代码页 |
| tracked allocation | 4,736,636 B |
| 峰值 RSS | 7.9 MB |

四个矩阵的理论最小 32-bit 数据量正好是 4 MiB；TinyJIT 的堆分配字节数与此完全一致，
额外约 0.5 MiB 来自容量余量、JIT 页、VM 和运行时基线。

## 分析

- **时间**：C++/Rust 最快（0.09 s）；TinyJIT 1.85 s，约慢 20.5x。Go/Java 为
  0.14 s，C# 0.17 s，Bun 0.24 s，Node 0.27 s；TinyJIT 比 Python 的 23.39 s
  快约 12.6x。
- **内存**：C++/Rust 最低（5.6–5.7 MB）；TinyJIT 7.9 MB 排在第三，低于 Go 8.8 MB、
  Python 32.7 MB、Bun 38.8 MB、C# 43.7 MB、Java 44.4 MB、Node 50.9 MB。
- **瓶颈**：TinyJIT 的矩阵是普通数组，JIT 尚未内联 `GETIDX/SETIDX`，每个内层
  迭代的三次数组访问仍通过 runtime helper；同时没有寄存器分配，循环变量每次
  都读写 4 B VM 槽。内存模型已经很紧，但计算密集型数组循环还有很大优化空间。

## 复现

```sh
cd tinyjit
make
make matrix
./tj --arg 512 bench/matrix.tj
./tj --no-jit --arg 512 bench/matrix.tj

clang++ -std=c++20 -O3 -DNDEBUG bench/matrix/matrix.cpp -o /tmp/matrix_cpp
/tmp/matrix_cpp 512
rustc -C opt-level=3 -C lto=fat -C codegen-units=1 bench/matrix/matrix.rs -o /tmp/matrix_rs
/tmp/matrix_rs 512
```

各语言源码在 `bench/matrix/`：`matrix.cpp`、`matrix.rs`、`matrix.go`、
`Matrix.java`、`Matrix.cs`、`matrix.js`、`matrix.py`。
