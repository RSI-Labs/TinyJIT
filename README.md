# TinyJIT

一个**最小解释型语言 + ARM64 原生 JIT + 内存优先运行时**。目标不是做通用脚本语言，而是把一条动态语言程序在运行期真正需要的内存压到接近理论下限：

- 每个语言值固定 **4 字节**（tagged 32-bit micro-value）
- 小整数内联在 4 字节值中；宽整数和浮点数按需存成 8 B（i32/u32/f32）或 12 B（i64/u64/f64）的紧凑堆对象
- 操作数/局部变量栈每个槽 **4 字节**，没有按帧分配的对象
- 字节码每条指令 **1–6 字节**，常量、字符串和函数元数据紧凑去重
- 堆对象没有通用 `malloc` 头：数组 `4 B 头 + 4 B/元素`，对象 `4 B 头 + 6 B/字段`，字符串 `4 B 头 + 原始字节`，宽数值对象 `8 B` / `12 B`
- 堆是连续的 `uint32_t` cell 数组；默认使用**非移动标记-清除 + 合并 free list**，只在碎片化时回退到原地滑动压缩
- JIT 只为真正热起来的函数/循环分配可执行内存；冷循环 **0 字节 JIT 映射**，热代码共享 16 KiB 页并 first-fit 打包
- 支持**循环 OSR**：长循环在解释执行中途直接进入已编译的 ARM64 循环，不需要重新调用函数
- `preview_1` 新增：冷路径完全移出热函数体并共享 cold/std/数值 stub pack、持久化 type feedback + guarded loop specialization/deopt（最多 4 个 raw/typed root，含 base/len/kind 提升）、临时 SSA IR + 线性扫描寄存器分配（`x9..x15` + 跨调用 `x25..x28`）、raw 函数入口 wrapper 解码提升与 `(p + off)[idx]` 融合、raw 自递归函数的 native fast recursive entry（寄存器传参 + native slot 数组，摆脱每层 VM frame）、AST 级 escape analysis/标量替换、copying 年轻代 GC（极大堆自适应）、只读 24 B `TjFunc` + 每 VM `TjFuncRuntime` 侧表；详见 [docs/PREVIEW_1.md](docs/PREVIEW_1.md)

实现是无第三方依赖的 C11，约 1 万行，包含编译器、字节码解释器、紧凑堆/GC、JSON/MD5、kqueue/epoll 异步事件循环、真正的 `async/await` 任务调度器和手写 ARM64 机器码生成器。设计细节见 [docs/DESIGN.md](docs/DESIGN.md)。

## 快速开始

```sh
cd tinyjit
make
./tj examples/hello.tj
./tj examples/fib.tj
make test
make bench
make binarytrees
make http-server
make merkletrees
make matrix
make nbody
make json-serde
make lru
make knucleotide
make kmp                         # KMP package + 100-job shared cache benchmark
make kmp500                      # 500 named KMP functions per package benchmark
make kmp5000                     # 5000 named KMP functions per package benchmark
make kmp5000-recompile           # 30 different scripts/inputs recompiled per compiled language
make kmp5000-flow                # whole-flow: 30 clients × same KMP function (different inputs)
make ipc-cli                    # 仅构建极薄 IPC 客户端 tinyjit-ipc-cli
```

编译和运行 `tj` 只需要 C11 编译器；`make test`/`make bench`/`make binarytrees`/`make http-server`/`make merkletrees`/`make matrix`/`make nbody`/`make json-serde`/`make lru`/`make knucleotide`/`make kmp`/`make kmp500`/`make kmp5000`/`make kmp5000-recompile`/`make kmp5000-flow` 的统计校验脚本额外使用 Python 3（仅标准库）。

`tj` 支持：

```text
tj [options] file.tj
tj [options] -                 # 从 stdin 读源码

  --no-jit                    仅运行紧凑字节码解释器
  --jit-threshold N           调用/循环回边达到 N 次后编译（默认 64）
  --arg N                     传入整数参数（可重复），语言中通过 arg()/arg(i) 读取
  --str-arg S                 传入字符串参数，语言中通过 str_arg() 读取
  --stats                     向 stderr 输出可读内存报告
  --json                      向 stderr 输出 JSON 内存报告
  --gc-end                    结束前强制压缩 GC，再输出报告
  --dump-bytecode             反汇编字节码
  --dump-jit                  列出已编译函数、native code 大小和 OSR 入口
  --dump-ir                   打印临时 SSA IR 与寄存器分配事件（JIT 编译时）
  --check                     强制类型检查/推导并编译，不执行
  --zygote SOCKET             预热 VM/公共模块，按请求 fork 子进程的 Zygote 服务
  --zygote-call SOCKET FN     向运行中的 Zygote 服务提交一次任务调用
  --cache-daemon SOCKET       启动 artifact + 共享 JIT code cache daemon
  --cache-socket SOCKET       从 cache daemon 共享 artifact 与 JIT native code（失败回退本地编译）
  --cache-stats SOCKET        查询 cache daemon 指标（JSON）
  --cache-max-bytes N         限制缓存字节数（daemon 默认 64 MiB / Phase 1 默认 16 MiB）
  --cache-dir DIR             daemon 持久化 artifact 缓存目录
  --cache-compile-jobs N      daemon 最大并发编译子进程数（默认 1）
  --cache-verify              客户端强制完整校验 artifact/blob hash
  --compile-artifact OUT      将源 package 预编译为 artifact 文件
  --artifact FILE             直接运行预编译 artifact 文件
  --no-module-cache           关闭 Phase 1 进程内源文件/展开/路径缓存
```

示例：

```sh
./tj --stats --gc-end bench/layout.tj
./tj --json --jit-threshold 4 tests/cases/06_osr_loop.tj >/dev/null
./tj --no-jit examples/fib.tj
```

### Zygote 模式（预热父进程 + fork 每任务子进程）

`--zygote SOCKET file.tj` 启动一个预热父进程：

- 编译并执行 `file.tj` 的顶层代码一次（完成 import、module 初始化、常量物化和可选 JIT warmup）；
- 父进程保持单线程、静默（quiescent），只负责 accept/reap；
- 每个 `--zygote-call` 请求 fork 一个子进程，继承 VM、紧凑堆、模块对象、常量、JIT 代码页和已加载 FFI 库；
- 子进程修改自己的栈/heap/模块状态时才触发 COW，任务结束退出，天然隔离崩溃、泄漏和可变状态。

```sh
# 终端 1：应用顶层只定义模块/函数（也可以执行一次性的公共预热）
./tj --jit-threshold 4 --zygote /tmp/tinyjit.sock tests/zygote_app.tj

# 终端 2：提交任务；--arg/--str-arg 作为函数实参并同时供 arg()/str_arg() 读取
./tj --zygote-call /tmp/tinyjit.sock add_task --arg 5
./tj --zygote-call /tmp/tinyjit.sock echo_task --arg 2 --arg 3 --str-arg hello

# shell-only agent 热路径：独立极薄客户端（不链接 VM/compiler，约 34 KB）
TINYJIT_SOCKET=/tmp/tinyjit.sock ./tinyjit-ipc-cli add_task --arg 5
./tinyjit-ipc-cli -s /tmp/tinyjit.sock echo_task --arg 2 --arg 3 --str-arg hello
```

常驻 agent/supervisor 应直接通过 Unix domain socket 与服务端通信
（不要每个任务重启 `tj --zygote-call` 客户端进程）；如果 agent 只能通过
shell 每次执行一个命令，使用独立构建的 `tinyjit-ipc-cli`，它避免加载完整
`tj` 的编译器/VM/堆/JIT 代码，在当前机器上比 `tj --zygote-call` 中位数快约
0.68 ms（仍慢于常驻宿主直连约 0.59 ms）。完整 IPC 协议、
持久 Python 客户端示例和跨语言实现步骤见
[docs/ZYGOTE_IPC.md](docs/ZYGOTE_IPC.md)；仓库同时提供可运行的
`examples/zygote_client.py`、`examples/agent_supervisor.py`（AI agent
supervisor 启动/清理示例）与 `examples/zygote_app.tj`；`tinyjit-ipc-cli`
的启动对比见 [bench/IPC_CLI.md](bench/IPC_CLI.md)。

约定和边界：

- 顶层代码在父进程只执行一次；任务必须通过 `--zygote-call SOCKET FUNCTION` 指定的命名函数进入；
- 函数实参顺序为所有 `--arg` 整数，然后是可选的一个 `--str-arg` 字符串；
- 子进程捕获任务的 `print` 输出和返回值：客户端输出任务 stdout，再输出非 `nil` 的返回值；
- 任务运行时错误以非零客户端退出码返回，错误信息写到 stderr；
- `--zygote` 父进程中不要把 `pthread`、网络 event loop、活跃 fiber 或子进程留到预加载结束之后
  （预加载阶段应是纯初始化/无活跃后台线程）；子进程会重置 RNG、pthread 锁/网络状态并关闭继承的无关 fd；
- Zygote 当前是 POSIX/Unix domain socket 功能（macOS/Linux），不支持 Windows；
- 每个任务的目标函数必须在服务启动时的 Program 中已经定义；该模式不做运行时任务源码编译。

### 模块缓存（Phase 1 / Phase 2）与共享 JIT code cache（Scheme C）

编译期 `import` 使用两级缓存来减少重复读盘、重复展开和重复编译：

* **Phase 1（进程内 / Zygote 父进程）**：`src/imports.c` 按
  `(canonical_path, dev, ino, size, mtime_ns, ctime_ns)` 校验缓存 raw source、
  上下文无关的展开源码和路径解析结果；Zygote `--zygote` 预加载阶段把公共模块
  缓存进父进程，fork 子进程通过 COW 复用；
* **Phase 2（独立 cache daemon）**：`--cache-daemon SOCKET` 在内存中维护可序列化
  `ModuleArtifact`（bytecode/常量/名字/函数元数据/FFI/依赖图），通过 Unix socket
  + `SCM_RIGHTS` 共享 fd，客户端按 blob hash + 依赖 stat 校验后
  `mmap(PROT_READ, MAP_SHARED)` 直接读取；`TjFunc` 为 24 B 只读视图，JIT 运行时
  状态放在每 VM 的稀疏 `TjFuncRuntime`/feedback 侧表；artifact header 预存
  `jit_program_hash`，客户端只做一次校验（默认信任同用户本地 daemon，可用
  `--cache-verify` 强制完整 hash）；支持 `--cache-dir` 持久化缓存、传递依赖级联
  失效、LRU、版本号、socket `0600` 权限和 hit/miss/compiled/... 指标。daemon
  使用单线程 `poll` 多路复用 + 持久连接 + 复用请求 arena + 异步 fork 编译子进程
  （`--cache-compile-jobs` 控制内存预算并发）；
* **Scheme C（共享 JIT native code）**：同一 daemon 维护第二层 `JITB` blob cache，
  按 `(arch, compiler_version, ABI signature, program/bytecode hash, feedback
  signature, fid, osr_bc)` 缓存位置无关 ARM64 机器码 + relocation/guard/deopt/
  GC-root 元数据；客户端校验后通过 `mmap(PROT_READ, MAP_SHARED)` +
  `mprotect(PROT_READ|PROT_EXEC)` 复用共享可执行代码页（平台不允许时自动退化为
  只读 blob 拷贝执行），跳过重复 JIT codegen 和主函数可执行内存分配；cold/数值
  stub 打包为 `STPK` 特殊 blob 共享，并发 miss 由 daemon singleflight（`WAIT`
  重试）合并，避免 30 个客户端重复编译同一个函数。

冷编译路径同时做了内存收紧：`Expr` AST 节点 56 B → 32 B、`Stmt` 48 B → 40 B，
daemon 的一次性编译子进程关闭 Phase 1 源/展开缓存；5000 函数 KMP package 的
`--check` 峰值 RSS 从约 76.5 MiB 降到约 53.7 MiB。可选的预编译/持久化缓存：

```sh
./tj --compile-artifact pkg.tjma app.tj   # 离线预编译
./tj --artifact pkg.tjma                  # 直接执行预编译 artifact
./tj --cache-daemon /tmp/tj.sock --cache-dir /var/tmp/tj-artifacts
```

```sh
# 启动常驻 artifact daemon
./tj --cache-daemon /tmp/tinyjit-cache.sock &

# 客户端直接 mmap 读取 daemon 编译产物；daemon 不可用时自动回退本地编译
./tj --cache-socket /tmp/tinyjit-cache.sock app.tj
./tj --cache-socket /tmp/tinyjit-cache.sock --json app.tj

# 查看 daemon 指标
./tj --cache-stats /tmp/tinyjit-cache.sock
```

