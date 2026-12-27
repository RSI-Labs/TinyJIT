# temp 启动 + 100 次随机数读写 benchmark

## 工作负载

每个实现启动后执行 100 轮：

1. 生成一个 `0..999999` 的随机整数；
2. 写入 `temp/state.txt`（`"<number>\n"`）；
3. 立即从同一文件读回并校验内容完全一致；
4. 循环 100 次后输出 `ok 100`。

因此每次运行大约包含 100 次文件写 + 100 次文件读（每次 write/read 都
重新打开/关闭文件），测试“进程/任务启动 + 真实文件 I/O”的综合成本。

## 环境与测量

- Apple M1 Pro，macOS arm64；
- 每个目标先预热 2 次，再测量 25 次；
- C++/Rust/Go/Python/Node/Bun/QuickJS 是冷进程启动，时间包含进程启动和
  Python `subprocess` 驱动开销；
- TinyJIT IPC：预热父进程通过 Unix domain socket 服务，常驻 Python 客户端
  直接发送请求，不启动新的 `tj` 客户端进程；测量服务端
  `accept + fork + 子进程执行 100 轮读写 + IPC` 的端到端延迟；
- `TinyJIT cold (ref)` 是额外参考项，表示普通冷启动 `./tj run_task.tj`；
- 峰值 RSS：冷进程通过 `/usr/bin/time -l` 测量（每个目标 3 次取最大）；
  `TinyJIT IPC parent server` 通过 `ps -o rss=` 测量常驻父进程；
- 所有实现输出均为 `ok 100`，校验通过。

## 结果（25 次）

| 实现 | 最好 (ms) | 中位数 (ms) | 平均 (ms) |
| --- | ---: | ---: | ---: |
| **TinyJIT IPC** | **8.241** | **8.664** | **8.725** |
| C++ (clang++ -O2) | 11.202 | 13.206 | 13.290 |
| Rust (rustc -O) | 10.862 | 12.156 | 12.157 |
| Go | 11.261 | 12.874 | 13.019 |
| Python | 41.385 | 43.725 | 44.355 |
| Node.js | 46.943 | 49.659 | 50.164 |
| Bun | 26.257 | 27.421 | 27.804 |
| QuickJS | 12.136 | 13.132 | 13.152 |
| TinyJIT cold (ref) | 11.438 | 12.799 | 13.115 |

## 内存结果（峰值 RSS）

| 实现 | 峰值 RSS (MB) |
| --- | ---: |
| C++ | 1.42 |
| Rust | 1.56 |
| Go | 3.83 |
| Python | 15.67 |
| Node.js | 42.89 |
| Bun | 26.84 |
| QuickJS | 2.14 |
| TinyJIT cold (ref) | 1.92 |
| **TinyJIT IPC parent server** | **1.61** |

说明：`TinyJIT IPC` 每次任务会 fork 一个子进程；子进程逻辑 RSS 与 standalone
TinyJIT 参考（约 1.92 MB）同量级，但只读 Program/VM 页通过 COW 与父进程共享，
物理内存增量远小于 1.92 MB，不能把父进程 RSS 与每个子进程 RSS 直接相加。

## 结论

1. **TinyJIT IPC 时间仍最快，但被 100 次文件 I/O 稀释**
   - 中位数 8.664 ms，比 C++（13.206 ms）快约 **1.52x**，比 Rust
     （12.156 ms）快约 **1.40x**，比 Go（12.874 ms）快约 **1.49x**；
   - 比 QuickJS（13.132 ms）快约 **1.52x**，比 Bun/Python/Node 快
     **3–6x**；
   - 比 TinyJIT 冷启动（12.799 ms）快约 **1.48x**。

2. **I/O 占了大头**
   - 之前“只读一次文件/本机信息”的 benchmark 中，TinyJIT IPC 中位数约
     0.52 ms，比冷进程快约 8x；
   - 这里执行 100 轮 write/read 后，TinyJIT IPC 也升到约 8.7 ms，说明
     约 6–8 ms 主要是 200 次文件 open/read/write/close 和 fork/COW 固定成本，
     语言启动差异只占其中一部分。

3. **对 C++/Rust/Go 的优势不是数量级**
   - C++/Rust/Go 冷启动加 100 轮文件操作约 12–13 ms，TinyJIT IPC 约 8.7 ms；
   - 如果任务计算/I/O 更多，启动成本会被进一步摊薄，三类实现会越来越接近；
   - TinyJIT 的主要优势仍在“任务多、每个任务工作很短、需要隔离”的 agent glue
     场景，以及避免 Node/Python/Bun 这类重运行时启动成本。

4. **RAM 优势明显**
   - TinyJIT IPC 常驻父进程仅 **1.61 MB**，TinyJIT 冷进程 **1.92 MB**；
   - 远低于 Python（15.67 MB）、Bun（26.84 MB）、Node.js（42.89 MB）；
   - 略高于 C++（1.42 MB）和 Rust（1.56 MB），与 QuickJS（2.14 MB）相比略低；
   - 并且 Zygote 子进程通过 COW 共享父进程只读页，多任务并发时物理内存不会
     按子进程数线性增长。

## 复现

```sh
cd /Users/xinranwang/ZCodeProject/tinyjit/preview_1
python3 temp/benchmark.py --runs 25
```

端口实现位于 `temp/ports/`，TinyJIT Zygote 应用为
`temp/ports/run_task_zygote.tj`，普通 TinyJIT 实现为
`temp/ports/run_task.tj`。
