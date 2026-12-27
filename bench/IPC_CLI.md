# tinyjit-ipc-cli 启动速度对比

`tinyjit-ipc-cli` 是独立的极薄 Zygote Unix Socket 客户端，只链接 libc /
libSystem，不包含编译器、VM、堆、JIT、FFI 或网络栈代码。当前 macOS arm64
构建大小为 **34,240 bytes**。

## 构建

```sh
make                    # 同时构建 tj 和 tinyjit-ipc-cli
make ipc-cli            # 只构建 tinyjit-ipc-cli
```

## 测量协议

- 机器：Apple Silicon，macOS arm64；
- 服务端：`./tj --jit-threshold 4 --zygote SOCKET bench/startup_ports/startup_zygote.tj`；
- 任务：空任务 `noop_task()`，用于隔离纯客户端启动 + IPC/fork 成本；
- 每个路径先预热，再交错随机执行 100 次；
- 时间：Python `perf_counter` 包裹 `subprocess.run`，**包含进程启动和 Python
  subprocess 开销**（`/usr/bin/true` 作为同一驱动的启动下限基线）；
- 所有命令 stdout/stderr 重定向到 `/dev/null`；
- 直接 IPC 行为 Python 宿主进程内复用 Unix socket，不启动新客户端进程，
  代表常驻 agent/supervisor 的下限。

## 结果（100 次，交错执行）

| 路径 | 最好 (ms) | 中位数 (ms) | P90 (ms) | 平均 (ms) |
| --- | ---: | ---: | ---: | ---: |
| `/usr/bin/true` 基线 | 2.246 | 2.814 | 3.384 | 2.869 |
| `tinyjit-ipc-cli --version` | 2.838 | 3.532 | 4.167 | 3.574 |
| **`tinyjit-ipc-cli SOCKET noop_task`** | **3.481** | **4.081** | **4.722** | **4.155** |
| **`TINYJIT_SOCKET=SOCKET tinyjit-ipc-cli noop_task`** | **3.346** | **4.086** | **4.770** | **4.156** |
| `tj --zygote-call SOCKET noop_task` | 4.149 | 4.766 | 5.520 | 4.898 |
| 常驻 Python 宿主直连 IPC | 0.383 | 0.591 | 0.751 | 0.602 |

## 结论

- 每次走 shell / agent tool 的调用中，`tinyjit-ipc-cli` 比
  `tj --zygote-call` 中位数快约 **0.68 ms（约 14%）**，最好快约 **0.67 ms**；
  环境变量指定 socket 与位置参数路径基本一致；
- `tinyjit-ipc-cli` 只比最小空进程 `/usr/bin/true` 高约 **0.8–1.2 ms**，
  这部分包含 Unix socket 连接、Zygote fork/COW 子进程、任务执行与响应读取，
  客户端自身已接近动态链接 C 可执行文件的最小启动成本；
- 二进制去掉 VM/compiler 依赖、使用 `-Os` 单文件构建、
  `-fno-asynchronous-unwind-tables`、`-fno-unwind-tables`、
  `-fomit-frame-pointer`、`-Wl,-dead_strip`（macOS）/
  `-Wl,--gc-sections -Wl,--strip-all`（Linux），热路径只使用栈缓冲区、
  单次 `writev` 发送请求、直写 stdout/stderr，避免 stdio/malloc 初始化；
- 如果宿主进程能常驻并直接复用连接，仍然应该走直接 IPC（本机约 0.59 ms p50）；
  `tinyjit-ipc-cli` 是给只能通过 CLI/shell 调用的 agent 使用的最快路径。

## 复现

```sh
make
python3 bench/ipc_cli_compare.py --runs 100
```

脚本会启动临时 Zygote 服务、交错测量并自动清理 socket 和服务端进程。
