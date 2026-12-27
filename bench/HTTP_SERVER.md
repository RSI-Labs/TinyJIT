# Programming Language Benchmarks — http-server

来源：<https://programming-language-benchmarks.vercel.app/problem/http-server>

## Benchmark 协议

`bench.yaml`：

- 单元测试：输入 `10`、`50`（输出 `55`、`1275`）
- 正式测试：输入 `500`、`3000`（输出 `125250`、`4501500`）

每个实现需要：

1. 在进程内启动一个本地 HTTP server（随机端口）；
2. 并发发送 `n` 个 `POST` 请求，body 为 `{"value": i}`；
3. server 解析 JSON 并返回 `i` 的十进制文本；
4. client 读取全部响应，求和并打印。

## TinyJIT 实现

现在已经把运行这个 benchmark 需要的能力加进 TinyJIT：

- 非阻塞 TCP socket 内置：`tcp_listen`、`tcp_connect`、`sock_accept`、
  `sock_read`、`sock_write`、`sock_close`、`sock_error`；
- 事件循环：`net_watch(fd, events)`、`net_wait(timeout_ms)`、
  `net_ready(index)`；macOS 使用 kqueue，Linux 使用 epoll；
- 字符串/数组辅助：`array(n, fill)`、`char_code(s, i)`、
  `str_slice(s, start, count)`、`str_find(s, needle, start)`、`random(n)`；
- CLI：`--arg N` 配合 `arg()` 传入 benchmark 输入 `n`。

运行时只提供 socket 和就绪通知；以下逻辑全部由 TinyJIT 语言代码实现
（`bench/http_server.tj`）：

- 非阻塞 HTTP server 和 client 状态机；
- 并发连接窗口 128（避免超过 macOS listen backlog，同时保持事件驱动并发）；
- 请求/响应缓冲、`Content-Length` 解析、JSON 中 `"value"` 数字解析；
- 每条连接 `Connection: close`，client 读到 EOF 后累加结果。

全部 HTTP/JSON/状态机代码会被 TinyJIT JIT 编译；`make http-server` 可复现。

## 本机参考运行（Apple M1 Pro）

直接使用 PLB 仓库 `bench/algorithm/http-server` 的现有实现，未改算法；
Go 使用 `CGO_ENABLED=0`（Go 1.22 默认 cgo 二进制在本机 macOS 26 上缺 LC_UUID）。
Rust 使用仓库的 `1.rs`（axum 0.6 + hyper 0.14 + tokio 1，Cargo release/LTO）。
PLB 仓库没有 C++ http-server 实现，因此 C++ 使用本仓库的
`bench/http_server_boost.cpp`（Boost.Beast/Asio 1.85，clang++ -O3，
最多 8 个 Asio worker，全部 n 个请求并发，每连接一次请求）。
3 次运行，取最好 wall time、最大 peak RSS：

| 输入 | 实现 | 时间 | 峰值 RSS |
|---:|---|---:|---:|
| 500 | Rust axum/hyper | 0.01 s | 15.9 MB |
| 500 | **TinyJIT JIT（http_server.tj）** | **0.02 s** | **1.8 MB** |
| 500 | TinyJIT interpreter（`--no-jit`） | 0.01 s | 1.7 MB |
| 500 | Go 1.22（1.go） | 0.03 s | 40.3 MB |
| 500 | Bun 1.1 JIT（1.bun.js） | 0.06 s | 43.5 MB |
| 500 | C++ Boost.Beast | 0.07 s | 4.3 MB |
| 500 | Bun 1.1 AOT --minify | 0.12 s | 41.3 MB |
| 500 | Python 3.12（1.py） | 0.27 s | 31.0 MB |
| 500 | Node 24（1.js） | 0.39 s | 82.1 MB |
| 3000 | Rust axum/hyper | 0.08 s | 79.3 MB |
| 3000 | **TinyJIT JIT（http_server.tj）** | **0.10 s** | **1.9 MB** |
| 3000 | TinyJIT interpreter（`--no-jit`） | 0.13 s | 1.7 MB |
| 3000 | Bun 1.1 JIT（1.bun.js） | 0.16 s | 61.3 MB |
| 3000 | Bun 1.1 AOT --minify | 0.16 s | 59.5 MB |
| 3000 | Go 1.22（1.go） | 0.22 s | 146.0 MB |
| 3000 | C++ Boost.Beast | 0.23 s | 10.2 MB |
| 3000 | Node 24（1.js） | 1.14 s | 317.5 MB |
| 3000 | Python 3.12（1.py） | 1.19 s | 36.5 MB |

