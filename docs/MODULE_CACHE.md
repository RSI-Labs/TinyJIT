# TinyJIT Module Cache（Phase 1 / Phase 2 / Scheme C）

preview_1 为编译期 `import` 增加了两级缓存，目标是在不改变语言语义、不引入第三方
依赖、不增加运行时堆对象的前提下，减少重复的文件读取、重复的 import 展开、重复的
路径解析，以及重复编译产生的 bytecode/常量表/函数元数据；同时实现 Scheme C，
把首个客户端编译出的 ARM64 JIT 机器码也通过共享内存缓存给后续客户端。实现保持
极小内存：

* Phase 1 是**进程内 / Zygote 父进程内**的 stat-validated 源文件与展开结果缓存；
* Phase 2 是独立的 `--cache-daemon`，在内存中维护可序列化的 `ModuleArtifact`
  （不可变 `Program` blob），通过 Unix domain socket + `SCM_RIGHTS` 把共享文件
  描述符交给客户端，客户端校验后 `mmap(PROT_READ, MAP_SHARED)` 读取。
* Scheme C 在同一 daemon 中维护第二层**共享 JIT native code cache**：按
  `(arch, compiler_version, ABI signature, program hash, feedback signature, fid, osr_bc)`
  缓存位置无关的 ARM64 机器码、relocation 表和 deopt/GC 元数据；客户端校验后
  直接映射为只读可执行页（或等价 fallback），跳过重复的 JIT 编译和主函数代码分配。

代码位置：

* `src/imports.c` / `src/imports.h`：Phase 1 缓存、依赖图与展开 API；
* `src/module_cache.c` / `src/module_cache.h`：`ModuleArtifact` 序列化、daemon、
  `TjJitCodeBlob` 序列化/校验、daemon、客户端 IPC、共享 fd 与统计；
* `src/jit_arm64.c`：PIC helper table（`VM.rt_helpers[]`）、JIT relocation 记录、
  shared JIT cache 命中安装/回退和缓存写入；
* `src/compiler.c`：`tj_compile_ex_deps()` 把依赖图传给 artifact 序列化；
  `tj_program_free()` 识别 artifact-backed `Program`（`artifact_map`），释放
  heap 元数据并 `munmap`；
* `src/main.c`：CLI 选项与 JSON `module_cache` 统计；
* `tests/test_module_cache.c` 与 `tests/run.sh`：缓存单测和集成测试。

## 1. CLI 与 JSON

```sh
# 启动常驻 artifact cache daemon（前台运行，Ctrl-C/SIGTERM 退出并清理 socket）
./tj --cache-daemon /tmp/tinyjit-cache.sock
./tj --cache-daemon /tmp/tinyjit-cache.sock --cache-max-bytes 33554432

# 客户端优先从 daemon 获取/校验 mmap artifact，并共享 JIT native code；
# daemon 不可用或校验失败时回退本地编译
./tj --cache-socket /tmp/tinyjit-cache.sock app.tj
./tj --cache-socket /tmp/tinyjit-cache.sock --json app.tj

# 查询 daemon 指标（输出一行 JSON 到 stdout）
./tj --cache-stats /tmp/tinyjit-cache.sock

# 禁用 Phase 1 进程内源/展开缓存，并限制缓存字节数
./tj --no-module-cache app.tj
./tj --cache-max-bytes 16777216 app.tj
```

选项语义：

| 选项 | 说明 |
| --- | --- |
| `--cache-daemon SOCKET` | 启动 Phase 2 artifact cache daemon；默认 artifact LRU 上限 64 MiB |
| `--cache-socket SOCKET` | 先从 daemon 获取 artifact 并 mmap，同时启用 Scheme C JIT native code cache；连接/校验失败时自动回退本地编译 |
| `--cache-stats SOCKET` | 以 JSON 打印 daemon 版本、模块 artifact 和 JIT blob 的命中/未命中/编译/失效/淘汰/字节/条目数 |
| `--cache-max-bytes N` | daemon 模式下分别限制 module artifact LRU 与 JIT blob LRU 的字节数；客户端模式下限制 Phase 1 源缓存字节数（未指定时 daemon 默认每个 LRU 64 MiB，Phase 1 默认 16 MiB） |
| `--cache-dir DIR` | daemon 持久化 artifact 目录；文件用 `<key-hash>.tjma`、0600、临时文件+原子 rename 写入；重启后按 artifact hash + 依赖 stat 验证直接命中 |
| `--cache-compile-jobs N` | daemon 最大并发编译子进程数（默认 1、范围 1–16；默认 1 保持内存峰值最低） |
| `--cache-verify` | 客户端强制完整重算 artifact FNV-1a hash；默认信任同用户 0600 socket daemon，仅校验 header/ranges/deps stat |
| `--compile-artifact OUT` | 将源文件及其 import 展开后编译并序列化为预编译 artifact 文件 |
| `--artifact FILE` | 直接 `mmap` 并执行预编译 artifact（仍校验 magic/version/header/hash/range） |
| `--no-module-cache` | 关闭 Phase 1 源文件/展开/路径缓存（Phase 2 artifact 缓存仍可独立工作） |

`--json` 的内存报告新增：

```json
"module_cache": {
  "enabled": true,
  "hits": 0,
  "misses": 3,
  "raw_hits": 0,
  "raw_misses": 3,
  "expanded_hits": 0,
  "path_hits": 0,
  "evictions": 0,
  "entries": 3,
  "bytes": 2120,
  "max_bytes": 16777216
}
```

