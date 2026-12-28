# TinyJIT

[English](README.md) | **中文**

> # 让内存变成可选项的运行时。
> 一门完整动态语言 + 手写 ARM64 JIT + 异步引擎 + 模块缓存 + Agent 原生 IPC 栈，全部塞进一个零第三方依赖的 C11 内核。

TinyJIT 不是来当又一个“礼貌性臃肿”的运行时的。它只回答一个残酷问题：**一门真正的 JIT 语言，内存到底能压到多小？** 答案小得有点不讲武德。

![TinyJIT 英文 Benchmark 矩阵](docs/benchmark_summary_en.png)

*9 种 workload × 9 种语言 —— 运行时间与峰值 RSS 一图打穿。*

## 为什么它不讲道理

- **内存直接蒸发。** 4 字节 tagged value、4 字节 VM 栈槽、1–6 字节字节码、零 per-object `malloc` 头、8–12 字节紧凑数值、8/12 字节固定形状对象。每一个字节都必须证明自己存在的意义。
- **有 JIT 的战力，没有 JIT 的税。** 冷代码 **0 字节 JIT 映射**；热代码通过 OSR、guarded specialization、未装箱 raw 递归快路径、临时 SSA IR/寄存器分配、共享 cold stub 和持久化 `.tjmb` native code blob 全速起飞。
- **为内存榜而生的降维打击。**
  - **MerkleTrees 17：** 16.95 MiB —— 峰值 RSS 最多比 Node.js 低 **13 倍**。
  - **JSON SerDe canada 15：** 77.66 MiB —— 比 Node.js 低 **4 倍**，比 Rust 低 **7.4 倍**。
  - **HTTP Server 3000：** 2.80 MiB —— 比 C++ 低 **3.4 倍**，比 Node.js 低 **72 倍**，耗时仅 149 ms。
- **连 C++ 的内存都能打。** 18 组对比中，TinyJIT 有 6 组峰值 RSS 低于 C++；HTTP Server 500/3000 和 JSON SerDe sample 5000 的运行时间也快过 C++，而且 TinyJIT 每次启动还在现场编译源码。
- **这是完整语言，不是演示玩具。** 强制静态类型检查与推导、闭包、类、struct、typed array、裸内存、Map、正则、模块、`async/await`、协程、fiber、pthread、真并行循环、子进程、C FFI、JSON、HTTP、MD5、crypto、内嵌 ARM64 汇编，全部自带。
- **为 Agent 集群而生。** Zygote fork-per-task + COW、亚毫秒级热启动、极薄 `tinyjit-ipc-cli`、artifact + 原生 JIT 共享缓存 daemon，让成千上万次任务启动便宜到像不要钱。
- **没有借口。** 一个零依赖 C11 代码库。没有 LLVM、没有 V8、没有 libuv、没有藏在 “hello world” 后面的 50 MB 运行时。

## 它意味着什么

TinyJIT 是 **AI Agent 沙箱、高并发无服务器 Worker、边缘运行时、嵌入式胶水语言，以及拒绝在代码干活前先交“运行时税”的内存偏执狂工程师** 的不公平优势。

别的运行时要求更多内存。TinyJIT 问你：你为什么觉得自己需要内存？

## 快速开始

```sh
make
./tj examples/hello.tj
make test
```

## 深入阅读

- [Agent 规范](docs/AGENT_SPEC.md) —— 完整语法、类型、运行时与 IPC 协议
- [语言参考](docs/LANGUAGE_CN.md) —— 语法与标准库
- [架构设计](docs/DESIGN_CN.md) —— VM、紧凑堆、GC 与 ARM64 JIT
- [preview_1 深度解析](docs/PREVIEW_1_CN.md) —— 优化引擎与极限内存技巧
- [模块缓存](docs/MODULE_CACHE_CN.md) · [并发模型](docs/CONCURRENCY_CN.md) · [Zygote IPC](docs/ZYGOTE_IPC_CN.md)
