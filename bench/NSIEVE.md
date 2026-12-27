# nsieve benchmark 对比（最新复测）

题目与测试参数：
[Programming Language Benchmarks — nsieve](https://programming-language-benchmarks.vercel.app/problem/nsieve)

- 算法：`nsieve(n)` 用布尔 sieve 统计 `n` 以内的素数；
- 循环 `i = 0..2`，依次计算 `10000 << (n - i)`；
- 本次复测输入：`10`、`12`；
- 所有实现的 stdout 均与 C 参考实现逐字节比对一致。

## TinyJIT 实现

见 `bench/nsieve.tj`：

- `byte_array(n)` / `u8_array(n)`：每元素 1 B，输入 `12` 最大数组约
  `40,960,000 B = 39.06 MiB`；
- 内层 sieve 循环由 ARM64 JIT 编译，`byte_array` 走内联快路径；
- 运行方式：

```sh
./tj --arg 10 bench/nsieve.tj
./tj --no-jit --arg 10 bench/nsieve.tj
./tj --arg 12 bench/nsieve.tj
```

## 复测环境与协议

- 机器：Apple M1 Pro，32 GB，macOS arm64；
- 时间：Python `perf_counter` 包裹 `/usr/bin/time -l` 子进程，包含进程启动与运行时初始化；
- 内存：`/usr/bin/time -l` 的 `maximum resident set size`（峰值 RSS）；
- 轮次：输入 `10` 取 3 次最好/中位数；输入 `12` 取 2 次最好/中位数；
- 表中 MB 按 `1,048,576 B` 计算；
- 参考实现：
  - C：clang 17 `-O3`，`unsigned char`（1 B/元素）；
  - C++：clang++ 17 `-O3`，`std::vector<bool>`（位压缩）；
  - Rust：rustc 1.101.0-nightly `-O`，`Vec<bool>`；
  - Go 1.22.4：`[]bool`；
  - Java 20：`boolean[]`；
  - Node.js 24.8.0 / Bun 1.1.21 / Deno 2.4.0 / QuickJS 2026-06-04：`Uint8Array`；
  - Python 3.12.6：`[True] * m` 列表；
  - LuaJIT 2.1.1795877850 / Lua 5.4.6：标准 table 布尔标志。

## 结果

### 输入 10

| 实现 | 最好时间 (ms) | 中位数 (ms) | 峰值 RSS (MB) |
| --- | ---: | ---: | ---: |
| **TinyJIT JIT（`byte_array`）** | **615.9** | **616.7** | **11.7** |
| TinyJIT（`--no-jit`） | 2790.3 | 2843.3 | 11.5 |
| C（clang -O3，`unsigned char`） | 48.6 | 49.4 | 13.6 |
| C++（clang++ -O3，`vector<bool>`） | 99.9 | 102.1 | 2.6 |
| Rust（rustc -O，`Vec<bool>`） | 48.3 | 49.1 | 13.8 |
| Go 1.22.4（`[]bool`） | 51.1 | 54.5 | 21.6 |
| Java 20（`boolean[]`） | 123.3 | 127.6 | 59.8 |
| Node.js 24.8.0（`Uint8Array`） | 110.1 | 110.2 | 61.6 |
| Bun 1.1.21（`Uint8Array`） | 81.5 | 81.8 | 47.3 |
| Deno 2.4.0（`Uint8Array`） | 102.0 | 102.4 | 71.9 |
| QuickJS 2026-06-04（`Uint8Array`） | 1417.1 | 1421.1 | 16.8 |
| Python 3.12.6（list） | 2659.4 | 2685.3 | 151.7 |
| LuaJIT 2.1（table） | 217.7 | 224.4 | 225.9 |
| Lua 5.4.6（table） | 1846.4 | 1875.2 | 644.9 |

### 输入 12

| 实现 | 最好时间 (ms) | 中位数 (ms) | 峰值 RSS (MB) |
| --- | ---: | ---: | ---: |
| **TinyJIT JIT（`byte_array`）** | **2594.7** | **2600.6** | **40.9** |
| TinyJIT（`--no-jit`） | 11380.6 | 11383.7 | 40.8 |
| C（clang -O3，`unsigned char`） | 288.0 | 289.4 | 69.8 |
| C++（clang++ -O3，`vector<bool>`） | 391.4 | 391.8 | 7.5 |
| Rust（rustc -O，`Vec<bool>`） | 293.5 | 296.5 | 69.9 |
| Go 1.22.4（`[]bool`） | 299.5 | 301.2 | 72.8 |
| Java 20（`boolean[]`） | 382.1 | 383.8 | 111.6 |
| Node.js 24.8.0（`Uint8Array`） | 443.0 | 473.7 | 113.4 |
| Bun 1.1.21（`Uint8Array`） | 382.9 | 396.4 | 98.5 |
| Deno 2.4.0（`Uint8Array`） | 430.1 | 430.3 | 123.1 |
| QuickJS 2026-06-04（`Uint8Array`） | 5955.7 | 5967.1 | 51.0 |
| Python 3.12.6（list） | 12119.5 | 12178.0 | 562.5 |
| LuaJIT 2.1（table） | 1031.2 | 1043.6 | 897.9 |
| Lua 5.4.6（table） | 8105.9 | 8287.2 | 2564.9 |

## 对比结论

### 时间

- TinyJIT JIT 相对自身解释器提速：
  - 输入 10：**4.53x**（2790.3 → 615.9 ms）；
  - 输入 12：**4.39x**（11380.6 → 2594.7 ms）。
- 原生 C/C++/Rust/Go 仍然最快：
  - 输入 10 分别比 TinyJIT 快 **12.7x / 6.2x / 12.8x / 12.1x**；
  - 输入 12 分别比 TinyJIT 快 **9.0x / 6.6x / 8.8x / 8.7x**。
- JVM/JS 引擎：
  - Java 比 TinyJIT 快 **5.0x / 6.8x**（输入 10/12）；
  - Node.js 快 **5.6x / 5.9x**；
  - Bun 快 **7.6x / 6.8x**；
  - Deno 快 **6.0x / 6.0x**。
- 动态解释器/轻量 JIT：
  - TinyJIT 比 QuickJS 快 **2.30x / 2.30x**；
  - TinyJIT 比 Python 快 **4.32x / 4.67x**；
  - TinyJIT 比 Lua 5.4 快 **3.00x / 3.12x**；
  - LuaJIT 比 TinyJIT 快 **2.83x / 2.52x**。

### 内存

- TinyJIT 输入 10 / 12 的峰值 RSS 仅 **11.7 MB / 40.9 MB**，几乎由
  `byte_array` 的 1 B/元素数据决定（输入 12 理论数据 39.06 MiB）。
- 相比同样使用 1 B 标志的运行语言，TinyJIT 输入 12 的 RSS 低于：
  - QuickJS：**40.9 vs 51.0 MB**（低约 20%）；
  - Node.js：**40.9 vs 113.4 MB**（约 1/2.8）；
  - Bun：**40.9 vs 98.5 MB**（约 1/2.4）；
  - Deno：**40.9 vs 123.1 MB**（约 1/3.0）；
  - Java：**40.9 vs 111.6 MB**（约 1/2.7）；
  - Python：**40.9 vs 562.5 MB**（约 1/13.8）；
  - LuaJIT：**40.9 vs 897.9 MB**（约 1/22.0）；
  - Lua 5.4：**40.9 vs 2564.9 MB**（约 1/62.7）。
- 与 C/Rust/Go 的关系：
  - 输入 10 TinyJIT（11.7 MB）低于 C（13.6 MB）、Rust（13.8 MB）、Go（21.6 MB）；
  - 输入 12 TinyJIT（40.9 MB）也低于实测 C/Rust（约 70 MB）和 Go（72.8 MB）——
    后两者的三个连续 sieve 大数组在进程退出前被分配器保留，使 RSS 峰值包含历史数组页；
    TinyJIT 的堆收缩/复用策略将峰值压在单个最大 `byte_array` 附近。
- 唯一明显比 TinyJIT 更省内存的是 C++ `std::vector<bool>` 位压缩实现：
  输入 10 为 2.6 MB、输入 12 为 7.5 MB（约 1 bit/元素）。TinyJIT 的 `byte_array`
  是 1 B/元素，约多 8 倍理论数据空间，换来不依赖位操作的内联 byte 读写快路径；
  若未来加入 bit-packed bitset typed array，可进一步逼近 C++ 的内存下限。

### 本次 TinyJIT 内部统计

| 指标 | 输入 10 | 输入 12 |
| --- | ---: | ---: |
| JIT 编译函数 / 总函数 | 1 / 4 | 1 / 4 |
| 原生代码 / 映射 | 5,264 B / 16,384 B | 5,264 B / 16,384 B |
| JIT 调用 / 解释器调用 | 3 / 11 | 3 / 11 |
| 堆峰值 used / capacity | 10,240,176 / 10,256,384 B | 40,960,164 / 40,976,384 B |
| 运行结束堆容量 | 2,572,288 B | 10,256,384 B |
| GC 次数 / 辅助峰值 | 4 / 288 B | 4 / 288 B |
| 值栈峰值 | 104 B | 104 B |

## 复现

```sh
make
python3 bench/nsieve_compare.py
```

各语言源码位于 `bench/nsieve_ports/`，QuickJS/Lua 使用 `bench/nsieve_quickjs.js`
和 `bench/nsieve.lua`；驱动脚本会编译临时二进制、校验所有语言输出一致，并输出
完整 Markdown 表格。

> 说明：Programming Language Benchmarks 网站结果生成于 AMD EPYC 7763（x86_64），
> 与本机 Apple M1 Pro 不按秒直接比较；上表均为同一台 M1 Pro 上按相同进程计时/RSS
> 口径复测的结果。