启用 JIT 后 `--json` 的 `jit` 对象新增（其余原有字段保持不变）：

```json
"jit": {
  "code_bytes": 13488,
  "arena_used_bytes": 5032,
  "mapped_bytes": 16384,
  "shared_bytes": 10808,
  "cache_hits": 5,
  "cache_misses": 0,
  "cache_puts": 0
}
```

`--cache-stats` 输出：

```json
{"version":1,"hits":1,"misses":1,"compiles":1,"invalidations":0,
 "evictions":0,"bytes":1496,"entries":1,"max_bytes":67108864,
 "jit_hits":5,"jit_misses":5,"jit_puts":5,"jit_evictions":0,
 "jit_bytes":10808,"jit_entries":5,"jit_max_bytes":67108864}
```

Zygote 服务在 `--zygote` 预加载阶段同样会经过 Phase 1 缓存：父进程编译顶层程序并
展开公共模块后，源文件、展开源码、路径解析结果和 `Program` 都保留在父进程地址
空间；`fork()` 子进程通过 COW 共享这些只读页，无需重新读取或展开。可以组合
`--cache-socket` 与 `--zygote`，让父进程先拿到 daemon 的共享 mmap artifact；子进程
按需编译的新函数也会从同一个 daemon 读取共享 JIT blob。

## 2. Phase 1：进程内 stat-validated 缓存

### 2.1 缓存键与数据

每个文件缓存条目以以下 fingerprint 作为 key：

```text
canonical_path, dev, ino, size,
mtime_sec, mtime_nsec, ctime_sec, ctime_nsec
```

* 路径在可用时用 `realpath` 规范化，保证同一文件的相对/绝对路径命中同一条目；
* 每次读取前重新 `stat` 并同时校验所有字段；任一字段变化即视为 miss；
* 每个条目按需保存：
  * **raw source**：原始字节 + 内容 FNV-1a 64 位 hash；
  * **expanded source**（上下文无关时）：前缀（prefix）+ 展开后的 body + 传递依赖
    列表 `TjImportDeps`；
  * **path resolution**：`(current_path, 解析相关环境, import 相对路径) -> 解析路径`
    的 LRU 表（最多 512 条）。

展开/路径解析还与运行环境相关（相对 package 目录、`stdlib` 回退和 `TJ_PATH`）。
因此 expanded/path 缓存额外携带环境上下文 `cwd + "\n" + TJ_PATH`，避免同一 daemon
进程处理不同 `cwd` / `TJ_PATH` 请求时误用旧的展开结果。

### 2.2 import 展开与依赖图

`tj_expand_imports_ex(src, len, current_path, out_len, deps_out, err, errcap)`
在预处理 `import` 时：

1. 对每个文件优先查 raw cache；命中时复制/构造展开输入，不再次 `read(2)`；
2. 若文件展开不依赖动态 import 序号（`ctx.dyn_id` 不变），查/写 expanded cache，
   使重复 import 不再重复递归展开；
3. 相对路径/包名解析先查 path resolution cache；
4. 每个依赖记录其 canonical path、stat fingerprint 和内容 FNV-1a hash，最后按路径
   排序并计算 `graph_hash`（FNV-1a 覆盖所有依赖项），写入 `deps_out` 与 artifact
   header。

公开 API（`imports.h`）：

```c
void tj_module_cache_configure(bool enabled, uint64_t max_bytes);
void tj_module_cache_clear(void);
void tj_module_cache_get_stats(TjModuleCacheStats *out);
char *tj_module_cache_read_file(const char *path, size_t *out_len,
                                TjModuleFileInfo *info_out,
                                char *err, size_t errcap);
char *tj_expand_imports_ex(const char *src, size_t len,
                           const char *current_path, size_t *out_len,
                           TjImportDeps *deps_out, char *err, size_t errcap);
Program *tj_compile_ex_deps(const char *source, size_t length,
                            const char *path, char *error, size_t error_cap,
                            TjImportDeps *deps_out);
```

Phase 1 的 raw/expanded/路径缓存是线程安全的（pthread mutex）；按字节数做全局
LRU 淘汰，超过 `max_bytes` 时淘汰最久未使用条目，并累计 `evictions`。

## 3. Phase 2：ModuleArtifact 与共享 mmap

### 3.1 可序列化 `ModuleArtifact`

`Program` 中与地址无关、编译后不再修改的部分被打包成单个只读 blob：

```text
TjArtifactHeader (216 B, 版本化)
  code            bytecode
  consts          常量描述符 (nconsts * 8 B)
  strings         字符串字节 + 宽数值字面量
  names           名字表
  keys            属性 key 表 (nkeys * 8 B)
  asm_words       内嵌汇编指令 (asm_len * 4 B)
  asm_snips       汇编片段表 (nasm * 8 B)
  funcs           函数元数据 (nfuncs * 24 B 只读固定记录)
  externs         FFI 外部函数记录 (nexterns * 32 B)
  ffi_structs     FFI 结构体表 (nffi_structs * 16 B)
  ffi_fields      FFI 字段表 (nffi_fields * 16 B)
  dep_records     依赖记录 (dep_count * 72 B)
  dep_paths       依赖 canonical 路径 (NUL 结尾字符串拼接)
```

关键约束：

* magic = `0x414D4A54`（`TJMA`），version = `TJ_ARTIFACT_VERSION`（当前 4），
  header size / total size / 每个 section 的 offset 和长度都在 header 中；