`--cache-stats` 会同时返回 `hits/misses/...` 与 `jit_hits/jit_misses/jit_puts/
jit_evictions/jit_bytes/jit_entries/jit_max_bytes`。完整格式、协议、安全边界、
统计字段和测试说明见
[docs/MODULE_CACHE.md](docs/MODULE_CACHE.md)。

## 语言

完整教程与语法规范（含 EBNF、类型规则、并发/FFI 语义和 builtin 参考）见
[docs/LANGUAGE.md](docs/LANGUAGE.md)。

最小但完整的动态语言（带始终开启的强制静态类型检查与类型推导）：支持函数/递归、
`let`、赋值、`if/else`、`while`、`for`、
`foreach`、`break`/`continue`、数组、对象、字符串、lambda/闭包/一等函数、默认参数、
可变参数、解构/展开、`try`/`catch`/`throw`、正则字面量、`type`/`struct`/`class`/
类型标注（含 `task<T>` / `coroutine<T>`）、`module`/`namespace`/`import`，
以及协作式 `coroutine`/`yield`、真正事件循环驱动的 `async`/`await`、
`thread`/`spawn`/`join` 和 `parallel for`/`parallel foreach`。
常见整数和浮点类型、紧凑 int/uint/float/byte typed array、非 GC 裸内存
`raw_ptr<T>`/`raw_slice<T>`（别名 `raw_memory_ptr<T>`/`raw_memory_slice<T>`），
以及数学内置函数也已提供。

```text
fn fib(n) {
  if (n < 2) { return n; }
  return fib(n - 1) + fib(n - 2);
}

let nums = [1, 2, 3];
let p = {x: nums[2], label: "tiny"};
p.x = p.x + 10;

let i = 0;
let total = 0;
while (i < 10) {
  total = total + i;
  i = i + 1;
}
print(fib(12), p, total);
```

顶层语句自动组成入口函数；普通 `fn` 在顶层或 `module` 内声明。顶层函数是全局名字，
支持前向调用和相互递归；函数值/匿名函数用 `fn(x) { ... }` 创建，可作为参数、返回值
和对象字段。

### 值

| 类型 | 编码 / 存储 | 说明 |
| --- | --- | --- |
| `int` | tag 0 + 低 29 位二进制补码 | 默认快速整数，范围 `-268435456 .. 268435455`，溢出是运行时错误 |
| `i8` / `i16` | tag 3 + 内联 8/16 位二进制补码 | 4 B，不分配堆对象 |
| `u8` / `u16` | tag 3 + 内联 8/16 位无符号整数 | 4 B，不分配堆对象 |
| `i32` / `u32` | tag 2 + 2-cell 堆对象 | 8 B = 1 个 header + 1 个 32-bit payload |
| `i64` / `u64` | tag 2 + 3-cell 堆对象 | 12 B = 1 个 header + 2 个 32-bit payload |
| `f32` / `f64` | tag 2 + 2/3-cell 堆对象 | IEEE-754 单/双精度，8 B / 12 B |
| `nil` / `bool` | tag 1 + special id | `nil`、`false`、`true` |
| `string` | tag 2 + 堆 cell 偏移 | 不可变字节串，长度可含 `\0` |
| `array` | tag 2 + 堆 cell 偏移 | 定长数组，`a[i]` 可读写；`append` 返回新数组 |
| `typed array` | tag 2 + 堆 cell 偏移 | 单一块紧凑数值数组：元素按 `i8/i16/i32/i64/u8/u16/u32/u64/f32/f64/int` 原始字节存储（`byte_array` = `u8`，1 B/元素） |
| `raw_ptr<T>` / `raw_memory_ptr<T>` | tag 2 + 4-cell 堆 wrapper | 仅保存 64-bit 裸地址；底层内存来自 `calloc`/FFI，不受 GC 管理 |
| `raw_slice<T>` / `raw_memory_slice<T>` | tag 2 + 4-cell 堆 wrapper | 保存 64-bit 裸地址 + 长度；索引带 bounds check，底层内存非 GC |
| `object` | tag 2 + 堆 cell 偏移 | 定长字段集合，`o.x` 可读写；字段键在编译期变成 `u16` key id |
| `regex` | tag 2 + 堆 cell 偏移 | 正则字面量的紧凑对象，保存 pattern 字节和 flags |
| `coroutine` | tag 2 + 堆 cell 偏移 | 指向协作式 fiber 的 4 B 句柄（不是 OS 线程句柄） |

所有值都是 `uint32_t`。没有 8/16 字节的通用 boxed value；宽整数和浮点数以 8 B/12 B 的紧凑堆对象存储。

### 运算与语义

- 运算符：`+ - * / % == != < <= > >= && || !`，一元 `-`，括号
- `+` 对两个数值做加法，对两个字符串做拼接；其他类型报错
- 整数运算按宽度提升：同符号取较宽类型；有符号/无符号混合时提升到能容纳两者的有符号类型（如 `u8 + i8 -> i16`、`u32 + i32 -> i64`）；`u64` 与有符号整数混合运算需要显式转换
- 整数溢出和无符号下溢是运行时错误；`/` 向零截断，`%` 符号跟随被除数（与 C 一致）；整数除零/模零报错
- 浮点运算遵循 IEEE-754：`f32` 与 `f32` 运算保持 `f32`，只要有一个操作数是 `f64` 就提升为 `f64`；浮点除零产生 `inf`/`nan`，浮点 `%` 使用 `fmod`
- `==`/`!=` 按数值比较不同数值类型，字符串按内容比较，数组/对象按身份比较；浮点 `NaN` 不等于自身
- 只有 `nil` 和 `false` 为假；`0`、空字符串、空数组、空对象都为真
- `&&`/`||` 短路，结果规范化为 `bool`
- 支持十进制整数、`"..."` 字符串、转义 `\n \r \t \\ \" \0 \xHH`、`//` 与 `/* ... */` 注释
- 数值字面量：普通十进制整数是 `int`；后缀 `i8 i16 i32 i64 u8 u16 u32 u64` 指定整数类型；带小数点或指数的浮点字面量默认是 `f64`，后缀 `f32`/`f64` 可指定精度（如 `3.14f32`、`9000000000i64`、`18446744073709551615u64`）
- 局部变量有块级作用域和遮蔽；闭包捕获创建时的值快照，闭包内的写回只更新该闭包
  自身的捕获槽，不会创建跨闭包共享的可变 upvalue
- 支持 `for (init; cond; update)`、`for/foreach (x in iterable)`、`break`、`continue`；
  `foreach` 可遍历数组和字符串，`seq_get(seq, i)` 返回数组元素或字符串单字节字符串
- 支持解构：`let [a, b = 2, ...rest] = arr;`、`let {x, y: z = 1, ...rest} = obj;`，
  以及函数参数解构；数组/对象/调用参数支持 `...spread`，用户函数支持默认参数与 `...rest`
- 支持 `try { ... } catch (e) { ... }` / 无变量 `catch`、`throw value;`；运行时错误和
  显式 `throw` 分离，`return`/`break`/`continue` 离开 `try` 会自动弹出异常处理帧
- 正则字面量：`/pattern/flags`（支持 `i`、`g`、`m`）；值可交给 `regex_match`、
  `regex_search`、`regex_find`、`regex_index`、`regex_replace`、`regex_split`

### 紧凑 Typed Arrays（int / uint / float / byte）

普通 `array` 每个元素是 4 B `TjValue`，适合任意混合值；密集数值缓冲区使用新增的
typed array，每个元素按原始宽度连续存储，整个数组是单个紧凑堆对象（不逐元素分配）：

| 构造器 | 元素类型 | 每元素存储 | 说明 |
| --- | --- | ---: | --- |
| `int_array(n[, fill])` | `int`（29-bit） | 4 B | 元素读回为默认 `int` |
| `i8_array` / `i16_array` / `i32_array` / `i64_array` | 有符号整数 | 1 / 2 / 4 / 8 B | 赋值按目标宽度检查范围 |
| `u8_array` / `u16_array` / `u32_array` / `u64_array` | 无符号整数 | 1 / 2 / 4 / 8 B | 赋值负数或越界报错 |
| `f32_array` / `f64_array` | IEEE-754 浮点 | 4 / 8 B | 赋值时转换为 f32/f64 |
| `byte_array(n[, fill])` | `u8` | **1 B** | `u8_array` 的别名，适合布尔/字节缓冲区 |

别名：`uint_array`=`u32_array`，`float_array`/`double_array`=`f64_array`，
`int8_array`/`uint16_array`/`float32_array`/`float64_array` 等显式宽度名称也提供。

```text
let flags = byte_array(1024);       // 1 KiB 数据，默认填 0
flags[7] = 1;
let a = i32_array([1, -2, 300000000]); // 数组初始化复制并转换
let b = u8_array(4, 255);           // 4 个 255，默认省略 fill 时为 0
let c = f64_array(2, 1.25);
let d = i64_array(u32_array([1, 2, 3])); // typed array 间复制转换
print(flags[7], len(a), a[2], c[0]);

// 类型标注和普通数组检查也支持 typed array
let x: byte_array = flags;
let y: array<u8> = flags;
```

行为：

- `len(a)` 返回元素数量；`a[i]` 读取为对应数值类型（8/16 位为内联 small int，
  `i32/u32/i64/u64/f32/f64` 为紧凑数值对象），`a[i] = value` 做范围检查并写回原始字节；
- 支持 `foreach`、`seq_get`、`seq_get_opt`、`append`（返回新的同类型 typed array）、
  `seq_slice`（同类型切片）、数组展开/连接、`print`、`str`、`typeof`（返回
  `u8_array` 等具体类型名）和 `json_stringify`（输出 JSON 数组）；
- 支持从普通数组、字符串（按字节）或另一个 typed array 复制构造，构造器的一参数
  形式是元素个数，二参数形式是 `(元素个数, fill)`；
- 类型标注可使用 `u8_array`、`byte_array`、`array<u8>` 等；`array<u8>` 会检查 typed
  array 的元素类型（普通 `array` 仍递归检查每个元素）；
- 元素读写经过数值转换/范围检查；JIT 对普通 `array` 和 `byte_array`/`u8_array`
  的 `GETIDX`/`SETIDX` 生成原生 fast path（tag/kind/bounds guard + 直接 load/store），
  其他宽度和错误路径回退 runtime helper。

内存对比：在 `nsieve` 输入 `12` 中，`byte_array(40,960,000)` 的数据约 39.06 MiB，
使 TinyJIT 峰值 RSS 从通用 `array` 的 158.0 MB 降至 40.8 MB；完整对比见
[bench/NSIEVE.md](bench/NSIEVE.md)。

### Raw Memory：`raw_ptr<T>` / `raw_slice<T>`

需要绕过 GC 管理大块缓冲区、直接向 C FFI 传指针或手动控制生命周期时，使用非 GC
裸内存类型。两个名字是完全别名，编译与运行时开销相同：

```text
raw_ptr<T>      == raw_memory_ptr<T>       // 仅 64-bit 地址，无长度
raw_slice<T>    == raw_memory_slice<T>     // 64-bit 地址 + 长度
```

`T` 必须是具体数值类型：`int/i8/i16/i32/i64/u8/u16/u32/u64/f32/f64`（支持解析到
它们的 `type` 别名）；其他类型编译期报错。

```text
let s: raw_slice<i32> = raw_alloc<i32>(4);   // calloc，初始为 0，非 GC 内存
s[0] = 10;
s[1] = -20;
s[2] = 300000000i32;
print(typeof(s), len(s), s[1]);              // raw_slice 4 -20

let p: raw_ptr<i32> = raw_ptr_of(s);
p[2] = 99;                                   // raw_ptr 无长度，不检查边界
let p2: raw_ptr<i32> = p + 2;                // 按元素宽度（4 B）前进
print(p + 2 == p2, p2[0], typeof(p));        // true 99 raw_ptr

let view: raw_slice<i32> = raw_slice_of(p + 1, 2);
print(len(view), view[0], view[1]);          // 2 -20 99
let sum = 0;
foreach (v in s) { sum = sum + v; }
print(sum, seq_get_opt(s, 99));              // 89 <missing>

let addr: u64 = raw_address(p);
let p_from_addr: raw_ptr<i32> = raw_ptr_from_address<i32>(addr);
let empty: raw_ptr<i32> = raw_null<i32>();
print(raw_address(empty) == 0u64, p_from_addr == p);
raw_free_memory(s);                          // 手动释放，GC 不自动回收
```

