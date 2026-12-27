# 与 dkvilo/tinyjit 的对比

仓库：<https://github.com/dkvilo/tinyjit>（检查时 `main`，2026-01-18 更新）。

## 结论先行

`dkvilo/tinyjit` 与我们的 TinyJIT **不是同一层的东西**：

- `dkvilo/tinyjit` 是一个 1,000 行左右的**单头文件 ARM64 指令发射器/JIT 汇编库**；
  调用者用 C API 手工 `emit` 指令。
- 它没有源码解析器、AST、字节码、解释器、动态值、数组/对象、调用栈管理、堆或 GC；
  也没有 binarytrees 实现。因此不能直接拿它跑 binarytrees 或 QuickJS 对比。
- 我们的 TinyJIT 是完整的语言实现：lexer/parser/字节码编译器、解释器、
  4 B tagged value、压缩堆、GC、ARM64 JIT、OSR 和运行时统计。

## 实际构建与运行

在 Apple M1 Pro / macOS 26.5 arm64 上：

```sh
git clone https://github.com/dkvilo/tinyjit
cd tinyjit
make
./tiny_jit
```

构建成功，但仓库自带示例会在 `counter_example` 的 `Count: 5` 之后无限循环。
源码原因：`jit_jump_if_equal(jit, loop_end)` 发射时 `loop_end` 尚未 bind，
`jit_branch_offset` 对未绑定 label 直接返回 0，库没有 forward-label 回填机制。
此外：

- `jit_branch_offset` 对 backward label 使用 `target - (current + 1)`，相对 AArch64
  PC 少 1 条指令；
- `arm64_cmp` 缺少 `Rd = XZR (31)` 位，编码成 `subs x0, rn, rm`（flags 对但破坏 x0）；
- JIT 函数没有自动保存 callee-saved 寄存器（x19–x28），使用者必须自己处理 ABI。

## 共同可运行的微基准

由于它没有语言/对象系统，我们写了一个两边都能表达的最简单 JIT 循环：
外层 10,000 次 × 内层 20,000 次（2 亿次迭代），内层执行 `sum += i; i++`。

- dkvilo：用它的 API 手工发射 17 条指令（68 B），只使用 caller-saved x9–x14，
  并在 backward label 前加 NOP 规避其偏移 bug；代码见
  `bench/dkvilo_loop_bench.c`，针对未修改的上游头文件构建。
- TinyJIT：等价 `.tj` 嵌套 `while` 循环，由语言 JIT 编译并 OSR 进入。

| 指标 | dkvilo/tinyjit（手写发射） | 我们的 TinyJIT（语言编译） |
| --- | ---: | ---: |
| 2 亿次循环执行 | **65.6 ms**（仅 `jit_execute_int`） | 1.12 s（完整进程） |
| 编译/发射 | 0.001 ms（17 条指令） | 984 B native code |
| 可执行内存 | 4 KiB `mmap` 请求 | 1 个 16 KiB 页映射 |
| 进程峰值 RSS | 1.39 MB | 1.54 MB |
| 静态数据区 | 1 MiB 虚拟 `mmap`（按需触页） | 0 B |
| 堆/GC | 无 | 该循环 0 B 堆、0 次 GC |

原始手写循环比通用语言 JIT 快约 17x，因为每条迭代只有极少的寄存器指令；
我们的 JIT 把值保存在 4 B VM 槽里且未做寄存器分配，需要更多 load/store。
两者在“无对象、无 GC”的循环上进程 RSS 都在 1.4–1.5 MB。

## 功能与内存模型对比

| 维度 | dkvilo/tinyjit | 我们的 TinyJIT |
| --- | --- | --- |
| 定位 | ARM64 JIT 汇编器 C 库 | 完整解释型语言 + JIT + 运行时 |
| 输入 | C API 手工 emit 指令 | `.tj` 源码 |
| 类型 | int/long/float/char* 原语 | 4 B tagged int/bool/nil/string/array/object |
| 控制流 | 标签；forward label 未实现回填 | if/while/函数/递归/OSR |
| 函数调用 | 只能调用外部 C 函数指针 | 用户函数、递归、原生自调用快速路径 |
| 栈 | 无管理，ABI 由调用者负责 | 4 B 槽值栈，自动 frame/扩栈/GC 根 |
| 堆/对象 | 无 | 连续 cell 堆；数组 4 B/元素、对象 key 打包 + value 对齐 |
| GC | 无 | 默认非移动 mark-sweep + free list；碎片化回退压缩 |
| 代码内存 | 默认 4 KiB；增长用新 `mmap` | 共享 16 KiB `MAP_JIT` 页，冷代码 0 B，OSR 延迟编译 |
| W^X | `jit_execute` 前 mprotect RX，之后 RW；扩容分支直接 mmap RWX | macOS `MAP_JIT` + 线程级写保护 |
| 二进制/源码规模 | 单头文件约 1,027 行 + 示例 | 约 5,900 行 C11 |
| binarytrees | 无法直接运行（无对象/GC/语言） | 输入 15：0.20 s / 5.4 MB；输入 18：2.16 s / 29.5 MB |
| QuickJS 对比 | 不适用 | 输入 18 快 3.47x，内存低 7.8x |

## 评价

- dkvilo/tinyjit 作为“教学用最小 ARM64 指令发射器”很轻量：手写循环速度接近原生，
  RSS 约 1.4 MB；但它把语言、对象、栈、GC、ABI 和分支修补全部留给使用者。
- 我们的 TinyJIT 在共同循环基准上慢约 17x，但这是通用语言 JIT 与手写最优循环的
  正常差距；作为完整运行时，我们能在同一进程模型内跑 binarytrees、维护 4 B 值栈、
  4 B 对象布局、非移动 GC、OSR，并在输入 18 做到 2.16 s / 29.5 MB。