* 所有 section 8 字节对齐；所有 range 在打开时做越界、对齐和 NUL 检查；
* header 中的 `hash64` 是整个 blob 的 FNV-1a 64 位 hash（计算时跳过 `hash64`
  字段自身 8 字节），header 的 `graph_hash` 是依赖图指纹；
* header 的 `jit_program_hash` 在编译/序列化时预计算，覆盖 Scheme C key 所需的
  不可变 Program 字段；客户端打开 artifact 后直接复用，不再重新扫描 bytecode/
  consts/strings/names/funcs；
* 每条依赖记录 72 字节：`dev, ino, size, mtime_sec, mtime_nsec, ctime_sec,
  ctime_nsec, content_hash, path_off, path_len`；
* `funcs` 使用 24 字节只读记录保存 `code_off/code_len/name_off/name_len/arity/
  min_arity/variadic/nregs/flags/reserved/reserved2`；`TjFunc` 已移除
  `hot/jit_code/jit_size` 等运行期字段，`Program.funcs` 直接指向 mmap 只读视图；
  所有运行期可变状态放在每 VM 的稀疏运行时侧表：`func_rt_map[nfuncs]` 只占
  4 B/函数（存池内字节偏移，0 表示未分配），仅实际热/编译函数才分配
  `TjFuncRuntime` 池条目（`jit_code/jit_size/osr_off/hot/flags`）；feedback 同样
  使用 `func_feedback_map[nfuncs]`（4 B/函数）+ 稀疏 buffer 数组。序列化时仍清除运行期
  `F_COMPILED/F_COMPILING` 位，只保留静态函数属性；
* `TjExtern`/`TjFfiStruct`/`TjFfiField` 也做显式字段序列化；`ffi_structs[].fields`
  在打开时恢复为 heap 数组（`externs`/`ffi_structs` 为可写 heap 副本，
  `code/consts/strings/names/keys/asm_words/asm_snips/funcs` 直接指向 mmap 的
  只读视图）；共享页在客户端以 `PROT_READ` 映射，运行期绝不写入；

`TjArtifactHeader` 采用主机字节序结构体直接写入，artifact 仅用于**同一机器、同一
ABI/字节序、同一 `TJ_ARTIFACT_VERSION`** 的 daemon/client；修改结构体布局必须提升
`TJ_ARTIFACT_VERSION`。

打开 API：

```c
uint64_t tj_module_artifact_hash(const uint8_t *data, size_t size);
uint64_t tj_program_jit_hash(const Program *p);
uint8_t *tj_module_artifact_serialize(const Program *p,
                                      const TjImportDeps *deps,
                                      size_t *out_size, char *err,
                                      size_t errcap);
bool tj_module_artifact_deps_fresh(const uint8_t *data, size_t size);
bool tj_module_artifact_validate(const uint8_t *data, size_t size,
                                 uint64_t expected_hash,
                                 TjArtifactHeader *out);
Program *tj_module_artifact_open(void *map, size_t size, char *err,
                                 size_t errcap);
bool tj_module_artifact_store_file(const char *path,
                                   const uint8_t *data, size_t size,
                                   char *err, size_t errcap);
Program *tj_module_artifact_open_path(const char *path, bool check_deps,
                                      char *err, size_t errcap);
bool tj_compile_file_to_artifact(const char *input_path,
                                 const char *output_path,
                                 char *err, size_t errcap);
```

`tj_module_artifact_open()` 校验失败不会接管 `map`；成功时 `Program.artifact_map`
记录 mapping 大小，`tj_program_free()` 负责 `munmap`。

客户端 fetch 路径使用 `tj_module_artifact_validate()` 一次完成 header/range/
FNV hash 校验，随后 `deps_fresh_validated()` 和 `open_validated()` 复用同一份
已校验 header，不再重复扫描整个 blob。默认 `--cache-socket` 对同用户 0600
本地 daemon 使用快速路径：解析/校验 header 与 section range、校验 header hash
与响应 hash 一致、校验全部依赖 stat，但不重新扫描所有字节；`--cache-verify`
恢复完整字节 hash 校验。`--artifact` 文件、磁盘 cache 载入和公开
`tj_module_artifact_open()` 仍始终做完整 hash 校验。

### 3.2 共享 fd / mmap

daemon 编译成功后把 blob 写入一个共享 fd：

* **Linux**：优先 `memfd_create("tj-module-artifact", MFD_CLOEXEC)`（通过
  `SYS_memfd_create`，兼容 x86_64 与 arm64）；
* **macOS / 其他 POSIX**：在 `$TMPDIR`（回退 `/tmp`）`mkstemp` 后立即 `unlink`，
  保持匿名 inode；
* 统一 `ftruncate` + `pwrite` 写入，随后 `lseek(fd, 0)`。

daemon 保留 fd 用于 LRU 条目；响应时通过 Unix socket `SCM_RIGHTS` 把 fd 复制给
客户端。客户端 `fstat` 校验大小后 `mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0)`
并立即关闭 fd；页面由内核在 daemon/client 以及同一 fd 映射之间共享，读到的是
只读页（不会复制一份 `Program` 字符串/常量表）。随后客户端独立校验：

1. artifact 总大小与 daemon 响应一致；
2. `tj_module_artifact_hash(map, size)`（严格模式）与响应中的 hash 一致；
3. artifact header 校验（magic/version/header_size/total_size/hash/对齐/range）；
4. 所有依赖文件重新 `stat`，`dev/ino/size/mtime/ctime` 与依赖记录完全一致；
5. 失败时重试一次 GET；仍失败则返回错误，CLI 回退本地读取和编译。