| 函数 | 行为 |
| --- | --- |
| `raw_alloc<T>(n)` | `calloc` 分配 `n` 个 `T` 并清零，返回 `raw_slice<T>`（`n >= 0`） |
| `raw_null<T>()` | 返回地址为 0 的 `raw_ptr<T>` |
| `raw_ptr_of(slice)` | `raw_slice<T>` -> `raw_ptr<T>` |
| `raw_slice_of(ptr, len)` | `raw_ptr<T>` + 非负长度 -> `raw_slice<T>` |
| `raw_ptr_from_address<T>(addr)` | `u64`/整数地址 -> `raw_ptr<T>`（用于 FFI 返回的 `ptr`） |
| `raw_slice_from_address<T>(addr, len)` | 地址 + 长度 -> `raw_slice<T>` |
| `raw_address(raw)` | `raw_ptr`/`raw_slice` -> `u64` 地址 |
| `raw_free_memory(raw)` | `free(addr)` 并把该 wrapper 的地址清零；不清理其他别名，重复释放是 UB |

行为与边界：

- `raw_ptr<T>` 索引 `p[i]` 不检查长度，只检查 null 指针和地址溢出；支持 `p +/- int`
  （按元素宽度缩放）和 `==`/`!=`（比较地址与元素类型）。`raw_slice<T>` 索引做
  `0 <= i < len` 检查，并支持 `len`、`foreach`、`seq_get`/`seq_get_opt`；
  `len(raw_ptr)` 与 `foreach (p in raw_ptr)` 不支持，会报错。
- 运行时 wrapper 本身是 4 cells（16 B）GC 堆对象：`header`、raw marker（区分
  ptr/slice 与元素宽度）、64-bit 地址；GC 可移动 wrapper，但不会改写内部裸地址。
  `raw_alloc` 的底层内存位于宿主 `calloc` 堆，GC 不扫描、不移动、不自动释放。
- **只指向非 GC 内存**：不要把普通数组/typed array/对象/C struct 的地址保存成
  `raw_ptr`，因为 GC 压缩/年轻代复制会移动它们。FFI `ptr` 参数与 extern struct 的
  `ptr` 字段可直接传 `raw_ptr`/`raw_slice`；C 返回的 `ptr` 仍是 `u64`，用
  `raw_ptr_from_address<T>` / `raw_slice_from_address<T>` 转换。
- `raw_free_memory` 只清空传入 wrapper，不会让别名（`raw_ptr_of`/`raw_slice_of` 等）
  失效；必须保证同一地址只释放一次、释放后不再通过任何别名访问。忘记释放会泄漏。
- `raw_slice` 的 `len` 只是视图声明长度，`raw_slice_of`/`raw_slice_from_address` 的
  实际可访问范围由调用者保证；越界访问可能导致崩溃或内存破坏。
- 静态类型检查会拒绝 `raw_slice<i32>` 与 `raw_slice<i64>` 等元素类型不匹配；不会
  隐式转换。`append`/`seq_slice`/`array_concat`/`json_stringify` 明确拒绝 raw memory。
- `typeof` 返回 `"raw_ptr"`/`"raw_slice"`；JIT 中 `raw_slice` 的 `len()` 内联读取
  header count，`int/i8/i16/u8/u16/i32/u32/f32` 元素的 `raw_ptr`/`raw_slice`
  `GETIDX`/`SETIDX` 已生成内联 fast path（raw marker、元素 kind、非负 tag-0 索引、
  非空地址和 `raw_slice` bounds guard + 直接 load/store，`i32/u32/f32` 2-cell 数值
  对象内联分配）；raw 反馈进入 guarded loop specialization 并提升 base/len，函数
  入口可一次性解码 raw 参数到 `x22/w23/w24`，`(p + off)[idx]` 可融合消除临时
  raw_ptr wrapper 分配；负索引/宽索引、`i64/u64/f64` 元素、指针加减和 raw 相等
  比较回退共享 cold helper，语义与解释器逐字节一致。`pthread`
  拷贝 raw 参数时复制裸地址值而非底层内存，跨线程同步/生命周期由
  调用者负责；Zygote fork 后父子进程地址空间独立 COW，不能把 raw 地址当跨进程共享指针。

### 类型标注、struct 与 class

```text
type Score = int;
type ScoreList = [Score];

struct Point {
  x: f64;
  y: f64 = 1.5;
}

class Counter {
  value: int = 0;
  fn init(start: int = 0): int { this.value = start; return start; }
  fn inc(by: int = 1): int { this.value = this.value + by; return this.value; }
}

let c: Counter = new Counter(10);
let f: f64 = 1.0;
fn twice(x: int): int { return x * 2; }
```

- **强制静态类型检查与类型推导（始终开启，无关闭开关）**：解析完成后、标量替换和字节码
  生成之前，编译器会运行独立的静态类型检查/推导 pass。`--check`、普通运行和 `--zygote`
  预加载都使用同一套检查；类型不匹配在编译阶段直接报 `type error`。
  - 推导范围：无标注 `let`、循环/解构变量、数组/对象字面量、函数/lambda 参数（默认值与
    调用点迭代推导）、未标注函数/method/构造器返回值（多轮不动点迭代）、模块变量、
    类字段初值、FFI 构造器与 `extern fn` 签名，以及 `type` 别名、`struct`/`class`、
    `module` 限定类型。
  - 强制检查范围：显式类型标注、赋值/数组元素/对象字段/class 与 FFI 字段写入、
    函数与 lambda 实参和返回值、算术/比较/拼接操作数、整数索引、解构形状、类成员
    存在性、内置函数常见参数类型与返回值、非函数值调用等。
  - 标注语义保持运行时精确匹配，不做隐式窄化或转换：例如 `let x: i32 = 1;` 会被
    编译期拒绝（普通 `1` 是 29-bit `int`），必须写 `1i32` 或 `i32(1)`。
  - 推导出的数值局部变量在重新赋值时可以跨数值种类拓宽（例如
    `let x = 0; x = i32(41) + 1i32;`），与运行时动态赋值语义一致；非数值类型冲突
    仍会被拒绝。
  - 动态边界保持渐进式安全：显式 `any`、无法静态确定的内部未知类型（例如动态对象/Map、
    部分 OS/FFI 指针返回、跨类型复用的未标注参数）仍按动态值处理，并在函数入口、
    返回值、标注 `let` 和字段处保留运行时 `type_check` 兜底。
  - **运行时内存开销为 0**：类型图、约束表和作用域都在临时编译 arena 中分配，类型检查
    完成后立即释放，不写入 `Program`、VM 或堆。
  - 标注位置：`let x: T = ...`、函数/lambda 参数与返回值（`): T` 或 `-> T`）、
    class/struct 字段。
- 内建类型名：`any`、`number`、`float`、`int`、`i8/i16/i32/i64`、
  `u8/u16/u32/u64`、`f32/f64`、`bool`、`string`、`array`、`object`、`function`、
  `raw_ptr<T>`、`raw_slice<T>`、`nil`；
  `T[]` 表示数组并递归检查元素，`?T` 表示允许 `nil`。也支持 `array<T>` /
  `optional<T>`、`raw_ptr<T>`/`raw_memory_ptr<T>`、`raw_slice<T>`/`raw_memory_slice<T>`
  以及 `u8_array`/`byte_array`/`i32_array`/`f64_array` 等 typed array 类型名。
- `type Name = Type;` 是编译期别名，不产生运行时堆对象；别名可引用后续声明的类型。
- `struct` 是位置构造的对象；`class` 支持字段默认值、`init`/`constructor` 初始化方法和
  `this` 方法调用。构造对象带隐藏 `__class` 字段用于类型标注检查。`new Name(...)` 与
  `Name(...)` 都可调用构造函数。
- struct/class 数组使用 `T[]` 类型标注，例如 `let pts: Point[] = [Point(1, 2)];`；
  也接受 `struct Point[]` / `class Point[]` 前缀写法，并支持 `Point[][]` 嵌套数组、
  函数参数/返回值、struct 字段和模块类型 `M.Item[]`。数组元素在标注检查时递归验证
  其 `__class`，普通数组存储对象引用（元素本身是独立紧凑堆对象）。
- class 对象和普通对象一样在创建时确定字段形状：构造时会把字段和方法名一起放入对象，
  避免 per-object 动态键表。

### 解构与展开示例

```text
let [a, b = 20, ...rest] = [1, 2, 3, 4];
let {x, y: renamed = 9, ...other} = {x: 5, w: 7};
fn add3(a, b, c) { return a + b + c; }
let args = [10, 20, 30];
print(add3(...args));       // 60
print([0, ...args, 40]);    // [0, 10, 20, 30, 40]
print({...{a: 1, b: 2}, b: 3, c: 4}); // {a: 1, b: 3, c: 4}
```

缺省解构值用特殊 `missing` 哨兵传递，只有显式提供默认值时才会在分支中求值；
对象 rest 和展开结果仍是紧凑 `HJ_OBJECT`，不引入 hash table。

### lambda、闭包与一等函数

```text
fn make_adder(n) {
  return fn(x = 1) { return x + n; };
}
let add5 = make_adder(5);
fn apply(f, x) { return f(x); }
print(apply(add5, 3));      // 8
print(apply(sqrt, 16));     // 4
```

函数值以 `HJ_CLOSURE` 存储：`[header env_count][fid][env0..envN]`，每槽仍是 4 B；
捕获环境由紧凑堆分配并参与 GC/压缩搬迁。命名函数也可作为值传递，内置函数可作为函数值调用。
默认参数、可变参数、闭包、依赖新 opcode 的函数在 JIT 中自动回退解释器，保持语义一致。

### module、namespace 与 import

```text
// lib.tj
export fn add(a, b) { return a + b; }
export let base = 10;

// main.tj
import "lib.tj" as Lib;
print(Lib.add(1, 2));
import { add as plus } from "lib.tj";
import * as Helpers from "sub/helper.tj";
let lib2 = import("lib.tj");        // 编译期解析的字面量 import()
let lib3 = import("sub/helper.tj");

module Math {
  let base = 10;
  fn add(a, b = 2) { return a + b + base; }
  namespace Deep { fn square(x) { return x * x; } }
}
print(Math.add(1), Math.Deep.square(5));
```

- `module Name { ... }` / `namespace Name { ... }` 在运行时创建一个紧凑对象，内部
  `let` 变成对象字段、`fn` 变成捕获模块对象的闭包，因此模块状态可修改且对模块内函数可见。
  模块对象同时登记到 VM 全局槽，其他顶层函数可按 `Module.name` 访问。
- 支持 `module A.B { ... }` 的点分命名空间嵌套。
- `import "path.tj";` 做源文件包含；`import "path.tj" as M;`、`import M from "path.tj";`、
  `import * as M from "path.tj";` 以及 `import { a, b as c } from "path.tj";` 都可用。
- 字面量 `import("path.tj")` 在编译期解析成模块值并返回模块对象；非字面量动态路径
  会在编译期报错（保持单 Program、无运行时编译器的最小内存模型）。
- `tj_compile()` / `tj_compile_ex()`、CLI 文件和 stdin 模式都走同一套导入展开逻辑；
  相对路径相对于当前源文件（stdin 相对于当前目录）解析，支持嵌套导入与 `export`。
- 裸包名按 `TJ_PATH` 的 `:` 分隔目录、`stdlib/`、可执行文件旁 `stdlib/` 顺序查找；
  `std/fs`、`std/os`、`std/path`、`std/http`、`std/url`、`std/time`、`std/crypto`、
  `std/json`、`std/map`、`std/net`、`std/kmp` 随仓库提供。

### 动态对象与 Map

```text
let k = "answer";
let x = 5, y = 6;
let o = { x, y, [k]: 42, "static": true };
o["extra"] = 7;
print(o.x, o[k], o["extra"], len(o));

let m = map("a", 1);           // 动态 key 的 Map / 字典
map_set(m, "b", 2);
print(map_get(m, "b"), map_has(m, "a"), map_keys(m));
let merged = {...o, ...m, c: 3};
```

- 含计算属性 `[expr]: value` 的对象字面量以及 `map(...)` 使用 `HJ_MAP`：一个 3-cell
  header + 一个 backing array，动态增删任意 key；字符串 key 按内容比较，数值 key 按数值比较。
- 未检测到动态字符串键访问时，纯静态 `{x, y}` / `{a: 1}` 仍使用紧凑定长 `HJ_OBJECT`，
  保留 JIT 2 字段对象内联分配与 GETPROP/SETPROP fast path；一旦源程序使用字符串键
  `obj[k]` / `obj["new"]`，对象字面量自动降级为 `HJ_MAP` 以支持任意新字段。
- 对象展开 `{...a, ...b}` 可在 HJ_OBJECT 与 HJ_MAP 之间混合并自动产生 Map。
- `map()`、`map_set/get/has/delete/keys/values`、`len(map)`、`typeof` 的 `"map"` 类型检查
  以及 JSON 对象互操作均支持。

### C / C++ FFI

```text
extern struct Vec {
  x: f64;
  y: f64;
}
extern fn vec_dot(a: Vec, b: Vec): f64 from "./libvec.dylib";
extern "c" fn strlen(s: cstr): u64;

let v: Vec = Vec(3.0, 4.0);
print(v.x, vec_dot(v, v), strlen("hello"));
```

