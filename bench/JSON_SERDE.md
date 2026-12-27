# Programming Language Benchmarks — json-serde

来源：<https://programming-language-benchmarks.vercel.app/problem/json-serde>

## Benchmark 协议

PLB 的 `bench/algorithm/json-serde/bench.yaml`：

- 数据文件：`sample.json`（约 2.4 KB）、`canada.json`（约 2.1 MB）
- 单元测试：`sample 10`、`canada 3`
- 正式输入：`sample 5000`、`canada 15`
- 语义：
  1. 读取 `<file>.json`；
  2. 解析一次，对紧凑 `JSON.stringify` 结果计算 MD5 并输出；
  3. 再解析 `n` 次放入数组，对数组的紧凑 `JSON.stringify` 结果计算 MD5 并输出。

官方期望输出：

```text
sample 10:
9f8a9edb47ee2f885325cdc8a18591f4
80bf2dee6461725c8200bfced3c695b7

canada 3:
07fd9a46e2a508c189b6657d6576431c
8ba0fc0ddba86f9a3b96c91b6f0ce143
```

TinyJIT 实现位于 `bench/json_serde.tj`，输出已与 Node、Bun、Deno、Python、
Go、Ruby 以及 Rust 参考实现逐字节对比一致。

## TinyJIT 实现要点

本轮为语言运行时增加了：

- `str_arg()`：读取 CLI 的 `--str-arg S` 字符串参数；
- `read_file(path)`：二进制读取文件到紧凑字符串对象；
- `json_parse(source)`：JSON 解析为语言对象/数组；
- `json_stringify(value)`：紧凑 JSON 序列化；
- `md5_hex(value)`：对字符串计算小写 32 位 MD5。

### 数据结构

- JSON object 使用紧凑 `HJ_MAP` 堆对象：
  `[header][key0][value0][key1][value1]...`，保持输入 key 顺序；
  key 是普通字符串对象，GC 会扫描并重定位所有 key/value。
- JSON array 复用普通 `HJ_ARRAY`；数字解析为 `f64`；`true/false/null` 复用
  `TJ_TRUE`/`TJ_FALSE`/`TJ_NIL`。
- JSON object 同时支持 `v.field` 形式的点属性读取和写入（按编译期 key 名匹配）。
- 解析器递归深度限制为 256；解析过程中把临时结果压在 VM 值栈上作为 GC roots。

### 序列化与浮点格式

- `json_stringify` 使用两遍遍历：第一遍计算精确字节长度，第二遍直接写入
  一次性分配的堆字符串，不产生同等大小的临时输出缓冲。
- 数字输出遵循 ECMAScript `Number::toString` / `JSON.stringify` 规则：
  最短可往返十进制、定点/科学计数法切换阈值、指数不补前导零。
  这修复了 `%g` 把 `90.0` 输出成 `9e+01` 之类与 JS/Python 不一致的问题。
- 为 `f64 -> 十进制字符串` 增加了有界缓存（按 64-bit 浮点位模式索引，
  最多 131,072 槽，80% 装载率，字符串存紧凑 arena）。`canada.json` 中约
  9.2 万个不同浮点值只需格式化一次，后续重复值和 `stringify` 两遍遍历直接
  命中缓存。缓存仅在首次 JSON 序列化时惰性分配，普通非 JSON 程序不占这部分内存。
- `jo_write` 对连续字符串/数字使用 `memcpy`，避免逐字节写入检查。

### 堆增长时的峰值内存

之前的连续堆扩容在 `mmap` 大堆时会“新映射 + 复制 + 释放旧映射”，复制期间
旧堆和新堆同时驻留，导致 RSS 峰值接近容量的两倍。现在：

- 堆增长超过 256 KiB 后，一次性保留 512 MiB 的 `PROT_NONE` 虚拟地址空间
  （只是地址空间，不占物理 RSS）；
- 每次扩容只用 `mprotect` 提交新页，旧数据留在原地，不再复制；
- 收缩时按页回收尾部，并在支持的平台用 `madvise` 释放物理页；
- 若 `mmap`/`mprotect` 失败，自动回退到原有复制扩容路径。

仅这一项把 `canada 15` 的峰值 RSS 从约 143 MB 降到约 77 MB，把
`sample 5000` 从约 16.7 MB 降到约 9.4 MB，同时堆指针更稳定。

## 本机实测（Apple M1 Pro）

测试机：Apple M1 Pro（10 核）、32 GB、macOS 26.5 arm64。

方法：

- `/usr/bin/time -l` 测 wall time 与 maximum resident set size（峰值 RSS）；
- 每个实现每个输入跑 3 次，表中为最好时间与最大峰值 RSS；
- 输出均与官方 MD5 逐字节校验；
- 参考实现直接使用 PLB 仓库的 `1.js`、`1.ts`、`1.py`、`1.go`、`1.rb`、
  `1.rs`；
- 版本：Node 24.8.0、Bun 1.1.21、Deno 2.4.0、Python 3.12.6、Go 1.22.4、
  Ruby 2.6.10（无 YJIT）、Rust nightly 1.101.0。Rust 的 `serde_json`
  启用了 `preserve_order` 与 `float_roundtrip`，否则 key 顺序或浮点解析
  会与参考 MD5 不一致；Go 用 `go build` 预编译后运行，避免把编译时间计入。

### 输入 `sample 5000`