### 3.3 Daemon 协议

Unix domain socket，协议版本 `TJ_CACHE_PROTO_VERSION = 1`：

```text
Request (24 B header + path + cwd + tj_path):
  u32 magic = 0x544A4351 ("TJCQ")
  u32 version
  u32 op                 1 = GET, 2 = STATS, 3 = JIT_GET, 4 = JIT_PUT
  u32 path_len
  u32 cwd_len
  u32 tj_path_len

Response (40 B header + optional payload + optional error string):
  u32 magic = 0x544A4352 ("TJCR")
  u32 version
  u32 status             0 = ok, 1 = error, 2 = miss (JIT_GET),
                         3 = skipped (admission), 4 = wait (singleflight /
                         daemon compile jobs busy or pending)
  u32 flags              artifact version / protocol info
  u64 artifact_size
  u64 artifact_hash
  u32 payload_len        STATS 时为 128 B；GET/JIT_GET 时为 0
  u32 err_len
  [fd via SCM_RIGHTS when GET status=0]
```

请求长度限制：path ≤ 1 MiB，cwd ≤ 64 KiB，tj_path ≤ 1 MiB，三者之和 ≤ 4 MiB；
请求字符串必须完整 NUL 结尾且不含内嵌 NUL。`GET` 请求的 path 必须是绝对路径
（客户端会把相对路径按传入 cwd 规范化）。daemon 对每个 accepted client 设置
5 秒 `SO_RCVTIMEO/SO_SNDTIMEO`。daemon 是单线程 `poll` 多路复用器：listen fd
和所有活跃客户端 fd 同时监听，每个就绪连接一次处理一个请求并保留连接供持久
客户端复用；不会因为第一个客户端保持连接而阻塞其他客户端。请求头/路径解析使用
daemon 复用的 `CacheRequestArena`，避免每个 IPC 请求 3 次 malloc/free。

`JIT_GET` 把 path 字段用作 canonical cache key（ASCII，最长 255 字节）；命中返回
`status=0`、blob 长度/hash 和共享 fd，未命中返回 `status=2`（不是错误）。并发
miss 使用 singleflight：首个请求登记 pending key 并得到 `MISS`，其他同 key 请求
在首个客户端 `JIT_PUT` 前得到 `WAIT`（客户端每 1 ms 重试，超时后本地编译），
首个 PUT/命中后立即清除 pending；pending 表为固定 256 槽（约 4 KiB），对
crashed client/拒绝 admission 自动 1 秒过期。
`JIT_PUT` 在正常 24 B 请求头 + path 字符串之后，额外发送：

```text
u32 blob_len (little-endian)
u8  blob[blob_len]   # 完整 TjJitCodeBlob + code + relocations
```

blob 最大 16 MiB。daemon 读取后先校验 blob 自洽性、hash、section/relocation
边界，并用 header 重建 canonical key 与请求 path 比较，防止把合法 blob 写到错误
的 key 下；通过后写入匿名共享 fd 并按 LRU 上限决定是否保留。

`GET` 缓存 key 为 `path + "\n" + cwd + "\n" + tj_path`。miss/失效时 daemon：

* 先查 `--cache-dir` 磁盘 artifact（文件名由 key+`TJ_ARTIFACT_VERSION` hash 决定）：
  `open + mmap` 后验证完整 artifact hash、version、所有依赖 stat；命中则打开
  fd 并插入内存 LRU，随后直接响应客户端（无编译子进程、无编译 CPU）；
* 磁盘 miss 时 fork 一个短生命周期编译子进程，在子进程内 `chdir(cwd)`、
  设置 `TJ_PATH` 并执行 `tj_compile_ex_deps()` + artifact 序列化；子进程关闭
  Phase 1 源/展开缓存（单次编译无需保留重复源码），并调用 allocator
  pressure-relief；大 package 的解析/类型检查/序列化峰值内存不留在 daemon
  父进程；
* 编译子进程把 artifact blob 写入共享 fd，并通过 `SCM_RIGHTS` 发回父进程；
  父进程在 `poll` 中异步等待 result fd，不阻塞 `STATS`/JIT 请求；result 到达后
  解析 artifact deps、插入 LRU，并对所有 waiter 发送同一共享 fd；
* 若请求 key 已有编译 job，后来的 client fd 作为 waiter 合并（singleflight，
  不重复编译）；若不同 key 且 `active_compiles >= --cache-compile-jobs`，
  daemon 立刻返回 `status=4 (WAIT)`，客户端 1 ms 重试（默认上限 5000 次）；
* 编译成功且 `--cache-dir` 启用时，子进程在响应前把 artifact 原子写入磁盘
  （临时文件 + rename，0600；依赖变化后下次加载校验失败会 unlink 并重编译）；
* 若 `size <= max_bytes` 则插入内存 LRU（必要时淘汰最旧条目并累计 `evictions`）；
* 编译超时（60 s）会终止子进程并向 waiter 返回 error，保证 daemon 可恢复。

本机 5000 函数 KMP package 实测（`--cache-socket --check`）：首次冷编译约
0.218 s；停止并重启 daemon 后从 `--cache-dir` 磁盘命中约 **9.4 ms**（约 23×），
client 峰值 RSS 约 **1.47 MiB**（信任本地 daemon 后只触达 header/依赖与运行所需
页，不再把整个 3.5 MB payload 扫入 RSS）。