- `extern struct` 按 C ABI（自然对齐、嵌套 struct 布局）映射为 `HJ_CSTRUCT` 原生字节载荷；
  构造器 `Vec(...)` 与字段读写、嵌套字段读写（包括 `o.inner.a = x`）都在 VM 内完成。
- `extern fn` 支持 `i8/i16/i32/i64/u8/u16/u32/u64/f32/f64/ptr/cstr/bool/void` 与
  extern struct 参数；struct 参数以指向载荷的指针传入 C，C 返回 struct by value 在编译期报错。
- 返回 `cstr` 自动转字符串；`ptr` 可与 `u64`、typed-array 数据指针、C struct 载荷、
  `raw_ptr<T>`/`raw_slice<T>` 互传（raw 值直接传内部 64-bit 地址，不复制内存）。
- `from "lib"` 或 `extern "lib" fn ...` 使用 `dlopen`/`dlsym` 懒加载并缓存；`"c"`/`""`
  查找当前进程符号，`"m"` 查找 libm。ARM64 使用手写 ABI thunk（x0–x7 / d0–d7）；
  JIT 对 synthetic extern/constructor 函数自动走运行时 helper。

### 正则字面量

```text
let re = /^a+b$/i;
print(regex_match(re, "AAb"));       // true
print(regex_find(/[0-9]+/, "x123y")); // 123
print(regex_replace(/([a-z]+)([0-9]+)/g, "a1 b22", "$2:$1")); // 1:a 22:b
print(regex_split(/,+/, "a,,b,c"));  // ["a", "b", "c"]
```

`regex_match` 要求整串匹配，`regex_search` 查找任意位置，`regex_find` 返回首个匹配
字符串或 `nil`，`regex_index` 返回字节下标或 `-1`，`regex_replace` 支持 `g` 全局替换及
`$1`/`\1` 捕获组，`regex_split` 返回字符串数组。实现用 POSIX `regcomp`/`regexec`，
每次调用编译并立即释放，不在 VM 常驻正则缓存，优先保证小内存占用。

### 内置函数

| 调用 | 行为 |
| --- | --- |
| `print(...)` | 按空格分隔打印任意数量值，数组/对象递归格式化（带深度上限防循环） |
| `len(x)` | 字符串字节长度、数组/typed array/`raw_slice` 元素数或对象字段数；`len(raw_ptr)` 报错 |
| `append(arr, value)` | 返回追加一个元素的新数组，不修改原数组 |
| `typeof(x)` | 返回类型名字符串 |
| `str(x)` | 标量转字符串；数组/对象返回 `<array:N>` / `<object:N>` |
| `assert(cond)` | `cond` 为假时报运行时错误 |
| `array(n, fill)` | 创建长度 n、元素均为 fill 的定长数组 |
| `char_code(s, i)` | 返回字符串第 i 个字节（0–255），越界返回 -1 |
| `str_slice(s, start, count)` | 返回字节切片生成的新字符串 |
| `str_find(s, needle, start)` | 从 start 开始查找子串，返回字节下标或 -1 |
| `str_count(s, needle)` | 统计 needle 在 s 中的重叠出现次数（空 needle 返回 0） |
| `str_replace(s, from, to)` | 返回把所有非重叠 from 替换成 to 的新字符串 |
| `random()` / `random(n)` | 无参数返回 `[0, 1)` 的 `f64`；传整数 `n` 返回 `[0, n)` 的伪随机整数 |
| `arg()` / `arg(i)` | 返回第 0 个或第 i 个 `--arg N` 传入的整数；不存在时返回 `nil` |
| `int(x)` / `i8(x)` / `i16(x)` / `i32(x)` / `i64(x)` | 数值转换到对应有符号整数类型；浮点转整数向零截断，越界报错 |
| `u8(x)` / `u16(x)` / `u32(x)` / `u64(x)` | 数值转换到对应无符号整数类型；负数/越界报错 |
| `f32(x)` / `f64(x)` | 数值转换到对应浮点类型 |
| `sqrt(x)` | 平方根；`f32` 返回 `f32`，其他数值返回 `f64` |
| `raw_alloc<T>(n)` | `calloc` 分配并清零 `n` 个数值元素，返回非 GC `raw_slice<T>` |
| `raw_null<T>()` | 返回空 `raw_ptr<T>` |
| `raw_ptr_of(slice)` | `raw_slice<T>` -> `raw_ptr<T>` |
| `raw_slice_of(ptr, len)` | `raw_ptr<T>` + 长度 -> `raw_slice<T>` |
| `raw_ptr_from_address<T>(addr)` | `u64`/FFI 地址 -> `raw_ptr<T>` |
| `raw_slice_from_address<T>(addr, len)` | 地址 + 长度 -> `raw_slice<T>` |
| `raw_address(raw)` | 返回裸地址 `u64` |
| `raw_free_memory(raw)` | 手动 `free` 并清空 wrapper 地址；GC 不自动回收 raw memory |

`int(x)` 转换到默认的 29-bit 快速整数类型。所有转换函数和数组/字符串/网络内置函数的整数参数都接受上述任意整数类型（浮点数会报类型错误）；直接以字面量调用转换函数时会在编译期折叠。

### 数学函数

已补齐常见 VM（JavaScript `Math`、Python `math`、Lua `math`）中的标量数学方法：

- 取整/符号：`abs`、`fabs`、`floor`、`ceil`、`round`、`trunc`、`sign`、`fround`
- 幂/根/指数/对数：`sqrt`、`cbrt`、`pow`、`exp`、`exp2`、`expm1`、`log`、`log2`、`log10`、`log1p`
- 三角/双曲：`sin`、`cos`、`tan`、`asin`、`acos`、`atan`、`atan2`、`sinh`、`cosh`、`tanh`、`asinh`、`acosh`、`atanh`
- 角度转换：`degrees` / `deg`（弧度转度）、`radians` / `rad`（度转弧度）
- 浮点工具：`hypot`、`fmod`、`remainder`、`copysign`、`fma`、`ldexp`、`scalbn`、`frexp`、`modf`、`nextafter`、`isclose`
- 判断：`isnan`、`isinf`、`isfinite`、`signbit`
- 特殊函数：`erf`、`erfc`、`gamma`（Γ 函数）、`lgamma`（ln|Γ|）
- 整数/通用：`gcd`、`lcm`、`isqrt`、`clz32`、`imul`、`clamp`、`min`、`max`

类型规则：

- 单参数浮点函数（`sqrt`、三角/双曲、指数/对数、`cbrt`、`erf`、`gamma` 等）在输入为 `f32` 时返回 `f32`，其他数值输入返回 `f64`。
- 二元/三元浮点函数在存在 `f64` 时返回 `f64`；否则只要存在 `f32` 就按 `f32` 计算并返回 `f32`；全整数输入返回 `f64`。
- `abs` 对整数保持原整数类型（有符号最小值的绝对值溢出会报错）；`floor`、`ceil`、`round`、`trunc` 对整数输入原样返回；`min`、`max`、`clamp` 返回被选中的原始参数类型。
- `round` 采用 JavaScript `Math.round` 语义（0.5 向 `+∞` 舍入，保留 `-0`）；`frexp(x)` 返回 `[mantissa, exponent]`，`modf(x)` 返回 `[fraction, integer]`。
- `min`/`max`/`hypot`/`gcd`/`lcm` 支持 0 个或多个参数；`log(x[, base])` 支持可选底数；`isclose(a, b[, rel_tol[, abs_tol]])` 支持可选容差；`clz32`/`imul` 使用 ECMAScript ToUint32/ToInt32 语义。
- 所有数学函数在解释器和 ARM64 JIT 编译代码中均可调用；`sqrt` 保留原生 `fsqrt` 快速路径，其余函数通过 builtin helper 执行。

### 网络、事件循环与真正的 async/await

| 调用 | 行为 |
| --- | --- |
| `tcp_listen(port)` | 创建绑定 `127.0.0.1` 的非阻塞监听 socket；失败返回 `nil` |
| `tcp_connect(port)` | 创建非阻塞客户端 socket 并发起 loopback connect；async task 内会挂起直到可写并检查 `SO_ERROR`；失败返回 `nil` |
| `sock_accept(fd)` | 接受一个连接；async task 内无连接时挂起等待可读，非 async 调用立即返回 `nil` |
| `sock_read(fd)` | 非阻塞读取：返回数据字符串；async task 内 EAGAIN 会挂起等待可读；非 async 调用 EAGAIN 返回 `nil`；EOF/错误返回 `""` |
| `sock_write(fd, s)` | 非阻塞写：返回写入字节数；async task 内 EAGAIN 会挂起等待可写；非 async 调用 EAGAIN 返回 `nil`；错误返回 -1 |
| `sock_close(fd)` | 注销事件监听、唤醒等待者并关闭 fd |
| `sock_error(fd)` | 读取 `SO_ERROR`（用于判断非阻塞 connect 是否成功） |
| `net_watch(fd, events)` | 更新事件关注：`1`=可读、`2`=可写、`3`=两者、`0`=注销 |
| `net_wait(timeout_ms)` | 底层等待接口：通过 kqueue（macOS）/epoll（Linux）等待，返回就绪事件数 |
| `net_ready(i)` | 返回第 i 个就绪事件 `(fd << 2) \| events` |

`async/await` 不是旧式的“调用 `await` 时才手动把函数跑完”：`async fn` 调用会创建任务并
放入事件循环 ready queue，由单线程任务调度器自动推进。调度器懒分配 ready ring、
kqueue/epoll backend、fd watch table 和 event buffer，支持同时等待 task 完成、timer
deadline 和 fd 可读/可写；没有活跃任务时自动退出，若所有剩余任务都无法取得进展则报
`async deadlock`。

| 语法/调用 | 行为 |
| --- | --- |
| `async fn f(...) {}` / `async f(...)` | 声明 async 函数；调用返回任务句柄并立即排入 ready queue；也可写成 `async fn(...) { ... }` lambda、async class method 或 module 成员 |
| `await expr` | 对任务句柄协作式等待其完成并返回结果；对普通值原样返回；等待 pthread 句柄时在 async task 内通过懒创建 per-VM self-pipe 完成通知等待，无定时轮询；失败任务会把原始 throw 值或错误信息重新抛出，可用 `try/catch` 捕获 |
| `sleep_async(ms)` / `async_sleep(ms)` | 挂起当前任务直到 timer deadline 到期；在 async 内 `sleep_ms(ms)` 也走同一合作式路径 |
| `run_event_loop([timeout_ms])` / `async_run` | 排空事件循环并返回本次完成的任务数；可选 timeout 到点先返回，剩余任务留给后续 drain；可在 async 任务内调用以驱动其他任务 |
| `task_done(task)` / `async_done(task)` | 查询任务是否已经完成（含取消/失败） |
| `task_cancel(task)` / `async_cancel(task)` | 取消任务；等待中的任务立即完成，运行中的任务在下一次 await/yield/sleep/fd wait 检查点终止，并级联取消它创建的子任务和当前 await 目标 |
| `await_all(tasks)` / `async_all(tasks)` | 等待任务数组全部完成并返回结果数组；任一任务失败会向等待者抛出；不会自动取消其他任务 |
| `await_any(tasks)` / `await_race(tasks)` / `async_race(tasks)` | 等待并返回最先完成（按完成序号）的任务结果；失败任务同样会抛出；不会自动取消其余任务 |
| `await_timeout(task, ms)` / `with_timeout(task, ms)` | 带 deadline 等待任务；超时会取消目标任务链并抛出 `"await timeout"` |
| `async_pending()` | 返回当前尚未结束且已调度的任务数 |
| `spawn f(args)` | 用函数值和参数数组创建已调度的 fiber 任务并返回句柄；配合 `await` / `join` 等待 |
| `join(task)` / `pthread_join(handle)` | 等待 fiber 或 pthread 完成并返回结果；`await` 也支持 pthread 句柄 |

关键语义：

- async 调用创建的 fiber 进入调度队列后按 FIFO 运行，直到显式 `await`/`yield`/timer/fd
  挂起点才让出 CPU；单线程、非抢占式，CPU 死循环仍会阻塞事件循环；需要多核 CPU 并行时
  使用真正的 `pthread` 或子进程。
- 任务内未捕获的 `throw` 或运行时错误会保存在任务上，`await`/`await_all`/`await_any`/
  `await_timeout` 若观察到该任务会重新抛出；没有任何等待者观察的错误会在本次事件循环
  drain 结束（包括程序退出前自动 drain）时报 `uncaught throw`。
- 顶层程序执行结束后会自动 drain 尚未完成的 async/spawn 任务；因此显式
  `run_event_loop([timeout])` 只控制中途等待，不改变最终清理语义。