Bun AOT 在这个 benchmark 上同样没有明显优势：输入 3000 与 Bun JIT 都是 0.16 s，
输入 500 甚至因为启动/冷启动波动从 0.06 s 变成 0.12 s；RSS 基本同一量级。

TinyJIT 输入 3000 的 JIT 内部统计（`./tj --arg 3000 --json bench/http_server.tj`）：

| 指标 | 数值 |
| --- | ---: |
| 原生代码 | 18,688 B，7 个函数，2 个 chunk / 32 KiB 映射 |
| 堆历史峰值 | 28,456 B |
| GC 次数 | 347 |
| GC 辅助缓冲峰值 | 1,536 B |
| 值栈峰值 | 216 B |
| tracked allocation | 65,860 B |
| 峰值 RSS（含网络缓冲/内核 socket 等） | 1.9 MB |

注意：TinyJIT 的并发窗口固定为 128，而 Bun/Go/Node 同时挂起全部 `n` 个请求，
Python 使用线程池；Rust/C++ 也会同时挂起全部 n 个请求，各实现的连接关闭/
keep-alive 策略也不同。因此这是同协议下的
实现对比，不应把 0.13 s 当成与网站 EPYC 数据直接可比的绝对排名。

### C++ / Rust 对比

- 输入 500：Rust 0.01 s / 15.9 MB，C++ 0.07 s / 4.3 MB，TinyJIT 0.02 s / 1.8 MB。
- 输入 3000：Rust 0.08 s / 79.3 MB，C++ 0.23 s / 10.2 MB，TinyJIT 0.10 s / 1.9 MB。
- Rust（axum/hyper）最快，但 RSS 随并发连接数上升明显；C++（Boost.Beast）
  在这份实现里比 Rust 慢约 2.9x（输入 3000），但 RSS 低很多；TinyJIT 输入 3000
  比 C++ 快约 2.3x、RSS 低约 5.4x，比 Rust 慢约 1.25x、RSS 低约 42x。
- C++ 的一次输入 3000 运行出现过 7.94 s 的调度抖动，其余两次为 0.23 s；
  上表使用最好值，TinyJIT/Rust/Go 的多次运行更稳定。

## 网站发布数据（参考）

2025-08-01，AMD EPYC 7763 x86_64 4 核：

### 输入 500（部分）

| 实现 | 时间 | 峰值内存 |
| --- | ---: | ---: |
| Go 1-http2.go | 22 ms | 23.8 MB |
| Go 2-m.go | 24 ms | 26.6 MB |
| Rust 1-m.rs | 44 ms | 19.0 MB |
| Go 1-m.go | 70 ms | 36.9 MB |
| Rust 2-m.rs | 82 ms | 22.8 MB |
| Bun 1.bun.js | 95 ms | 53.6 MB |
| Deno 1.ts / 2.ts | 167 ms | 94.4–94.7 MB |
| Node 1.js | 344 ms | 85.4 MB |
| CPython 1.py | 1182 ms | 22.8 MB |

### 输入 3000（部分）

| 实现 | 时间 | 峰值内存 |
| --- | ---: | ---: |
| Go 1-http2.go | 119 ms | 56.1 MB |
| Rust 1-m.rs | 219 ms | 80.3 MB |
| Bun 1-m.bun.js | 261 ms | 73.4 MB |
| Rust 2-http2.rs | 284 ms | 50.0 MB |
| Rust 2-m.rs | 349 ms | 78.0 MB |
| Go 1-m.go | 378 ms | 172.9 MB |
| Deno 1-m.ts | 654 ms | 246.4 MB |
| Node 1.js | 2352 ms | 268.4 MB |
| CPython 1.py | 2324 ms | 27.6 MB |

## 结论

- 这个 benchmark 的核心是 **HTTP server + client 并发/事件循环 + 协议栈**，
  不是纯语言计算；TinyJIT 现在用 kqueue/epoll + 非阻塞 socket + 语言级状态机
  实现了完整协议流程，输入 10/50/500/3000 输出全部正确。
- 本机结果中 TinyJIT 与 Go/Bun 处于同一速度档，且峰值 RSS 只有约 1.7–1.9 MB，
  明显低于其他运行时；它的 JIT 与解释器速度几乎相同，说明这个负载主要耗时在
  内核网络与系统调用，而不是语言计算。
- Rust axum/hyper 最快但内存最高档；C++ Boost.Beast 内存较低但速度一般；
  TinyJIT 在速度接近 Rust/Go 的同时保持 1–2 MB 级 RSS。