`STATS` 返回 128 字节（16 个小端 `u64`）：

```text
version, hits, misses, compiles, invalidations,
evictions, bytes, entries, max_bytes,
jit_hits, jit_misses, jit_puts, jit_evictions,
jit_bytes, jit_entries, jit_max_bytes
```

统计语义：

* `hits`：命中的 GET 请求；
* `misses`：未命中（含已失效被删除后重新编译）的 GET 请求；
* `compiles`：成功生成 artifact 的次数；
* `invalidations`：命中条目因依赖 stat 变化被判定失效并删除的次数；
* `evictions`：LRU 因超出 `max_bytes` 淘汰的条目数；
* `bytes` / `entries`：当前驻留 artifact 总字节/条目数。
* `jit_hits` / `jit_misses`：`JIT_GET` 命中/未命中次数；singleflight 的 `WAIT`
  等待重试不计 miss，最终命中计入 `jit_hits`；
* `jit_puts`：成功接受的 `JIT_PUT` 次数；
* `jit_evictions`：JIT blob LRU 因超出 `jit_max_bytes` 淘汰的条目数；
* `jit_bytes` / `jit_entries`：当前驻留 JIT blob 总字节/条目数；
* `jit_max_bytes`：JIT blob 独立 LRU 上限（默认与 `--cache-max-bytes` 相同）。

依赖修改会级联失效：root artifact 的依赖表包含所有传递 import 文件；修改任意
嵌套依赖后，daemon 检测到该文件 stat 变化并删除整个 root artifact 条目，下一次
GET 重新编译；客户端侧的 `tj_module_artifact_deps_fresh()` 也会再次校验全部
依赖，防止过期 artifact 被使用。

### 3.4 安全与权限

* daemon 绑定 socket 后 `chmod(socket, 0600)`，仅当前用户可连接；
* 已存在路径只有在 `S_ISSOCK` 时才 unlink；普通文件/目录会被拒绝，避免误删除；
* daemon 退出（SIGINT/SIGTERM 或正常返回）时 unlink socket；
* 协议校验 magic/version/长度/嵌入 NUL；artifact header、hash、依赖 stat 在
  客户端侧再次校验；
* 默认的 memfd/匿名临时 artifact 不主动落盘；macOS 临时文件在创建后立即 unlink，
  daemon 退出后 inode 由内核回收；启用 `--cache-dir` 时 artifact 原子写入用户指定
  缓存目录（0600 文件，加载时仍校验完整 hash 与依赖 stat）；
* 不要将 daemon socket 放在其他用户可写的共享目录中（0600 只保护 socket 文件
  本身，父目录权限仍应由宿主控制）。

## 4. Scheme C：共享 JIT native code

### 4.1 缓存 key 与失效

JIT blob key 是一个完整的结构体（`TjJitCacheKey`），并序列化为 daemon 使用的
canonical ASCII key：

```text
version:arch:compiler_version:fid:osr_bc:bytecode_len:
static_func_flags:abi_sig:program_hash:feedback_hash
```

其中：

* `arch` 当前为 `TJ_JIT_ARCH_ARM64`；
* `compiler_version` 是 JIT emitter/codegen 版本；
* `abi_sig` 是 `sizeof(VM)`、所有 JIT 使用的 `VM`/`TjFunc`/`TjFuncRuntime`/
  `Program` 字段偏移（含 `VM.func_rt`、`TjFuncRuntime.jit_code/osr_off`）、
  `TjValue` 大小、helper 槽数和 deopt/GC-root ABI 版本的 FNV-1a 64 位 hash；
* `program_hash` 覆盖不可变 `Program`：bytecode、常量描述符、字符串/名字表、keys、
  inline asm、函数静态元数据（排除 `reserved2` 和运行期
  `F_COMPILED/F_COMPILING/F_JIT_DISABLED` 位）、entry/`scalarized_objects`、
  extern/FFI 结构体等；它由 `tj_program_jit_hash()` 统一计算，artifact
  serializer 在编译时预计算并写入 header，客户端首次 JIT 不再全量扫描 Program；
* `feedback_hash` 覆盖该函数 `code_len` 字节的持久化 type feedback（以及是否存在
  反馈表）；反馈变化会得到新 key，不会错误复用旧 specialization；
* `fid` 与 `osr_bc` 区分不同函数以及 OSR entry 与非 OSR entry；`static_func_flags`
  包含 loop/closure/variadic/coroutine 等静态函数属性。

guard 本身编码在机器码内，运行时类型不匹配仍通过原有 `tj_rt_deopt` /
`tj_rt_fast_deopt` 路径回退解释器；key 中的 feedback signature 保证复用的是与
编译时反馈一致的机器码。程序源码变化导致 bytecode/常量/函数元数据变化时
`program_hash` 变化；编译器或 VM 布局变化时 `compiler_version` / `abi_sig` 变化；
因此不需要显式 invalidation 请求，旧条目只会自然成为不可命中的 LRU 垃圾。

### 4.2 Blob 格式与 relocation / deopt / GC root 信息

单个函数的 JIT blob 是只读、地址无关的二进制：

```text
TjJitCodeBlob (128 B, little-endian fields)
  code          aligned 8, native ARM64 instructions
  relocations   aligned 8, nrelocs * 16 B TjJitReloc
```

header 字段：