- `socket`、`HTTP`（含 curl 子进程回退）、`sleep_ms`、`proc_run`/`proc_wait_handle`、
  `proc_wait`、`fd_read/fd_write` 以及 pthread 等待和 async task 内的 `mutex_lock`/
  `cond_wait` 都会自动接入事件循环；文件系统 API、DNS 解析和 `fork`/`pthread_create`
  初始化本身仍是同步调用。
- 静态类型检查支持 `task<T>` 和 `coroutine<T>` 标注/推导；`async fn` 调用推导为
  `task<T>`，`coroutine` / 含 `yield` 的 `thread` 调用推导为 `coroutine<T>`，
  `await` 会解包为 `T`。

### 子进程、管道与 IO

POSIX child process API 不改变单 VM/GC 模型：

| 调用 | 行为 |
| --- | --- |
| `proc_spawn(cmd)` | 通过 `/bin/sh -c cmd` 启动子进程，返回 pid；失败返回 `-1` |
| `proc_wait(pid)` | 等待子进程并返回退出码；信号终止返回 `128 + signal`；错误返回 `-1`；async task 内用 Linux `pidfd_open` / macOS `EVFILT_PROC` 等待退出，无轮询 |
| `proc_try_wait(pid)` | 非阻塞检查：运行中返回 `nil`，已退出返回退出码，错误返回 `-1` |
| `proc_kill(pid, sig)` | 向子进程发送信号，成功返回 `0`，失败返回 `-1` |
| `proc_run(program[, args][, opts_or_timeout])` | 执行并捕获 stdout/stderr；返回 `{code, stdout, stderr, timed_out}`；超时自动 kill；async task 内使用多 fd + pidfd/EVFILT_PROC 事件状态机，不阻塞事件循环 |
| `proc_start(program[, args][, opts])` | 启动子进程并返回 handle map：`pid/in/out/err/timeout_ms`；支持参数数组、stdin |
| `proc_wait_handle(handle[, timeout_ms])` | 读取剩余 stdout/stderr、等待退出并在 handle 上填充 `stdout/stderr/code/timed_out`；async task 内事件驱动等待三个 pipe 和子进程退出；非 async 调用保持同步 |
| `proc_kill_handle(handle[, sig])` | 取消/杀死异步子进程 |
| `fd_read(fd[, max])` / `fd_write(fd, data)` / `fd_close(fd)` | 管道读写与关闭；`data` 支持字符串或 typed array；async task 内遇到 EAGAIN 会临时设 `O_NONBLOCK` 并挂起等待 fd 就绪，正常/异常/取消路径都会恢复原 flags |

`proc_run`/`proc_start` 的第二个参数可为参数数组（直接 `execv`，否则经 `/bin/sh -c`）；
第三个参数可为 options 对象/Map：`{timeout_ms, cwd, env, stdin, args}`。
`env_get/env_set/env_all`、`getcwd/chdir/getpid/platform` 提供环境与工作目录操作；
`now_ms/now_us/monotonic_ms/sleep_ms` 提供时间 API，均保持 4 B 值模型与根栈 GC 安全。

### 文件、路径、Crypto、URL 与 HTTP

| API | 行为 |
| --- | --- |
| `read_file(path)` / `write_file(path, data)` / `append_file(path, data)` | 读写/追加文件；支持字符串或 byte/typed array |
| `file_stat(path)` / `list_dir(path)` / `path_exists(path)` | stat map `{size, mode, mtime, is_dir, is_file, uid}`、排序目录列表、存在性 |
| `remove_file` / `rename_file` / `make_dir` / `remove_dir` | 文件系统修改，成功 `0`、失败 `-1` |
| `path_join(...)`, `path_dirname/basename/extname/is_abs/normalize` | POSIX 风格路径操作 |
| `sha256_hex`, `md5_hex`, `base64_encode/decode`, `url_encode/decode`, `random_bytes(n)` | 无第三方依赖的加密/编码工具 |
| `http_get(url[, timeout_ms])` / `http_post(url[, body][, timeout_ms])` | HTTP/1.1 客户端，返回 `{status, headers, body}`；支持 chunked/content-length 与 timeout；async task 内明文 HTTP 的 connect/send/recv 及 https curl 子进程回退均为事件循环合作式等待 |

标准库模块（`import "std/fs" as FS;` 等）大多只是对这些 builtin 的薄导出封装，
不会增加常驻 VM 内存；HTTP/URL/加密实现直接放在 `src/os.c` 中，`std/kmp` 则是
用 `byte_array` + `int_array` 实现的纯 TinyJIT O(n+m) KMP package。

### 协程、线程与并行

```text
coroutine fn gen(n) {
  let i = 0;
  while (i < n) {
    let x = yield i * 10;
    if (x != nil) { print("sent", x); }
    i = i + 1;
  }
  return -1;
}
let c = gen(3);
print(resume(c));        // 0
print(send(c, 5));       // got 5, 10

async fn leaf(x) { return x * x; }
async fn mid(x) { return await leaf(x) + await leaf(x + 1); }
print(await mid(3));     // 25
let fast = spawn leaf(6);
print(await fast);       // 36

thread fn task(name, v) {
  print("start", name);
  yield v;
  print("end", name);
  return v * 2;
}
let t = spawn task("s", 5);
print(join(t));          // start s / end s / 10
```

| 语法/调用 | 行为 |
| --- | --- |
| `coroutine fn f(...) {}` / `coroutine f(...) {}` | 声明协作式函数；调用返回 coroutine 句柄，不立即执行 |
| `yield expr;` 或 `let x = yield expr;` | 挂起当前 fiber，返回 `expr`；恢复时 `yield` 表达式得到 `resume/send` 传入的值 |
| `resume(co[, value])` / `send(co, value)` | 恢复 coroutine，返回下一个 yield 值或最终 return 值 |
| `coroutine_done(co)` | coroutine 是否已经运行结束 |
| `pthread fn f(...) {}` / `pthread f(args)` | 声明并启动**真正的 OS pthread**；直接调用函数或使用 `pthread` 前缀都返回 pthread 句柄 |
| `thread fn f(...) {}` | 函数体包含 `yield` 时保持协作式 fiber；无 `yield` 时自动升级为 OS pthread |
| `spawn f(args)` | 用函数值和参数数组创建已调度 fiber 任务，返回句柄；配合 `await` / `join` 等待 |
| `parallel for (...) ...` / `parallel foreach (...) ...` | 接受并行循环语法并把函数标记为 parallel；当前单 VM 版本按确定性迭代顺序执行，保证共享堆/GC 安全，迭代体中的 yield 仍可协作挂起 |

每个 fiber 有独立值栈、独立异常处理栈和 64 KiB 原生 C 栈（`ucontext` 栈切换）；
完成时立即释放 C 栈/上下文/值栈，仅保留结果字段。GC 会把当前 fiber、caller 链、
ready queue、等待 task/timer/fd 的 fiber、`wait_targets` 目标与所有可达 `HJ_FIBER`
句柄的值栈和错误值作为根，并回收不可达 fiber 的资源。未使用 async 时调度器状态为
NULL，几乎零常驻内存；事件循环表按需增长。完整语义、内存约束、JIT 回退范围以及
pthread 隔离模型见 [docs/CONCURRENCY.md](docs/CONCURRENCY.md)。

### 真正的 pthread 与同步原语

```text
let counter = atomic(0);
let m = mutex();
let cv = cond();

pthread fn worker(n, counter) {
  let i = 0;
  while (i < n) {
    atomic_add(counter, 1);
    i = i + 1;
  }
  return n * 2;
}

let h1 = worker(500000, counter);
let h2 = pthread worker(500000, counter);
print(pthread_join(h1), join(h2), atomic_load(counter));
```

- `pthread fn` / `pthread f(args)` / `pthread_spawn` / `pthread_create` 使用 POSIX `pthread_create`，
  真正运行在多个 CPU 核上；每个 worker 有独立 `VM`、堆、GC 和函数元数据副本，主 VM 不受其 GC/栈影响。
- 参数、闭包捕获值、数组、Map、对象、struct 和返回值在边界处深拷贝；普通值不会跨线程共享。
  需要共享状态时通过全局同步句柄：
  `atomic/atomic_load/store/add/sub/exchange/cas/free`、
  `mutex/mutex_lock/trylock/unlock/free`、
  `cond/cond_wait/signal/broadcast/free`（也提供 `pthread_mutex_*` / `pthread_cond_*` 别名）。
- `pthread_self()`、`pthread_yield()`、`pthread_sleep_ms(ms)` 可用；`join` / `await` 可等待 pthread 句柄。
- 每个使用 pthread 的 VM 懒创建一组共享 self-pipe：worker 完成时置 `done` 并写 1 字节，
  事件循环唤醒所有等待者后立即 `pthread_join`，不再使用 1 ms 定时轮询；整个 VM 只有
  **一组 wake fd**，不会按线程数增加通知 fd。
- async task 内 `mutex_lock`/`cond_wait` 自动进入协作式等待队列，由 unlock/signal 写入
  同一 self-pipe 唤醒；同步上下文和非 async worker 仍使用原生 pthread mutex/cond。
  另提供 `mutex_lock_async`、`cond_wait_async` 显式别名。取消等待中的 pthread 不会
  杀死 worker，只是解除等待，worker 仍可被后续 `join`/`await` 或 VM 退出回收。
- 每个 worker 默认使用 1 MiB 原生栈、懒分配隔离堆，VM 退出会 join 未回收线程并释放其资源。
- 限制：worker 不自动复制模块全局对象/已初始化 import 状态，也不共享普通堆对象；跨线程共享请使用
  atomic/mutex/cond 句柄或把所需值作为参数传入。`parallel for/foreach` 仍是单 VM 顺序执行。

### 内嵌 ARM64 汇编

`asm("instructions", arg0, ...)` 是表达式，最多 4 个整数参数（按 `i64(x)` 转换），
分别放入 `x0..x3`；执行结束后 `x0` 作为 `i64` 返回。编译期把指令字符串汇编成
ARM64 机器码：JIT 直接内联发出，解释器使用同一子集的模拟器执行。

支持的直通式指令子集：

- `mov xd, xm` / `mov xd, #imm`（64-bit 立即数自动展开）
- `add` / `sub` 的寄存器或 12-bit 立即数形式
- `mul`、`sdiv`、`udiv`、`and`、`orr`、`eor`
- `lsl` / `lsr` / `asr` 的立即数或寄存器形式
- `cmp`、`csel`、`cset`、`neg`、`clz`、`rbit`、`nop`

寄存器仅允许 `x0..x17`；禁止访问 `x18..x30`、`sp`、`xzr`，不支持内存访问和分支/
调用指令，避免破坏 JIT 的 `x19=vm`、`x20=regs`、`x21=frame` 等运行时保留状态。
多行可用 `\n` 或 `;` 分隔，支持 `//` 注释。例如：

```text
let x = asm("mov x0, x0\nlsl x0, x0, #2\nadd x0, x0, x1", 10, 5);
```

## 内存设计

### 1. 32-bit 值与栈

```text
 31      30 29  28                         0
+---------+-----+---------------------------+
|  tag    |             payload           |
+---------+-----+---------------------------+
  tag 0: int29 (two's complement)
  tag 1: special (0 nil, 1 false, 2 true)
  tag 2: heap cell offset
  tag 3: inline typed small integer
         bits 28..27 = subkind (i8, i16, u8, u16)
         bits 26..0  = value
```

VM 值栈是 `uint32_t` 数组：初始 32 个槽（128 B），按约 4/3 倍增长。每个函数只预留自己的 `nregs` 个 4 字节槽，参数、局部变量和临时值都在其中；没有每帧的堆分配、没有独立的值类型标签数组、没有独立的 frame 对象。调用深度只维护一个整数计数器。JIT 生成的函数基础 native 栈帧为 32 字节（保存 `x19–x21` 和 `x30`），只在实际使用时按需追加 `x22..x28`（每个 8 B）、raw fuse scratch（24 B）或 f64 循环 shadow 槽；冷函数保持 32 B。

### 2. 字节码与程序元数据

- 寄存器式字节码，寄存器号 `u8`，常量/键/函数 id 为 `u16`
- 常见算术/比较指令 4 字节；`MOV`/`NEG`/`NOT`/`JMP` 3 字节；`RETNIL` 1 字节
- 常量池全局去重；常量描述每项 8 字节，字符串和 64-bit 数值字面量共用连续字节 blob（32-bit 数值常量直接放进描述符）
- 运行时再物化一个 `4 B/常量` 的值槽数组，直接给解释器和 JIT 读取
- 编译期几何增长的缓冲区在编译结束时 `realloc` 到精确大小
- 函数元数据 `TjFunc` 40 字节；对象键表项 8 字节；名字 blob 直接存字节