| 语言 / 运行时 | 最好时间 | 中位时间 | 峰值 RSS |
| --- | ---: | ---: | ---: |
| **TinyJIT（JIT）** | **40 ms** | 40 ms | **9.4 MB** |
| TinyJIT（`--no-jit`） | 40 ms | 40 ms | 9.3 MB |
| Bun 1.1 | 60 ms | 60 ms | 52.5 MB |
| Rust 1.101 | 50 ms | 50 ms | 73.1 MB |
| Node 24 | 80 ms | 80 ms | 77.4 MB |
| Go 1.22 | 100 ms | 100 ms | 19.6 MB |
| Deno 2.4 | 110 ms | 110 ms | 100.3 MB |
| Python 3.12 | 150 ms | 150 ms | 45.1 MB |
| Ruby 2.6 | 230 ms | 230 ms | 52.7 MB |

### 输入 `canada 15`

| 语言 / 运行时 | 最好时间 | 中位时间 | 峰值 RSS |
| --- | ---: | ---: | ---: |
| Bun 1.1 | 330 ms | 330 ms | 201.9 MB |
| Rust 1.101 | 370 ms | 380 ms | 607.4 MB |
| Node 24 | 450 ms | 460 ms | 325.7 MB |
| Go 1.22 | 520 ms | 520 ms | 111.6 MB |
| **TinyJIT（JIT）** | **660 ms** | 670 ms | **77.6 MB** |
| TinyJIT（`--no-jit`） | 670 ms | 670 ms | 77.0 MB |
| Deno 2.4 | 980 ms | 980 ms | 502.8 MB |
| Python 3.12 | 1250 ms | 1260 ms | 249.1 MB |
| Ruby 2.6 | 1480 ms | 1500 ms | 165.7 MB |

### TinyJIT 内部统计

| 指标 | `sample 5000` | `canada 15` |
| --- | ---: | ---: |
| JIT native code | 3,400 B | 0 B（循环 16 次，低于默认阈值 64） |
| 堆容量历史峰值 | 7,421,952 B | 67,010,560 B |
| GC 次数 | 19 | 10 |
| GC 辅助缓冲峰值 | 32,896 B | 65,664 B |
| 值栈峰值 | 44 B | 44 B |
| 峰值 RSS | 9.4 MB | 77.6 MB |

## 分析

- **内存**：TinyJIT 在两个输入上都是本地表中峰值 RSS 最低的实现：
  `sample 5000` 为 9.4 MB（Rust 73.1 MB、Bun 52.5 MB、Node 77.4 MB）；
  `canada 15` 为 77.6 MB（Go 111.6 MB、Ruby 165.7 MB、Bun 201.9 MB、
  Python 249.1 MB、Node 325.7 MB、Rust 607.4 MB）。`canada 15` 的堆峰值
  约 67 MB，其中包含 15 份解析结果和约 31 MB 的序列化输出字符串；RSS 与
  堆容量基本接近，说明大堆扩容不再产生旧/新两份副本的瞬时叠加。
- **速度**：`sample 5000` TinyJIT 40 ms 为本地最快；`canada 15` 660 ms，
  快于 Python（1.25 s）、Deno（0.98 s）、Ruby（1.48 s），慢于 Rust
  （0.37 s）、Bun（0.33 s）、Node（0.45 s）、Go（0.52 s）。
- **瓶颈**：`canada 15` 主要耗时在 C 运行时内建函数而非字节码循环：
  首次遇到约 9.2 万个不同浮点值时，每个值用 `snprintf`/`strtod` 循环寻找
  最短可往返表示；之后两遍序列化和 15 份重复数据都命中缓存。JIT 对结果影响
  很小（`canada 15` 的循环只有 16 次迭代，默认阈值下甚至不会编译 native
  code）；若要进一步提速，方向是引入更快的 Ryu/Grisu 风格最短浮点转换，
  而不是继续优化字节码循环。
- **与网站历史数据的方向一致**：PLB 网站（AMD EPYC，2025-08-01）上 Rust
  `canada 15` 约 635 MB，本机 607 MB；Node 网站约 235 MB，本机 326 MB；
  TinyJIT 本机 77 MB 低于这些值。跨硬件不能直接比较绝对秒数，但内存量级
  与语言间相对关系可作参考。

## 复现

下载 PLB 的 json-serde 数据与参考实现：

```sh
mkdir -p /tmp/plb_json
cd /tmp/plb_json
for f in sample.json canada.json 1.js 1.ts 1.py 1.go 1.rb 1.rs; do
  curl -fsSLO "https://raw.githubusercontent.com/hanabi1224/Programming-Language-Benchmarks/main/bench/algorithm/json-serde/$f"
done
```

运行 TinyJIT 和本机可用的对比语言：

```sh
cd tinyjit
make
make json-serde
# 或指定数据目录：
./bench/json_serde.sh /tmp/plb_json
```

单独运行 TinyJIT：

```sh
./tj --str-arg /tmp/plb_json/sample --arg 10 bench/json_serde.tj
./tj --str-arg /tmp/plb_json/canada --arg 3 bench/json_serde.tj
./tj --str-arg /tmp/plb_json/sample --arg 5000 bench/json_serde.tj
./tj --str-arg /tmp/plb_json/canada --arg 15 bench/json_serde.tj
```

脚本会自动发现 Node、Bun、Deno、Python、Go、Ruby；如果存在
`/tmp/plb_json/rust/target/release/json_serde_bench`（或通过
`PLB_RUST_BIN` 指定），也会一起对比。Rust 参考实现需要：

```toml
serde_json = { version = "1", features = ["preserve_order", "float_roundtrip"] }
```

以及 `anyhow`、`md5 = "0.7"` 依赖。