```text
magic = 0x4A495442 ("JITB")
version / header_size / flags / arch / compiler_version / fid / osr_bc
code_len / code_size / code_off / osr_off
nregs / frame_bytes / save_mask / hoist_kind / hoist_param
deopt_abi / gc_root_abi
reloc_count / reloc_off / total_size / reserved(key flags)
abi_sig / program_hash / feedback_hash / blob_hash
```

`blob_hash` 是跳过自身 8 字节的 FNV-1a 64 位 hash。打开时校验 magic/version/
arch/compiler、所有 section 对齐与越界、metadata 合法范围、OSR 入口范围、
key 全字段一致、relocation kind/offset/helper 槽范围以及整体 hash。

relocation 记录 16 字节：`offset, kind, helper, reserved`。当前支持：

| kind | 含义 | 客户端命中时的动作 |
| --- | --- | --- |
| `TJ_JIT_RELOC_HELPER_TABLE` | 代码在 `offset` 处从 `VM.rt_helpers[helper]` 加载 helper 地址 | 校验 `helper < 23` 且当前 VM table 已初始化；地址由各进程自己的 `VM` 提供 |
| `TJ_JIT_RELOC_COLD_STUB` | 代码从 `VM.cold_stubs[helper]` 加载共享 cold trampoline | 由共享 `STPK` stub pack 安装（缺失时回退按需重建） |
| `TJ_JIT_RELOC_NUMERIC_STUB` | 代码从 `VM.numeric_stubs[op]` 加载数值 fast-path stub | 由共享 `STPK` 安装 |
| `TJ_JIT_RELOC_NUMERIC_NEG/SQRT` | 加载一元数值 stub | 由共享 `STPK` 安装 |

### 4.2.1 共享 stub pack（`STPK`）

首个客户端把 19 个 cold trampoline、全部数字 binop stub、neg/sqrt stub 打包为
`STPK`（magic `STPK`），填进一个特殊 `JITB` blob：key 使用
`fid=UINT32_MAX, osr_bc=-1, code_len=0, program_hash=0, feedback_hash=0`，仍绑定
`arch/compiler_version/abi_sig`。daemon 像普通 JIT blob 一样通过共享 fd 发布；
客户端映射后校验 STPK header/offset/length 范围，`mprotect(PROT_READ|PROT_EXEC)`
并把 `VM.cold_stubs[]/numeric_stubs[]/numeric_neg_stub/numeric_sqrt_stub` 指向该共享
映射。因此多个客户端不再各自生成本地 stub 页，也不再为每个 relocation 重复重建
stub；`jit.shared_bytes` 会把 STPK 映射计入。

### 4.3 位置无关代码（PIC）与 ASLR

所有缓存机器码不含绝对 host 地址：

* runtime helper 地址通过 `LDR X16, [X19, #offsetof(VM,rt_helpers)+slot*8]` 从当前
  进程的 `VM.rt_helpers[]` 间接加载（numeric stub 的 VM 在 `x0`）；不再使用
  literal pool 中的绝对地址；
* cold/numeric stub 通过 `VM.cold_stubs[]` / `VM.numeric_stubs[]` 等相对 `VM*`
  偏移加载；跨函数直接调用从当前 VM 的稀疏 `func_rt_map[callee]` 偏移查
  `func_rt` 池的 `jit_code`（`Program.funcs` 保持只读），自递归/内部 fast entry
  使用函数内相对 `BL/B`；
* `TjFunc`/`Program`/VM 字段偏移属于 ABI，已由 `abi_sig` 绑定；不同 ASLR 地址、
  不同进程的堆/栈/VM 指针均可直接复用同一份机器码；
* header 保留 `nregs`、`frame_bytes`、`save_mask`、`hoist_kind/param`、`osr_off`、
  `deopt_abi`、`gc_root_abi` 和 relocation 依赖，命中时校验并恢复 OSR 入口与
  deopt/GC root 所需状态。

### 4.4 客户端命中与映射

流程：

1. 函数达到 JIT 阈值时用当前 `Program`/feedback 构造 key，发送 `JIT_GET`；
2. miss：本地照常 JIT 编译；若启用 `--cache-socket`，把生成的机器码 + relocs +
   metadata 序列化为 `JITB` blob 并 `JIT_PUT` 到 daemon；
3. hit：client 收到共享 fd，先 `mmap(PROT_READ, MAP_SHARED)`，校验大小、blob
   hash、header/key 全字段和 relocations；再尝试 `mprotect(PROT_READ|PROT_EXEC)`
   使映射成为共享可执行页（Linux/macOS 都不使用 RWX 映射；macOS 直接
   `mmap(PROT_READ|PROT_EXEC, MAP_SHARED)` 会返回 EPERM，因此采用先只读映射、
   校验后 `mprotect` 的方式）；成功后把该映射挂到 `VM.jit_shared_maps`，记录
   `jit_shared_bytes`，主函数运行期侧表 `TjFuncRuntime.jit_code` 指向映射内
   `code_off`；
4. 若平台拒绝文件后备的可执行映射，则从只读共享映射拷贝一份到本地 `JitChunk`
   再执行（仍跳过 ARM64 codegen/JIT 编译 CPU，只是失去跨进程页面共享）；命中
   逻辑与输出语义不变；
5. 命中时校验 relocation 表引用的 helper/stub 槽；共享 STPK 已安装时直接复用，
   否则才按需生成 VM-local stub；随后恢复运行时侧表
   `jit_code/jit_size/osr_off/flags` 并执行；