### 3. 堆：连续 cell、无 malloc 头、key/value 分组对齐

堆是一个连续的 `uint32_t` 数组。每个对象只有 1 个 32-bit 头：

```text
bit 31      : GC mark
bits 30..27 : kind (0 free block, 1 string, 2 array, 3 object,
                    4 i32, 5 u32, 6 i64, 7 u64, 8 f32, 9 f64,
                    10 map, 11 closure, 12 regex, 13 fiber, 14 typed array)
bits 26..0  : count / metadata
```

```text
string: [kind=1,len][raw bytes ...]                    4 B + len，4 B 对齐
array : [kind=2,count][v0][v1] ... [vN-1]              4 B + 4 B * count
object: [kind=3,count][u16 keys packed ...][u32 value ...]
        4 + 4*ceil(count/2) + 4*count B               与 4 B + 6 B * count 占用完全相同
i32/u32/f32: [kind][32-bit payload]                    2 cells = 8 B
i64/u64/f64: [kind][lo32][hi32]                        3 cells = 12 B
typed array: [kind=14,count][num_kind][raw element bytes ...]
        2 cells + ceil(count * element_size / 4) cells
raw wrapper: [kind=14,count][raw marker + elem_kind][addr lo32][addr hi32]
        固定 4 cells = 16 B；count 为 raw_slice 长度（raw_ptr 为 0）；
        底层 calloc/FFI 内存不在堆内，GC 只搬运/回收 wrapper，不扫描/释放地址
free  : [kind=0,word_count] ...                        只存在于死亡对象的 cell 中
```

宽数值对象不需要额外指针或通用分配器头：`i32/u32/f32` 只占 8 B，`i64/u64/f64` 只占 12 B；`i8/i16/u8/u16` 直接内联在 4 B 值里，完全不占堆。堆 header 的 27-bit 元数据字段同时把堆上限限制为约 512 MiB（`2^27 - 1` cells）。

对象把 `u16` key 连续打包在 `ceil(count/2)` 个 cell 中，随后是自然对齐、连续的 `u32` 值数组；总 cell 数与旧的 6 字节交错记录完全相同（`1 + ceil(count/2) + count`），但 GC 可顺序扫描值，JIT 也能对常见 2 字段对象直接做对齐加载。Typed array 把原始数值连续放在单个对象的 payload 里（1/2/4/8 B/元素），GC 按头部的元素种类直接跳过 payload、无需扫描每个元素。没有 handle table、没有每个对象的独立分配器头、没有空槽数组。

`raw_ptr<T>` / `raw_slice<T>` 复用 `HJ_TYPED_ARRAY` header（count 存 slice 长度），第二个
cell 存放 `0x200 + elem_kind` 或 `0x300 + elem_kind` raw marker，后两个 cell 保存
64-bit 裸地址，因此每个 raw 值固定只增加 16 B GC 堆占用的 wrapper，底层缓冲区大小由
`raw_alloc` 的 `n * elem_size` 决定，完全不受 GC 堆上限和标记/压缩扫描影响。GC
`object_word_count` 遇到 raw marker 直接按 4 cells 跳过；`heap_typed_array_view` 和 JIT
typed-array fast path 都会拒绝 raw marker，避免把裸地址误当内联 payload。

分配优先复用 free list，其次从 bump 尾部切分。容量不够时触发**非移动 mark-sweep**：

1. 从常量槽和整个活跃值栈（`stack[0..sp)`）标记；mark bit 直接放在对象头里，不额外占 bitmap。
2. 线性 sweep：清除存活对象的 mark，把相邻死对象合并成 `HJ_FREE` 块并放入外部 free list；尾部空闲直接回退 `heap_used`。
3. 存活对象**不移动、不重写引用**，所以没有 forwarding 表、没有 `memmove`，也不需要改栈/常量/对象字段里的任何引用。
4. 只有 free list 总空闲足够但碎片化到放不下请求大小（或 free block 过多）时，才回退到带 forwarding 表的原地滑动压缩 GC。

free list、mark worklist 和可选的 forwarding 表都跨 GC 复用，统计中单列为 `GC aux peak`。大缓冲区（≥256 KiB）使用匿名 `mmap`，扩容/收缩时立即 `munmap` 旧页，避免分配器缓存把峰值 RSS 抬高；小堆仍走普通 `malloc`。

### 4. JIT VM 内存

- **冷代码不映射**：默认阈值 64；10 次迭代的小循环在默认配置下不创建任何 JIT 页。
- **热循环 OSR**：解释器在回边累加热度；达到阈值后编译当前函数，并从循环头直接进入 native 代码继续执行，不重跑函数前缀。
- **共享代码页**：所有已编译函数 first-fit 打包进 `mmap` 页（Apple Silicon 上页大小 16 KiB），不是每函数一页；只有当前页放不下才申请新页。
- **紧凑生成代码**：ARM64 固定 4 字节指令；直接生成整数快速路径，溢出/字符串/集合操作回退 C runtime helper；helper 地址通过 `VM.rt_helpers[]` 间接加载（无绝对地址 literal pool），因此机器码位置无关且可由共享 JIT cache 跨进程复用。
- **不保留 JIT 中间表示**：翻译直接在临时 `u32` 缓冲区中完成，代码复制进可执行页后立即释放缓冲区；运行期只保留 `jit_code` 指针和大小。
- **W^X**：macOS 使用 `MAP_JIT` + `pthread_jit_write_protect_np` 在写入和执行的线程状态间切换；其他平台回退到 `mprotect`。
- **单次编译**：每个函数最多编译一次，代码区在 VM 销毁时统一释放。

16 KiB 是 Apple Silicon 可执行匿名页的硬下限，因此“已经 JIT 的程序”最低会有一页可执行映射；TinyJIT 用冷代码延迟映射、OSR 阈值和页内共享把这个成本压到最低。如果内存比速度更重要，`--no-jit` 完全关闭代码页。

### 5. 实测内存

`bench/layout.tj` 构造 100 个整数的数组、30 个字段的对象和 10 个 20 字节字符串：

```text
array : 4 + 100 * 4                    = 404 B
object: 4 + 30 * 6                     = 184 B
strings: 10 * (4 + 20)                 = 240 B
heap payload total                     = 828 B
```

实测（`./tj --stats bench/layout.tj`）：堆已用 **828 B**（207 cells），堆容量 964 B，值栈峰值 404 B，JIT 映射 **0 B**（没有热代码）。

`make bench` 在 Apple Silicon 上的一次运行摘要（时间为进程级测量，会随机器/负载波动）：

```text
workload              interp ms    jit ms  speedup  jit code  pages  stack peak  heap cap   GCs
fib(28) recursive          40.6      10.1    4.01x      944B      1        796B        0B     0
3M-iteration loop         121.7      44.2    2.75x      928B      1         32B        0B     0
30k alloc/churn            10.4       8.5    1.23x     2520B      1         72B      256B  7499

cold 10-iteration loop : 0 B mapped, 0 B native code
hot 3M-iteration loop  : 16,384 B mapped, 928 B native code
churn after --gc-end   : 120,001 allocations, 7,500 GCs, live 8 B, capacity 256 B,
                         GC aux peak 384 B, value stack peak 72 B
```

说明：JIT 映射按 16 KiB 页计；churn 中 120,001 次分配最终只保留 8 B 存活数据、堆容量 256 B，代价是大量 GC（在该机器上总耗时仍在 10 ms 量级）。基准数字会随机器/系统变化，可用 `make bench` 重新生成。

与常见 16 字节 tagged value + 8 字节堆槽/字段的朴素动态语言布局相比，同样数据仅值槽/字段槽部分就有约 4–5 倍差距（上例数组 404 B vs 约 1.6 KB，对象 184 B vs 约 1 KB）；这里不假设具体基线实现，比较仅按字节布局计算。

### 6. Programming Language Benchmarks — binarytrees

按 `Programming Language Benchmarks` 的 `bench.yaml` 协议（输入 15、18）实现并运行了 binarytrees。Apple M1 Pro 本机对象/GC 版本结果：

| 输入 | TinyJIT interpreter | TinyJIT JIT | JIT 加速 | JIT 峰值 RSS | 堆历史峰值 | GC 次数 | GC aux 峰值 |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 15 | 0.65 s | 0.20 s | 3.25x | 5.4 MB | 2.87 MB | 81 | 384 B |
| 18 | 6.99 s | 2.16 s | 3.24x | 29.5 MB | 21.79 MB | 115 | 384 B |

同一台机器上，用网站仓库里的现有实现对比：

- 输入 15：Bun 0.06 s、Java 0.09 s、Rust 0.16 s、Go 0.16 s、CPython 0.54 s、Lua 0.71 s、Ruby 0.73 s，TinyJIT 0.20 s；
- 输入 18：Java 0.39 s、Bun 0.55 s、C# 1.13 s、Go 1.65 s、Rust 1.79 s、TinyJIT 2.16 s、Zig 2.22 s、Swift 2.51 s、CPython 5.96 s、Ruby 7.15 s、Lua 7.93 s；
- 内存方面 TinyJIT 输入 18 为 29.5 MB，仅高于 Rust 17.7 MB，低于 Zig 33.5 MB、Swift 37.7 MB、Go 43.1 MB、CPython 47.5 MB、.NET 111 MB、Bun 147 MB、Deno 373 MB、Node 415 MB、Java 1141 MB。
- 对比 QuickJS 2026-06-04：TinyJIT 输入 15 为 0.20 s / 5.4 MB，QuickJS 为 0.69 s / 27.1 MB；输入 18 TinyJIT 为 2.16 s / 29.5 MB，QuickJS 为 7.49 s / 230.5 MB（快约 3.45x，内存低约 5.0–7.8x）。
- 对比 Bun 1.1 AOT（`bun build --compile --minify`）：输入 15 为 0.05 s / 68.0 MB，输入 18 为 0.56 s / 144.7 MB；相比直接运行 Bun 源码几乎无速度质变，产物约 52 MB，仍是嵌入 Bun/JSC 运行时的 standalone executable。TinyJIT 约慢 3.8x，但峰值 RSS 低 4.7–11.9x。

完整本机对比表、网站 2025-08-01 的 AMD EPYC 发布数据（输入 15/18）以及瓶颈分析见 [bench/BINARYTREES.md](bench/BINARYTREES.md)。可用 `make binarytrees` 重跑 TinyJIT 部分。

同一台机器上使用 `raw_ptr`/`raw_slice` arena + 本轮 raw JIT specialization 后，
binarytrees 达到输入 15 **150 ms / 3.30 MiB**、输入 18 **1570 ms / 10.39 MiB**；
同机对比 C++ 180 ms / 3.36 MiB 与 1910 ms / 17.45 MiB、Rust 170 ms / 3.62 MiB 与
1750 ms / 17.69 MiB、Bun 60 ms / 67.22 MiB 与 570 ms / 151.66 MiB、Node 90 ms /
69.77 MiB 与 650 ms / 437.31 MiB、QuickJS 700 ms / 27.09 MiB 与 7860 ms / 230.52 MiB。
raw 版本相比 GC object 版本快约 1.53x / 1.57x、峰值 RSS 低 38% / 57%；已比 C++ 快
1.20x / 1.22x、比 Rust 快 1.13x / 1.12x，同时输入 18 内存低约 40%，但比带优化 JIT
的 Bun/Node 慢 1.67–2.75x、内存低 14.6–42.1x。

与同名的低层 ARM64 JIT 汇编库 `dkvilo/tinyjit` 的构建检查、差异和共同循环微基准见 [bench/DKVILO_COMPARE.md](bench/DKVILO_COMPARE.md)。

`http-server` benchmark 现已用 kqueue/epoll + 非阻塞 socket + 语言级并发状态机实现：输入 500 约 0.02 s / 1.8 MB，输入 3000 约 0.10–0.13 s / 1.9 MB；同机输入 3000 对比 Rust axum/hyper 0.08 s / 79.3 MB、C++ Boost.Beast 0.23 s / 10.2 MB。协议、参考实现对比和内部统计见 [bench/HTTP_SERVER.md](bench/HTTP_SERVER.md)。

`merkletrees` benchmark：输入 15 为 **0.64 s / 7.7 MB**，输入 17 为 **2.92 s / 30.9 MB**（JIT 相比解释器约 2.0–2.1x）。本机输入 17 对比 Rust 0.95 s / 27.0 MB、C++ 0.96 s / 30.9 MB、Java 0.34 s / 926.7 MB、Bun 0.35 s / 113.7 MB、Python 26.64 s / 116.7 MB；完整数据与瓶颈分析见 [bench/MERKLETREES.md](bench/MERKLETREES.md)。

