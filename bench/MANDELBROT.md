# mandelbrot benchmark 对比

题目与测试参数来自
[Programming Language Benchmarks — mandelbrot](https://programming-language-benchmarks.vercel.app/problem/mandelbrot)：

- 将输入 `n` 向上取整为 8 的倍数 `size`；
- 计算 `size × size` 的 Mandelbrot 位图，每 8 个像素打包成一个字节（共
  `size × size / 8` 字节）；
- 输出 `P4\n<size> <size>\n<位图字节的 MD5 hex>`；
- PLB 单元测试输入：`1`、`200`、`500`；
- PLB 正式 benchmark 输入：`1000`、`5000`。

## TinyJIT 实现

实现位于 `bench/mandelbrot.tj`：

```sh
./tj --arg 1000 bench/mandelbrot.tj
./tj --no-jit --arg 1000 bench/mandelbrot.tj
./tj --arg 5000 bench/mandelbrot.tj
```

- 使用 `byte_array` 保存紧凑位图（1 B/字节，输入 1000 仅 125 KB，输入 5000 为
  3.125 MB）；
- 预先计算 `xloc = i * inv - 1.5`，内层逐像素做 50 次迭代并在 `|z|² > 4` 时提前退出；
- 每个 8 像素组按 `byte = byte * 2 + inside` 组装字节（等价于 `0x80 >> k`）；
- `md5_hex()` 已扩展支持 byte/typed array，避免把位图转成字符串；
- 核心 `render()` 循环由 ARM64 JIT 通过 OSR 编译执行，最内层 `while (iter < 50)`
  走带守卫的 f64 循环提升：循环内浮点值保持为 native 原始 double（热变量放在
  `d8–d15`，其余放在很小的原生栈影子槽），只有退出循环且值仍活跃时才装箱回
  VM 堆。

### 正确性校验

输入 `1`、`200`、`500` 的 MD5 与 PLB 官方 `1_out`、`200_out`、`500_out`
逐字节一致：

| 输入 | 输出尺寸 | MD5 |
| ---: | ---: | --- |
| 1 | 8 × 8 | `345a5154c0ca99c0bb0a2c25713771b5` |
| 200 | 200 × 200 | `b824dffc8980089e4fe9f8e95ff460e5` |
| 500 | 504 × 504 | `15c00e9a39837854b019d7d1c4c04d30` |
| 1000 | 1000 × 1000 | `b21351ceb0292c4e755e911918e40cd9` |
| 5000 | 5000 × 5000 | `6d36f1f6378f34eb52f92d118912b22f` |

所有本地对比实现（C/C++/Rust/Go/Java/Node/Bun/Deno/QuickJS/Python/TinyJIT）
在输入 `1000` 上均产生相同输出；输入 `5000` 的快速实现也全部与 C 参考输出一致。

## 复测环境与协议

- 机器：Apple M1 Pro，32 GB，macOS arm64；
- 时间：Python `perf_counter` 包裹 `/usr/bin/time -l`，包含进程启动；
- 内存：`/usr/bin/time -l` 的 `maximum resident set size`（峰值 RSS）；
- 输入 1000：3 次运行取最好/中位数（所有语言）；
- 输入 5000：TinyJIT JIT 做 3 次运行，其余 C/C++/Rust/Go/Java/Node/Bun/Deno
  做 1 次参考运行；解释器/QuickJS/Python 在输入 5000 下单次耗时较长，未重复运行；
- MB 按 `1,048,576 B` 计算；
- 本次对比使用**等价标量实现**（未使用 SIMD intrinsics、OpenMP 或多进程），
  便于观察语言/运行时在相同算法下的差异；PLB 网站本身的输入 5000 结果使用了
  8-wide SIMD/内联/C 扩展等优化，绝对时间不能直接与下表逐行对比。

## 输入 1000 结果

| 实现 | 最好时间 (ms) | 中位数 (ms) | 峰值 RSS (MB) |
| --- | ---: | ---: | ---: |
| TinyJIT JIT | 135.8 | 137.1 | 2.2 |
| TinyJIT 解释器 | 11574.4 | 11575.4 | 1.9 |
| C（clang -O3） | 63.8 | 65.4 | 1.5 |
| C++（clang++ -O3） | 65.0 | 65.0 | 1.5 |
| Rust（rustc -O） | 67.1 | 67.1 | 1.8 |
| Go 1.22.4 | 106.3 | 107.4 | 3.7 |
| Java 20 | 133.2 | 133.7 | 44.7 |
| Node.js 24.8.0 | 104.9 | 113.0 | 47.2 |
| Bun 1.1.21 | 95.0 | 98.3 | 34.0 |
| Deno 2.4.0 | 100.1 | 127.0 | 56.6 |
| QuickJS 2026-06-04 | 1602.2 | 1609.2 | 2.5 |
| Python 3.12.6 | 1787.4 | 1804.8 | 17.8 |

## 输入 5000 结果

| 实现 | 最好时间 (ms) | 中位数 (ms) | 峰值 RSS (MB) |
| --- | ---: | ---: | ---: |
| TinyJIT JIT | 3098.4 | 3104.2 | 5.4 |
| C（clang -O3） | 1441.7 | 1441.7 | 4.4 |
| C++（clang++ -O3） | 1633.4 | 1633.4 | 4.4 |
| Rust（rustc -O） | 1630.5 | 1630.5 | 7.6 |
| Go 1.22.4 | 2568.5 | 2568.5 | 6.7 |
| Java 20 | 1460.9 | 1460.9 | 47.8 |
| Node.js 24.8.0 | 1617.4 | 1617.4 | 53.1 |
| Bun 1.1.21 | 1584.7 | 1584.7 | 39.6 |
| Deno 2.4.0 | 1469.1 | 1469.1 | 62.0 |

> 输入 5000 下 TinyJIT JIT 相对输入 1000 近似线性放大（约 22.8x），耗时已进入
> 与 Node/Bun/Java 同一量级，同时峰值 RSS 仍只有 5.4 MB。

## 结论与分析

1. **为什么之前会反复分配 / 反复 GC**

   优化前 TinyJIT 的 `TjValue` 只有 4 B，装不下 64-bit `f64`。即使 JIT 已经生成
   native 算术代码，每次浮点 `+ - * /` 仍要通过 numeric stub 创建新的
   `HJ_F64` 堆对象（1 个 header + 2 个 payload cell，共 12 B）。Mandelbrot 输入
   1000 约产生：

   | 指标 | 优化前 | 当前版本 |
   | --- | ---: | ---: |
   | 堆分配次数 | **195,259,328** | **6,016** |
   | GC 次数 | **184,719** | **6** |
   | JIT 代码大小 | 12,376 B | **10,824 B** |
   | 堆峰值 used | 187,636 B | 157,864 B |
   | JIT 函数耗时（输入 1000） | 9273.8 ms | **135.8 ms** |

   分配次数下降约 **32,457x**，GC 次数下降约 **30,786x**。剩余 6,016 次分配和
   6 次 GC 主要来自外层一次性的 `xloc` 初始化（`f64(i) * inv - 1.5` 的中间值）
   以及数组/字符串初始化；最内层 Mandelbrot 迭代循环现在是 **0 次堆分配、
   0 次 GC**。

2. **这一版做了什么优化**

   - **Guarded f64 loop promotion**：识别纯浮点循环，在循环入口一次性校验 live-in
     值确实为 `HJ_F64` 并提取 raw IEEE-754 bits 到 native shadow；守卫失败则
     deopt 回解释器，语义不变。
   - **D 寄存器保存热变量 + 极小 native 栈影子**：按使用热度把前 8 个 f64 shadow
     放进 callee-saved `d8–d15`，其余才放 native 栈槽；函数 prologue/epilogue
     仅在需要时保存/恢复这些寄存器，本函数的 native frame 仅 112 B。
   - **原生浮点指令直出**：循环内直接生成 `fadd/fsub/fmul/fdiv/fneg/fcmp`，不再
     为每次运算分配 `HJ_F64`；退出时只装箱仍活跃的浮点值。
   - **循环内清理与融合**：利用重算后的 liveness 删除死浮点指令、做 basic-block
     内 f64 copy propagation、合并 `producer + MOV` 到目标 shadow，并把
     `CMP_F64 + JZ/JNZ` 融合为 `fcmp + b.cond`（正确处理 NaN 的无序比较语义）。
   - **不增加常驻内存**：所有这些分析与优化产物都是 JIT 编译期瞬态数据，编译后
     立即释放；运行期只保留紧凑的 native 代码和每帧很小的 shadow 区。

3. **与其他语言对比（输入 1000）**

   - TinyJIT JIT **135.8 ms**，已经与 Java（133.2 ms）基本持平；
   - 距离 Go（106.3 ms）、Node（104.9 ms）、Bun（95.0 ms）、Deno（100.1 ms）
     约 **1.3–1.4x**；
   - 距离 C/C++/Rust（63.8–67.1 ms）约 **2.0–2.1x**；
   - 比 QuickJS（1602.2 ms）快约 **11.8x**，比 Python（1787.4 ms）快约 **13.2x**，
     比自己的解释器（11574.4 ms）快约 **85.2x**。

4. **内存**

   - TinyJIT 输入 1000 峰值 RSS **2.2 MB**，输入 5000 为 **5.4 MB**；
   - 输入 1000 时仅略高于 C/C++/Rust（1.5–1.8 MB）和 QuickJS（2.5 MB），
     明显低于 Go（3.7 MB）、Python（17.8 MB）、Bun（34.0 MB）、Java（44.7 MB）、
     Node（47.2 MB）、Deno（56.6 MB）；
   - 内存优势仍来自 4 B `TjValue`、紧凑堆布局、按需分配以及新加入的“浮点仅在
     循环边界/堆对象中装箱”策略。

## 复现

```sh
make
python3 bench/mandelbrot_compare.py --inputs 1000 --runs 3
python3 bench/mandelbrot_compare.py --inputs 5000 --runs 1 --skip-slow
```

各语言标量源码位于 `bench/mandelbrot_ports/`，驱动脚本会编译临时二进制、校验
输出与已知 MD5 一致，并输出时间/RSS 表格。