6. 任何连接/校验/映射错误都只记录一次 `jit_cache_broken` 并回退本地编译，不影响
   程序正确性。

因此多客户端场景下连 cold/numeric stub 也通过共享 STPK 复用；主函数和 stub 的
native code 都通过共享 RX 页复用，避免每进程重复的 JIT code arena 分配和
codegen CPU。

### 4.5 统计口径

* `jit.code_bytes`：本 VM 正在使用的 native 函数代码 + stub 代码总量（含缓存共享
  主函数代码的逻辑大小）；
* `jit.arena_used_bytes` / `jit.mapped_bytes`：本进程本地 `JitChunk` 的已用/映射
  字节；命中时主函数不进入本地 arena，只包含按需重建的 stub；
* `jit.shared_bytes`：通过 `MAP_SHARED` 映射的 JIT blob 总字节（含 header/relocs，
  以及首次发布后映射回来的 `STPK` stub pack）；
* `jit.cache_hits/misses/puts`：当前 VM 的 JIT cache 命中、未命中、成功 put 次数；
* daemon 的 `jit_hits/misses/puts/evictions/bytes/entries/max_bytes` 是全局计数。

`totals.tracked_allocation_bytes` 把私有 JIT 映射和共享 JIT 映射都计入当前进程的
虚拟追踪量；做多进程 RSS/PSS 对比时，共享页应按 OS 的 PSS/first-touch 语义理解，
而不是简单按进程数重复相加。

## 5. 限制与边界

* `ModuleArtifact` 本身仍不包含 JIT 机器码、VM 堆对象、全局变量值或运行时 module
  对象；JIT 机器码由独立的 Scheme C `JITB` blob 缓存；
* artifact-backed `Program` 的 `externs/ffi_structs` 需要少量可写 heap 副本，
  `code/consts/strings/names/keys/asm/funcs/依赖路径` 全部走共享 mmap 只读视图；
  运行期 JIT 元数据只在每 VM 的 `TjFuncRuntime` 侧表；`Program` 统计中的
  capacity 按实际视图大小报告；
* 依赖指纹跟踪的是**已解析的源文件**，不跟踪目录列表、`TJ_PATH` 搜索目录本身或
  FFI 动态库二进制；新增一个更高优先级 package 文件不会使旧路径解析条目失效
  （路径解析缓存会在文件不可读时重新解析），跨 `TJ_PATH`/`cwd` 的 expanded 缓存
  通过环境上下文隔离；
* Phase 1 raw cache 按 stat fingerprint 验证（不重复读取内容计算 hash）；这与
  “timestamp 未更新则直接用缓存”的设计一致；需要内容完整性时由 Phase 2 的
  blob hash 校验覆盖；
* daemon 是单线程 `poll` 事件循环，异步编译不阻塞 `STATS`/JIT 请求；默认
  `--cache-compile-jobs 1` 保持内存峰值最低，增大并发会线性增加编译子进程
  peak RSS，应按主机内存预算设置；
* 默认快速客户端校验信任同用户 0600 socket 的 daemon（校验 header/ranges/
  deps hash，不再重扫所有 payload 字节）；需要端到端字节完整性时使用
  `--cache-verify`；磁盘 cache 载入和 `--artifact`/公开 open API 始终完整校验；
* `--cache-dir` 只持久化 `ModuleArtifact`（不持久化 JIT native code）；磁盘
  缓存文件按内容/请求 key hash 命名，不会在同一目录自动跨版本清理旧文件；
* `--artifact` 运行的是已序列化 bytecode，默认不再 stat 原依赖源文件（适合
  分发/预编译）；需要源依赖校验时使用 daemon/`--cache-socket` 路径；
* artifact 版本/magic/layout 变更需提升 `TJ_ARTIFACT_VERSION`；当前不提供
  跨架构/跨字节序 artifact 兼容保证。
* JIT blob 只适用于同一架构/同一编译器版本/同一 ABI 的 ARM64 进程；`JITB` header
  为小端字段布局，跨架构/跨字节序不兼容；
* 当前按函数（`fid` + `osr_bc`）缓存，不同 feedback signature 会生成不同条目；
  cold/numeric stub 打包为单个 `STPK` 特殊 blob 共享；若平台拒绝共享可执行映射，
  仍自动退回本地映射；
* macOS 通过 `mmap(PROT_READ)+mprotect(PROT_READ|PROT_EXEC)` 实现共享执行页；若
  平台策略拒绝，自动退化为本地只读 blob 拷贝执行；JIT blob 不持久化到磁盘；
* 共享可执行页要求 daemon 与客户端属于同一用户且遵守同一 ABI；daemon socket
  仍应放在受保护目录中。

## 6. 测试与验证

单元测试 `tests/test_module_cache.c` 覆盖：

* Phase 1 raw read 命中/stat 变化失效、dynamic import 展开命中、路径解析命中、
  嵌套依赖修改导致 `graph_hash` 变化、`TJ_PATH` 上下文隔离、LRU eviction；
* `ModuleArtifact` 序列化/打开字段逐项对比、只读 mmap 所有权、错误 version/hash
  拒绝、依赖修改后 `deps_fresh` 返回 false、`TjFunc` 紧凑 24 B 布局；
* 子进程启动 cache daemon，客户端按传入 `cwd` 解析相对路径、二次 fetch 命中、
  修改嵌套依赖后 daemon 级联失效重新编译并统计。