自包含矩阵加/乘 benchmark（N=512，flat int32 矩阵，134M 次乘加）：TinyJIT JIT **1.85 s / 7.9 MB**，解释器 8.98 s；同机 C++ 0.09 s / 5.6 MB、Rust 0.09 s / 5.7 MB、Go 0.14 s / 8.8 MB、Java 0.14 s / 44.4 MB、C# 0.17 s / 43.7 MB、Bun 0.24 s / 38.8 MB、Node 0.27 s / 50.9 MB、Python 23.39 s / 32.7 MB。源码、统计和复现命令见 [bench/MATRIX.md](bench/MATRIX.md)。

`json-serde` benchmark：`sample 5000` 为 **40 ms / 9.4 MB**，`canada 15` 为 **660 ms / 77.6 MB**。同机对比 `canada 15`：Bun 0.33 s / 202 MB、Rust 0.37 s / 607 MB、Node 0.45 s / 326 MB、Go 0.52 s / 112 MB、Deno 0.98 s / 503 MB、Python 1.25 s / 249 MB、Ruby 1.48 s / 166 MB；TinyJIT 在两个输入上峰值 RSS 均为最低。实现包含紧凑 JSON 对象/数组、ECMAScript 兼容浮点序列化、有界浮点格式化缓存，以及大堆 `PROT_NONE` 虚拟保留 + 按页提交（避免扩容复制导致的 RSS 双倍峰值）。完整协议、对比和复现见 [bench/JSON_SERDE.md](bench/JSON_SERDE.md)。

`lru` benchmark：`100 500000` 为 **0.20 s / 1.69 MB**，`1000 1000000` 为 **0.40 s / 1.72 MB**，`1000 3000000` 为 **1.17 s / 1.70 MB**。3M 输入同机对比 Rust 0.15 s / 1.72 MB、C++ 0.31 s / 1.52 MB、Node 1.60 s / 59.5 MB、QuickJS 1.94 s / 2.23 MB、Python 1.96 s / 17.5 MB、Bun 7.39 s / 125 MB。实现使用直接索引数组 + 双向链表 O(1) LRU，并新增可重复 `--arg` 与 `arg(i)` 多参数读取；完整协议、统计和复现见 [bench/LRU.md](bench/LRU.md)。

`knucleotide` benchmark：`250000_in` 为 **0.17 s / 6.53 MB**，`2500000_in` 为 **1.69 s / 50.19 MB**。2.5M 输入同机对比 Rust 0.20 s / 24.4 MB、C++ 0.28 s / 25.4 MB、Bun 0.93 s / 75.0 MB、Node 1.14 s / 167.5 MB、Python 1.37 s / 53.2 MB、QuickJS 2.54 s / 120.3 MB。实现使用新增的 `str_count`/`str_replace` 通用字符串 builtin，并在 TinyJIT 中完成排序、百分比格式化和输出；完整结果见 [bench/KNUCLEOTIDE.md](bench/KNUCLEOTIDE.md)。

`kmp` package + shared-cache benchmark：`stdlib/std/kmp.tj` 提供 O(n+m) KMP 前缀表/search/count API（`byte_array` + `int_array` 避免逐字符堆分配）。100 个并发 TinyJIT KMP script job 通过一个 `--cache-daemon` 共享 4,768 B 的编译产物（miss=1、compiles=1、hit=99），对比 100 个并发 C/Rust/Go/Python/Bun/Node.js/Lua/LuaJIT CLI 进程：TinyJIT shared cache 总 CPU 7.91 s、sum RSS 281.3 MB、max RSS 2.86 MB；C 总 CPU 1.26 s、sum RSS 159.6 MB、max RSS 1.61 MB；TinyJIT 相对 standalone 降低约 7.6% sum RSS / 8.3% max RSS。完整协议、各语言结果与 shared-page 计数说明见 [bench/KMP.md](bench/KMP.md)。

`kmp500` package benchmark：每个语言 package 含 500 个名字不同的自包含 KMP 函数（`kmp_000..kmp_499`），100 个并发 runtime 每个加载完整 package 并覆盖全部 500 个函数；TinyJIT 用 `--cache-daemon` 把一个 369 KB artifact 共享给 99 个 cache hit，每个 worker 只 JIT 编译实际调用的 5 个函数（`jit_funcs=6/503`）。结果：TinyJIT shared cache+JIT total CPU **4.48 s**、sum RSS **325.1 MB**、client median RSS **3.16 MB**；相对 standalone TinyJIT CPU **-29.7%**、sum RSS **-70.2%**、median RSS **-70.8%**；对比 100 个 C CLI 为 CPU 5.85x、sum RSS 2.16x。完整协议、package 大小与所有语言结果见 [bench/KMP500.md](bench/KMP500.md)。

`kmp5000` package benchmark：每个语言 package 含 5000 个名字不同的 KMP 函数（`kmp_000..kmp_4999`），**30 个并发 runtime** 全部加载完整 package，exact partition 让每 runtime 顺序执行 166/167 个函数，合计 **5000/5000 函数各执行一遍**；**LuaJIT 不使用预编译 bytecode**（Python `.pyc`/Lua `luac` 也统一关闭，解释型语言运行时从源码加载）；**C/Rust/Go 把编译时间与编译器峰值 RSS 计入 Total**（C 编译 14.545 s / 742.33 MB，Rust 41.507 s / 1281.41 MB，Go 2.716 s / 355.56 MB）。结果（总 CPU / 总内存）：LuaJIT 2.113 s / 258.28 MB、TinyJIT shared cache+JIT **2.934 s / 372.11 MB**、Lua 5.4 2.982 s / 290.80 MB、Bun 4.969 s / 1473.59 MB、Node.js 5.262 s / 2017.82 MB、Go 6.921 s / 466.88 MB、TinyJIT standalone 13.611 s / 2520.00 MB、C 14.594 s / 785.55 MB、Python 33.185 s / 9840.03 MB、Rust 41.232 s / 1356.34 MB。TinyJIT shared cache 相对 standalone：CPU **-78.4%**、30-run sum RSS **-85.2%**、client median RSS **-88.4%**。完整结果与分析见 [bench/KMP5000.md](bench/KMP5000.md)。

`kmp5000-recompile`（C/Rust/Go，每次不同 script+input）：30 个 job 各自生成不同 worker 源文件并重新编译，8 路并行编译、30 个不同 binary 并发运行（覆盖 5000/5000 函数）。结果：C compile 65.602 s wall / 475.769 s CPU / 22,046 MB RSS sum、30-run 0.145 s CPU / 42.86 MB sum RSS、total CPU 475.914 s / total mem 22,088.91 MB；Rust compile 203.763 s wall / 1,399.831 s CPU / 31,864.53 MB sum RSS、30-run 0.239 s CPU / 74.09 MB、total CPU 1,400.070 s / total mem 31,938.62 MB；Go compile 27.204 s wall / 227.195 s CPU / 10,989.66 MB sum RSS、30-run 0.261 s CPU / 113.17 MB、total CPU 227.456 s / total mem 11,102.83 MB。见 [bench/KMP5000.md](bench/KMP5000.md) 第 6 节。

全部语言将编译时间/编译内存与 30 并发运行合并后的最终总表（Total wall / Total CPU / Total memory 排名）见 [bench/KMP5000.md](bench/KMP5000.md) 第 7 节。

`kmp5000-flow` whole-flow benchmark：每个 package 含 5000 个不同名字 KMP 函数，30 个 client 使用不同输入/length/pattern 参数但**都调用同一个 `kmp_000`**（各执行 166/167 次，合计 5000 次调用并加载完整 package）；C/Rust/Go 先构建 package 库再并行执行 30 个 task compile/link+run pipeline，Python/Lua/LuaJIT/JS 加载完整源码 package；TinyJIT shared cache 共享 3,511,280 B artifact 并启用 Scheme C 共享 JIT native-code cache + 共享 STPK stub pack。最新 Phase A/B 优化结果：TinyJIT shared cache **flow wall 0.338 s、CPU_tot 0.955 s、peakMem 97.9 MB、avgConcM 62.8 MB、totMem 123.4 MB、avg/task 4.11 MB**，相对 standalone CPU -87.4%、wall -64.7%、totMem -93.3%；`jit_hits=87, jit_misses=4, jit_puts=4, jit_entries=4, jit_bytes=50,504`（无 eviction）。同机 LuaJIT 参考 CPU 1.420 s / peakMem 138.6 MB / totMem 223.2 MB / wall 0.221 s；本轮 shared 模式 CPU 已低于 LuaJIT，内存分别低约 29% / 45%，wall 仍受冷编译影响。另测 TinyJIT `--raw-kmp`：shared wall 0.308 s、CPU 1.012 s、peakMem 100.4 MB、totMem 125.5 MB、JIT cache `hits=87/misses=4/bytes=43,208`。完整结果与 Scheme C 分析见 [bench/KMP5000_FLOW.md](bench/KMP5000_FLOW.md)。

全部 benchmark（BinaryTrees / NSieve / Mandelbrot / MerkleTrees / Matrix /
JSON SerDe / LRU / K-Nucleotide / HTTP Server / NBody / KMP 系列 / Startup &
Zygote IPC / dkvilo 对比）的统一汇总、口径说明与最新一轮 KMP-5000
whole-flow（含 Zig 与 C/Zig/Go/Rust compile-vs-run 拆分）见
[bench/BENCHMARK_SUMMARY_ALL.md](bench/BENCHMARK_SUMMARY_ALL.md)；
最新原始数据索引见 [bench/results/README.md](bench/results/README.md)。
如需直接查看 TinyJIT 与 9 种语言在 **CPU 与总内存** 上一对一对比（KMP-5000
whole-flow：TinyJIT 总 CPU 第 1、总进程内存第 1），见
[bench/TINYJIT_ADVANTAGE.md](bench/TINYJIT_ADVANTAGE.md) 与图
[bench/TINYJIT_ADVANTAGE.png](bench/TINYJIT_ADVANTAGE.png)；C/Zig/Rust/Go
的**仅运行 vs 编译+运行** CPU/内存对比见
[bench/TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png](bench/TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png)
及 [bench/results/tinyjit_advantage_compile_vs_run.md](bench/results/tinyjit_advantage_compile_vs_run.md)。
全部场景的单张汇总图与文章见
[bench/BENCHMARK_ALL_SCENARIOS.png](bench/BENCHMARK_ALL_SCENARIOS.png)
与 [bench/BENCHMARK_ALL_SCENARIOS.md](bench/BENCHMARK_ALL_SCENARIOS.md)
（生成脚本 [bench/benchmark_all_scenarios.py](bench/benchmark_all_scenarios.py)）。

## JIT 概览

字节码先由寄存器式编译器生成；JIT 是一个手写 ARM64 汇编器/翻译器：

- native 入口签名：`TjValue fn(VM *vm, TjValue *regs)`；`x19 = vm`，`x20 = regs`，`x21 = regs - vm->stack` 字节偏移。
- 默认 29-bit `int` 的 `+ - * / %`、比较和分支直接生成 ARM64 指令；`i8/i16/i32/i64/u8/u16/u32/u64/f32/f64` 通过按 opcode 惰性生成、跨函数共享的 ARM64 数值 fast-path stub 执行原生算术、比较、取负和 `sqrt`，同类型路径失败或混合类型提升时回退 `tj_rt_binop` 等 runtime helper。
- 2 字段对象（树节点、pair、record）在 JIT 内联 bump 分配；1–4 字段对象的 GETPROP/SETPROP 在 JIT 内联 header/key/形状检查和直接对齐读写，失败回退 helper。
- 自递归调用使用原生 `BL` 快速路径；其他静态已知的非闭包/默认参数/可变参数用户函数在目标已 JIT 编译时也直接建立 4 B VM callee frame 并 `BLR` 到 native 入口，未编译时回退 `tj_rt_call`；identity/常量叶子函数在调用点直接内联，不建立 frame；VM frame nil-fill 用成对 `STP W` 写两个槽。
- 满足条件的简单 raw 自递归函数走 **native fast recursive entry**：boundary thunk 一次解码 wrapper 并压入一个 VM root slot，内部入口用 `w0..w3` 寄存器传参、`x22/w23/w24` 携带已解码 base/len/valid、`x20` 指向 native stack slot 数组（`16 + align16(nregs*4)` B frame，binarytrees 80 B），递归 self-call 不再建立 VM frame；任何 cold/越界/类型错误进入 `tj_rt_fast_deopt` 物化完整 VM 帧后继续解释执行。
- 普通数组、`u8_array`/`byte_array` 和 `raw_ptr`/`raw_slice` 的 `GETIDX`/`SETIDX` 生成内联 fast path；raw 路径支持 `int/i8/i16/u8/u16/i32/u32/f32` 元素（raw marker/kind/非负 tag-0 索引/非空地址/slice bounds guard + 直接 load/store，`i32/u32/f32` 内联 2-cell 分配），`i64/u64/f64`、负索引/宽索引和错误边回退 cold helper；`len()` 对常见 heap 容器内联读取 header count（`raw_slice` 也可内联，`raw_ptr` guard 失败回退 helper 以保持与解释器相同的报错）；raw 反馈进入 guarded loop specialization（循环头提升 base/len），函数入口一次性解码 raw 参数到 `x22/w23/w24`，`(p + off)[idx]` 可融合为 base+scaled-index 直接访问消除临时 wrapper；raw 指针加减和相等比较仍走 cold helper；`OP_NOT` 和单个内联常量（int/small-int/bool/nil）直接生成 ARM64 指令。
- 模块全局 `GETGLOBAL/SETGLOBAL`、闭包 `CLOSURE/GETCAP/SETCAP` 和动态调用 `CALLV/CALLVA` 已接入 JIT helper，使闭包、默认/可变参数、类方法和 module 函数可以进入 JIT；`try/throw` 等仍回退解释器。
- 调用 helper 后重新从 `vm->stack + x21` 恢复 `x20`，因为 C helper 可能扩展值栈或触发 GC；GC 只改堆和栈槽内容，不改 `x21` 偏移。
- 条件跳转、返回、OSR 入口通过 fixup 表在函数代码生成完成后回填相对偏移。
- OSR stub 复用同一个 32 字节 prologue，然后直接 `b` 到循环头的 native 指令。
- 冷路径全部生成在函数 epilogue/OSR 之后的 cold section，并通过 `vm->cold_stubs[]`
  共享跨函数 trampoline；热路径只保留快路径检查和短分支。
