# Programming Language Benchmarks — knucleotide

来源：<https://programming-language-benchmarks.vercel.app/problem/knucleotide>

## Benchmark 协议

PLB `bench/algorithm/knucleotide/bench.yaml`：

- 数据：`in.zip`，解压后包含 `25000_in`、`250000_in`、`2500000_in`、
  `25000000_in`
- 单元测试：`25000_in` → `25000_out`，`250000_in` → `250000_out`
- 正式输入：`250000_in`、`2500000_in`
- 语义：
  1. 读取 FASTA 文件中以 `>THREE` 开头的记录，拼接后续序列并去除换行；
  2. 统计 1-mer（A/C/T/G）和 2-mer（16 种）占全部窗口的百分比，按频率降序输出，
     百分比保留 3 位小数；
  3. 统计 `GGT`、`GGTA`、`GGTATT`、`GGTATTTTAATT`、`GGTATTTTAATTTATAGT`
     五个 k-mer 的重叠出现次数，按 `count\tpattern` 输出。
- 输出格式参考 `250000_out`、`2500000_out`。

TinyJIT 实现位于 `bench/knucleotide.tj`。官方 `25000_out`、`250000_out`、
`2500000_out` 已逐字节校验一致。

## TinyJIT 实现

- `read_file(path)` 读取输入；为了避免额外临时 buffer，文件直接读入紧凑堆字符串；
- `str_slice` 截取 `>THREE` 记录后的片段；
- `str_replace` 去除 `\n`/`\r`；
- `str_count`（新加入的通用重叠计数字符串 builtin）统计 4 个 1-mer、16 个
  2-mer 和 5 个固定 k-mer；
- TinyJIT 语言函数负责排序（4/16 项 selection sort）、百分比整数定点舍入
  （等价于官方 `%.3f` 输出，避免浮点格式差异）和输出拼接。

PLB 的 `>THREE` 序列是小写 `acgt`；程序用对应小写模式计数、输出大写名称。

## 本机实测（Apple M1 Pro）

方法：Apple M1 Pro、32 GB、macOS 26.5 arm64；`/usr/bin/time -l` 测 wall time
和 peak RSS；每个实现每个输入跑 3 次，取最好时间与最大峰值 RSS；所有输出均
与官方 `250000_out`/`2500000_out` 校验一致。

实现来源：

- QuickJS 2026-06-04 / Node 24.8 / Bun 1.1.21：`bench/knucleotide.js`
  （PLB 没有官方 JS knucleotide；使用相同算法和 JS 内置字符串搜索）；
- TinyJIT：`bench/knucleotide.tj`；
- C++20：`bench/knucleotide.cpp`（`clang++ -O3`）；
- Rust：PLB 官方 `8.rs`（`hashbrown`，Cargo release）；
- Python 3.12：PLB 官方 `3.py`（macOS 上强制 `multiprocessing` 使用 fork
  启动方式，以保持其多进程实现可运行）。

### 输入 `250000_in`（约 2.5 MB）

| 实现 | 最好时间 | 峰值 RSS |
| --- | ---: | ---: |
| Rust | 0.02 s | 11.53 MB |
| C++ | 0.03 s | 4.12 MB |
| Bun | 0.11 s | 36.98 MB |
| Node.js | 0.15 s | 58.08 MB |
| **TinyJIT** | **0.17 s** | **6.53 MB** |
| Python | 0.23 s | 37.64 MB |
| QuickJS | 0.25 s | 15.28 MB |

### 输入 `2500000_in`（约 25 MB）

| 实现 | 最好时间 | 峰值 RSS |
| --- | ---: | ---: |
| Rust | 0.20 s | 24.44 MB |
| C++ | 0.28 s | 25.42 MB |
| Bun | 0.93 s | 75.02 MB |
| Node.js | 1.14 s | 167.47 MB |
| Python | 1.37 s | 53.22 MB |
| **TinyJIT** | **1.69 s** | **50.19 MB** |
| QuickJS | 2.54 s | 120.30 MB |

## 分析

- **速度**：Rust/C++ 最快；Bun、Node 次之；TinyJIT 的 2500000_in 为 1.69 s，
  介于 Python（1.37 s）和 QuickJS（2.54 s）之间，快于 QuickJS，慢于 Node/Bun。
- **内存**：250000_in 上 TinyJIT 仅 6.5 MB，仅次于 C++（4.1 MB），低于 Rust
  （11.5 MB）、QuickJS（15.3 MB）、Python（37.6 MB）、Bun（37.0 MB）、Node（58.1 MB）；
  2500000_in 上 TinyJIT 为 50.2 MB，主要来自 25 MB 原始文件字符串 + 序列切片/去换行
  的临时字符串。C++/Rust 约 24–25 MB。
- **瓶颈与优化方向**：当前实现把文件整体读入后做 `str_slice` + `str_replace`，
  会短暂保留多份 12–25 MB 字符串；如果增加流式 FASTA 读取或原地规范化序列，
  2500000_in 的峰值 RSS 还能明显下降。计数本身是 `str_count` 的 C 级扫描。
- **口径**：JS 实现使用 JS 内置 `indexOf` 统计重叠模式，C++/TinyJIT 为自写实现，
  Rust/Python 使用 PLB 官方源码；Python 在 macOS 使用 fork 启动多进程。不同实现
  的并行度/内置字符串搜索能力会影响绝对数字，跨机器比较请只看量级与相对关系。

## 复现

获取数据与参考输出：

```sh
mkdir -p /tmp/plb_knu && cd /tmp/plb_knu
curl -fsSLo in.zip https://raw.githubusercontent.com/hanabi1224/Programming-Language-Benchmarks/main/bench/algorithm/knucleotide/in.zip
unzip -o in.zip
for f in 250000_out 2500000_out 3.py 8.rs; do
  curl -fsSLo "$f" "https://raw.githubusercontent.com/hanabi1224/Programming-Language-Benchmarks/main/bench/algorithm/knucleotide/$f"
done
```

运行 TinyJIT：

```sh
cd /Users/xinranwang/ZCodeProject/tinyjit
make
make knucleotide
# 或指定数据目录：
./bench/knucleotide.sh /tmp/plb_knu

./tj --str-arg /tmp/plb_knu/25000_in bench/knucleotide.tj
./tj --str-arg /tmp/plb_knu/250000_in bench/knucleotide.tj
./tj --str-arg /tmp/plb_knu/2500000_in bench/knucleotide.tj
```

对比实现：

```sh
node bench/knucleotide.js /tmp/plb_knu/2500000_in
bun  bench/knucleotide.js /tmp/plb_knu/2500000_in
qjs --std bench/knucleotide.js /tmp/plb_knu/2500000_in
/tmp/plb_knu/knu_cpp /tmp/plb_knu/2500000_in
```