* `JITB` blob 构建/校验/header 字段/代码字节/hash 一致性、坏 key/坏 magic/代码
  tamper/越界 relocation 拒绝；
* daemon JIT_GET/JIT_PUT：miss→put→hit、共享 fd mmap 按字节校验、损坏 blob 拒绝、
  JIT 独立 LRU 淘汰与 `jit_*` 统计。

集成测试（`tests/run.sh`）额外覆盖：

* `--no-module-cache` / `--json` 的 `module_cache` 指标字段；
* daemon socket `0600`、版本/初始指标、miss → hit 指标、`--cache-socket` 回退本地编译；
* artifact-backed JIT（`18_jit_numeric_all`）、ASM（`21_asm`）、FFI（`ffi.tj`）
  正确执行；同一 daemon 上第二次运行从 JIT code cache 命中（`shared_bytes > 0`、
  `cache_hits > 0`、本地 `arena_used_bytes` 下降）且输出与解释器一致；
* 首次运行发布共享 `STPK` stub pack 并映射回来，第二次运行复用共享函数 blob 与
  stub pack；本地 `arena_used_bytes` 降为 0，共享字节增加；
* 持久 JIT 连接保持打开时，第二个连接仍可并发查询 `STATS`；同一不可缓存 key
  的并发 `JIT_GET` 首次返回 `MISS`、第二次返回 `WAIT`（singleflight）；
* `jit_cache_work.tj` 在 cache daemon 下首次 miss/put、第二次命中共享映射，并覆盖
  循环 OSR/数值 add/float 调用路径；daemon `jit_hits/jit_misses/jit_puts/jit_bytes`
  指标被断言；
* root → lib → nested helper 依赖级联失效、`TJ_PATH` 切换不串缓存；
* 两个 artifact 的 LRU 淘汰与重新 miss/compile 指标；
* Zygote 父进程预加载后 `module_cache.entries/raw_misses` 非零，子进程任务正常执行。
* 阶段 A/B 新增：`--compile-artifact`/`--artifact` 执行与损坏拒绝、`--cache-dir`
  重启磁盘命中（`compiles=0/misses=0`）与依赖变化失效、`--cache-verify` 严格校验、
  异步编译期间 `STATS` 不阻塞（<0.5 s）、同 key waiter 合并与
  `--cache-compile-jobs 1` 下 `WAIT`/重试；
* 端到端 KMP shared-cache benchmark（`make kmp` / `bench/KMP.md`）：100 个并发
  `--cache-socket` worker 通过同一个 daemon 共享 4,768 B KMP artifact
  （`misses=1, compiles=1, hits=99, entries=1`），并与 C/Rust/Go/Python/Bun/Node/
  Lua/LuaJIT 的 100 个独立 CLI 进程比较 CPU 与内存。
* KMP-500 package benchmark（`make kmp500` / `bench/KMP500.md`）：每个 package
  含 500 个不同名字的 KMP 函数，100 个并发 runtime 全部加载；TinyJIT 共享一个
  369,216 B artifact（`misses=1, hits=99, compiles=1`），每个 runtime 仅 JIT
  编译 6/503 个函数，相对 standalone 降低约 70% sum/median RSS 与 30% CPU。
* KMP-5000 package benchmark（`make kmp5000` / `bench/KMP5000.md`）：每个 package
  含 5000 个不同名字的 KMP 函数，30 个并发 runtime 全部加载并合计执行
  5000/5000 个函数；LuaJIT/Python/Lua 不使用预编译 bytecode，C/Rust/Go 计入编译
  时间/内存；TinyJIT 共享一个 3,686,336 B artifact
  （`misses=1, hits=29, compiles=1`），每 runtime 只 JIT 167/5003 个函数，
  相对 standalone CPU -78.4%、30-run sum RSS -85.2%、median RSS -88.4%。
* KMP-5000 whole-flow benchmark（`make kmp5000-flow` / `bench/KMP5000_FLOW.md`）：
  30 个 client 用不同输入参数调用同一个 `kmp_000`（各自 166/167 次、合计
  5000 次调用，仍加载完整 5000 函数 package）；最新 Phase A/B 优化后 Scheme C
  共享 JIT code cache 命中 `jit_hits=87, jit_misses=4, jit_puts=4, jit_entries=4,
  jit_bytes=50,504`（无 eviction），artifact 3,511,280 B、daemon 单次编译
  `misses=1/hits=29/compiles=1`，TinyJIT shared cache flow wall 0.338 s、
  CPU_tot 0.955 s、最大并发内存峰值 97.9 MB、平均并发 62.8 MB、
  进程总 RSS 123.4 MB；raw_ptr 预分配变体 wall 0.308 s、CPU 1.012 s、
  peakMem 100.4 MB、`jit_hits=87/misses=4/jit_bytes=43,208`。
  其余语言对照与完整数据见 [bench/KMP5000_FLOW.md](../bench/KMP5000_FLOW.md)。

运行方式：

```sh
make clean && make -j4
make test

# UBSan 全量验证
make clean && make -j4 \
  CFLAGS='-std=c11 -O1 -g -Wall -Wextra -Werror -pthread -fsanitize=undefined -fno-sanitize-recover=undefined' \
  LDFLAGS='-fsanitize=undefined'
make tests/test_module_cache \
  CFLAGS='-std=c11 -O1 -g -Wall -Wextra -Werror -pthread -fsanitize=undefined -fno-sanitize-recover=undefined' \
  LDFLAGS='-fsanitize=undefined'
./tests/run.sh
```