- 热函数在 warmup 后获得 1 B/bytecode-site 的持久化 type feedback；JIT 据此生成
  guarded loop specialization（数组/typed-array/raw_ptr/raw_slice kind + bounds
  提升到循环外寄存器），guard 失败通过 `tj_rt_deopt` 在当前 VM 帧上恢复解释器执行。
- 每个 JIT 函数先经过 `ir.c` 构建 SSA IR（CFG/支配树/dominance frontier/phi/重命名），
  再做 block-local 线性扫描寄存器分配；优先使用 caller-saved `w9..w15`，跨 `OP_CALL`
  且使用 >= 8 次的区间使用 callee-saved `x25..x28`（按需保存），直接调用前后 spill/
  reload 活跃寄存器；spill 复用现有 4 B VM 槽，IR 在安装代码后立即释放。
- 编译器 AST 阶段做保守 escape analysis + scalar replacement：不逃逸的局部对象字段
  改写为独立局部变量，直接消除堆分配。
- 堆新增 copying 年轻代 GC（默认 32 KiB nursery，原地压缩，无 semispace；每 64 cells
  检查点代替完整 forwarding table）；old 区远大于 nursery 时自适应切换为经典 bump +
  full sweep，避免大堆下扫描 old 区的开销。

完整指令编码、翻译流程、helper ABI 和 GC 不变式见 [docs/DESIGN.md](docs/DESIGN.md)。

## 测试与验证

```sh
make test
```

测试套件包含 58 个正向程序（解释器与 JIT 输出逐字节比较）、72 个错误程序，以及
import 预处理/嵌套相对导入、http-server 输入 10、merkletrees 官方输入 10、matrix
输入 32、nbody 官方输入 1000、lru 官方输入 10 1000、nsieve 官方输入 4 的
JIT/解释器冒烟测试、C FFI 动态库/结构体/嵌套结构体测试、stdin/TJ_PATH/标准库模块测试和
本地 HTTP GET/POST 回环测试；覆盖算术/
比较/短路、全部整数/浮点类型与转换、大整数乘法溢出、嵌套作用域、递归和相互递归、
多参数/深递归自调用、数组/对象/字符串、binarytrees 官方单元测试（输入 10）、JSON
解析/序列化/MD5/浮点格式、完整数学内置函数与类型保持、内嵌 ARM64 汇编、子进程 API、
LRU 与多参数 `arg(i)`、GC 压力、free-list 碎片化与压缩回退、堆收缩、OSR、热函数
入口、宽栈帧触发 helper 内栈增长、冷循环零 JIT 映射，以及 JSON 内存统计不变式；
新增语法测试覆盖 `for`/`foreach`/`break`/`continue`、解构/展开/默认/可变参数、
lambda/闭包/一等函数、`try`/`catch`/`throw`、类型标注/`type`/`struct`/`class`、
`module`/`namespace`/`import`、正则字面量与正则 builtins、coroutine/yield、
真实事件循环 async/await（并发 timer/fd、组合器、timeout/cancel、错误传播、async
method/closure/module、嵌套事件循环、类型标注、事件驱动子进程捕获、pthread 完成
通知与 async mutex/cond 等待）、thread/spawn/join、parallel
for/foreach，以及 int/uint/float/byte typed
array、typed array GC/压缩、类型标注、struct/class 数组 `T[]`、JSON 序列化，
`raw_ptr<T>`/`raw_slice<T>`（别名、指针算术、null/越界检查、GC 压力下的地址稳定性、
`foreach`/`seq_get`、地址往返、手动释放、hot JIT 函数与 FFI `ptr` 直传，
`50_raw_jit_fastpath` 覆盖 int/i8/i16/u8/u16 内联 raw 索引/赋值、负值与负索引/
u64 宽索引 cold 回退，`51_raw_jit_loop_2cell` 覆盖 raw 循环特化与 i32/u32/f32
2-cell 内联分配，`52_raw_fused_ptr_arith` 覆盖 `(p + off)[idx]` 融合与 cold
scratch 回退，`53_call_conv_leaf` 覆盖叶子函数内联与跨调用 IR 寄存器，
`54_raw_loop_hoist_fallback` 覆盖入口 raw hoist guard 失败与 deopt）。
`55_native_fast_recursive` 覆盖 raw_ptr/raw_slice native fast 递归、1800 层深递归、
boundary guard 失败回退与 in-body deopt，错误用例 `fast_native_slice_bounds`
覆盖 fast recursive 帧内越界 deopt；`57_raw_loop_four_roots` 覆盖四根 raw root
循环特化（含第三个/第四个 root 的 spill 路径），`58_typed_loop_i32_u32_f32`
覆盖 i32/u32/f32 typed-array 循环与 2-cell 数值分配；
以及真实 pthread、atomic/mutex/cond、跨线程值拷贝与错误传播。
`tests/run.sh` 在 `arm64` 上还
强制检查需要 JIT 的用例确实编译并执行了 native code。模块缓存测试额外覆盖
`--compile-artifact`/`--artifact` 预编译与损坏拒绝、`--cache-dir` 重启磁盘命中及
依赖失效、`--cache-verify` 严格路径、daemon 异步编译期间 `STATS` 响应、
同 key waiter 合并与 `WAIT` 重试。

另外开发时运行了 UBSan（`-fsanitize=undefined -fno-sanitize-recover=undefined`）解释器/JIT 全部正向用例，以及 550 个随机生成程序（算术/控制流、集合/字符串/GC、大整数边界）的解释器/JIT 输出对比。

## 目录

```text
tinyjit/
  Makefile
  README.md
  docs/DESIGN.md
  docs/PREVIEW_1.md
  src/
    tj.h             公共类型、32-bit 值编码、opcode、Program/Stats
    runtime.h        VM、堆布局、helper/JIT 接口
    compiler.c       lexer/parser/AST/寄存器字节码编译器/反汇编器
    heap.c           压缩堆、标记-滑动压缩 GC、对象打包读写
    vm.c             VM 生命周期、解释器、内置函数、helper、OSR 入口
    net.c            非阻塞 TCP socket + kqueue/epoll 事件循环内置函数
    json.c           JSON 解析/序列化、ECMAScript 浮点格式、MD5、文件读取
    imports.h/.c     import 展开、TJ_PATH 与 stdlib 包解析
    os.h/.c          进程/管道、环境、文件、path、时间、SHA-256、Base64、URL、HTTP
    ffi.h/.c         extern 符号解析、ARM64 ABI thunk、C struct 字段映射
    pthread_rt.h/.c  真实 POSIX pthread worker、VM 隔离拷贝、atomic/mutex/cond
    asm.c            内嵌 ARM64 汇编器与解释器模式模拟器
    context.h/.c     协作式 fiber 的 ucontext 栈切换封装
    ir.h / ir.c      临时 SSA IR、CFG/phi 构造、线性扫描寄存器分配计划
    jit_arm64.c      ARM64 指令编码器、翻译器、共享代码页/OSR stub、cold stub
    main.c           CLI 和内存报告
  examples/          hello.tj, fib.tj
  stdlib/std/        fs/os/path/http/url/time/crypto/json/map/net/kmp 标准库模块
  tests/             58 个正向用例 + 72 个错误用例 + imports/ + ffi/ + run.sh
  bench/             microbenchmark、layout、binarytrees、http-server、merkletrees、matrix、nbody、json-serde、lru、knucleotide、nsieve、kmp、kmp500、kmp5000、kmp5000-recompile、kmp5000-flow、全量汇总 BENCHMARK_SUMMARY_ALL.md 及 results/ 原始数据
```

## 限制

- 原生 JIT 只实现 ARM64（macOS Apple Silicon 已验证；Linux arm64 走 `mprotect` 回退路径）。其他架构自动回退到解释器。
- 主 VM 仍按单线程使用；每个真正的 pthread worker 拥有独立 VM/堆/GC，不能直接共享普通
  语言对象引用；跨线程共享通过 atomic/mutex/cond 句柄或值拷贝完成。
- 默认 `int` 是 29-bit；需要更大范围时使用 `i32/i64/u32/u64` 或浮点类型。仍有 255 个同时活跃寄存器/函数、16-bit 跳转偏移、最多 127 个对象字面量字段（受寄存器窗口限制）。
- 数组定长；`append` 返回新数组。纯静态对象字面量字段集合定长，class/module 在创建时预先放入
  所有已知字段/方法；需要任意动态键增删时使用 `map(...)` 或含计算属性的对象字面量
  （紧凑线性 backing array，不引入额外 hash table）。解构/展开提供的临时数组仍是普通定长对象。
  `typed array` 也定长且整个缓冲区一次性分配，元素只能是其声明数值类型。
- `raw_ptr<T>` / `raw_slice<T>` 的底层内存不受 GC 管理，需手动 `raw_free_memory`；
  不能指向会被 GC 移动的 GC 堆对象；`raw_ptr` 索引无 bounds check，别名释放/悬空
  指针/错误长度由调用者负责。`raw_slice_from_address` 等不会验证真实分配大小。
- `pthread fn`、无 `yield` 的 `thread fn`、`pthread_spawn`/`pthread_create` 已使用真实
  POSIX pthread 并可利用多核；含 `yield` 的 `thread fn`、`coroutine`、`async/await`、
  `spawn` 使用单 VM/单线程协作式 fiber + kqueue/epoll 事件循环，不声称 CPU 并行，
  也没有抢占式调度（CPU 密集 async 任务会阻塞同 VM 的其他任务）。`parallel for/foreach`
  仍是确定性顺序执行。
- `async/await` 的 timer、task、socket/HTTP、子进程管道捕获与退出、pthread 完成、
  async 内 fd 等待以及 async 内 mutex/cond 等待都是真正事件驱动的；DNS、文件系统
  API、`fork`、pthread/VM 初始化拷贝和显式同步上下文调用仍可能阻塞调用线程。
- `import` / 字面量 `import("...")` 在编译阶段展开（文件、stdin 和
  `tj_compile` API 一致）；非字面量运行时路径暂不触发运行时编译。
- fiber 每个有独立 64 KiB C 栈和按需值栈；`--stats` / `--json` 的 `fibers` 字段会
  统计存活 fiber 数量、原生 C 栈和独立值栈字节数，并计入 tracked allocation 总计。
- 内嵌 `asm` 只支持 `x0..x17` 的直通式 ALU 子集，不支持内存访问、分支或任意 ARM64 指令；仅 ARM64 目标上具有实际原生执行意义。
- C FFI 的 ABI thunk 当前仅 ARM64；其他宿主会报错。`extern fn` 最多 8 个参数，C struct
  参数按指针传入，C 函数不能直接按值返回 struct。
- JIT 以内存紧凑为先：值仍在 4 字节 VM 槽中，SSA IR 与寄存器分配仅作为临时编译计划，
  安装代码后立即释放；代码页在 VM 生命周期内不回收。
- binarytrees 这类“每个节点都要分配 + 每次递归都跨 helper”的负载暴露了当前 JIT 的调用开销；完整对比见 `bench/BINARYTREES.md`。
- `--stats` 统计堆、值栈、程序缓冲区、代码页和 VM 结构；host C 栈只报告生成的 32 B JIT saved-reg 帧估算，不包含 libc/递归 helper 的原生栈。
