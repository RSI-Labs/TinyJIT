# preview_1：内存优先的高级 JIT / 运行时优化

`preview_1` 是 TinyJIT 的一个实验性重构分支，目标是在**不增加 native frame、不引入大块
持久元数据、不增加堆对象头**的前提下，加入以下能力：

1. 冷路径完全移出热函数体 + 跨函数共享冷路径 stub
2. 持久化 type feedback + guarded loop specialization / deopt + bounds/kind 提升
3. 完整 SSA IR + 线性扫描寄存器分配（临时 IR，编译后释放）
4. escape analysis / 标量替换（AST 级，零堆槽复用）
5. 年轻代（copying nursery）GC + 自适应大堆策略
6. 非 GC 裸内存 `raw_ptr<T>` / `raw_slice<T>`（别名 `raw_memory_ptr<T>` /
   `raw_memory_slice<T>`），wrapper 仅 4 cells、底层 `calloc` 内存不进 GC 堆；
   raw type feedback / 循环特化、入口 wrapper 解码提升和 `(p + off)[idx]` 融合
7. 两级模块缓存：Phase 1 进程内/Zygote 父进程 stat-validated 源文件/展开源码/路径
   解析缓存；Phase 2 独立 cache daemon + 版本化 `ModuleArtifact` + 共享 fd/mmap +
   依赖图级联失效 + LRU/权限/指标；以及 Scheme C 共享 JIT native code cache
   （PIC 机器码 + relocation/deopt/GC-root 元数据 + 共享可执行 mmap）；详见
   [docs/MODULE_CACHE.md](MODULE_CACHE.md)

## 1. 冷路径分离与共享 stub

热代码只保留 fast path。每个可能失败的检查（数组/typed array kind、元素 kind、索引
bounds、对象 shape、数值 tag/overflow、栈扩容、helper 调用等）现在只生成一条到
`b.cond`/`cbnz` 的短分支；失败路径统一生成到函数 epilogue（以及 OSR 入口）之后的
**cold section**，通过 `fixup_bc` 跳回下一条字节码。

共享 stub 位于 VM 中：

```c
void *cold_stubs[TJ_COLD_STUB_COUNT];
```

它们在首次需要时惰性生成，所有 JIT 函数共享：

* `tj_rt_getidx/setidx/getprop/setprop/binop/neg/builtin/call/...` 的 C helper 调用；
* `TJ_COLD_CALL_INDIRECT`：保存/恢复 `x9..x15`，以 `x17` 为目标调用数值 stub；
* 调用返回后重新从 `vm->stack + x21` 计算 `x20`，避免 C helper 触发值栈扩容或 GC
  后使用失效指针；
* 冷路径统一把 `x9..x15` 中仍然活跃的分配寄存器写回对应 VM 槽（GC 根同步），
  helper 返回后再从槽中重载；热路径不做这些保存/恢复。

因此热函数体不包含任何慢路径指令，冷 stub 是真正跨函数共享的代码。

## 2. 持久化 type feedback + guarded loop specialization / deopt

### 2.1 一级反馈表

`VM->func_feedback` 是一个按需分配的 `nfuncs` 指针表；单个函数只有达到 warmup
阈值（`max(1, jit_threshold/2)`）后才分配 `code_len` 字节的反馈表。默认阈值 64 时，
冷循环（例如 10 次迭代）保持 **0 B feedback、0 B JIT**。每个字节码 site 只占 1 字节：

```text
0x00 unknown
0x01 int29
0x02 small-int
0x03 heap numeric
0x04 HJ_ARRAY
0x10 | TjNumKind   typed array + element kind
0x20 | field_count object shape (<=15 fields)
0x30 other
0x50 | TjNumKind   raw_ptr + element kind
0x60 | TjNumKind   raw_slice + element kind
0xFE polymorphic
```

解释器在 `GETIDX/SETIDX/PROP/BINOP` 热点执行时更新反馈；反馈在函数整个 VM 生命周期
持久存在，可被 OSR/后续编译复用，VM 销毁时释放。报告中的 `feedback_bytes` /
`feedback_funcs` 记录了这部分内存。

`raw_ptr` / `raw_slice` 的 wrapper 复用 `HJ_TYPED_ARRAY` header 但使用
`0x200/0x300 + TjNumKind` raw marker；反馈分类分别记录为 `0x50 | kind` /
`0x60 | kind`（`TJ_FB_RAW_PTR_BASE` / `TJ_FB_RAW_SLICE_BASE`），`OP_ADD/SUB` 的
raw_ptr 指针算术反馈也记录为 `0x50 | kind`。这些反馈进入 guarded loop
specialization 与函数入口 hoist，而不是落入 `TJ_FB_OTHER`。

### 2.2 Guarded loop specialization

JIT 编译前扫描 bytecode CFG，选择**最外层**符合以下条件的循环：

* 范围内只含可安全特化的 opcode（常量/MOV/整数运算/分支/GETIDX/SETIDX）；
* 每个 `GETIDX/SETIDX` site 有明确反馈：`HJ_ARRAY`、`i8/i16/i32/u8/u16/u32/f32`
  typed array（2-cell 数值支持内联分配），或 raw_ptr/raw_slice +
  `int/i8/i16/u8/u16/i32/u32/f32` 元素；
* 数组寄存器可以回溯到一个循环内**不被写入**的 invariant root（允许 MOV 拷贝链）；
* 最多 4 个不同 root 数组：前两个的 base/len 使用 `x13/w14`、`x15/w16`；
  第三个 root 的 base 使用 `x17`（若需要 length 则写入函数帧尾部的 16 B spill
  区），第四个 root 的 base/len 都写入该 spill 区；
* 没有外部跳转进入循环体中部。

在循环头生成一次性 guard：

* 校验 heap tag、array kind / typed elem kind / raw marker + elem kind、非空地址；
* 将 base data pointer（raw 为 64-bit 裸地址）提升到 `x13/x15`，length 提升到
  `w14/w16`；第三个 root 的 base 提升到 `x17`（length 在需要时写 spill 区），
  第四个 root 的 base/len 写入循环函数帧尾部的 16 B spill 区；
* guard 失败直接进入 cold deopt 块。

循环体中的 `GETIDX/SETIDX` 变成带 bounds check 的直接 load/store；循环回边直接跳到
guard 之后的 body 入口，不再重复 guard。`nsieve` 的 `flags[j]=1` 内层循环和
`flags[i]==0` 外层循环都被同一个最外层特化覆盖。比较指令还带有 small-u8 vs int29
的快速路径。raw 元素为 `i32/u32/f32` 时，读取在特化循环体内直接复用
`small_free2` 或 young bump 分配 2-cell 数值对象，不再每次进出 cold helper。

### 2.3 Deopt

每个可能失败的 guard 都指向共享冷 deopt 块：`tj_rt_deopt(vm, fid, pc_rel, frame_base)`
在当前 JIT 帧的 VM 槽上直接以 `interp_exec_at()` 从对应字节码 PC 继续执行，返回结果
后由 JIT epilogue 返回。因为 translator 始终把每个字节码结果写入 canonical VM slot，
deopt 点无需额外寄存器/栈映射。测试 `39_loop_specialization.tj` 同时覆盖：

* 循环头 guard 失败（typed array → normal array）；
* 循环体内部 SETIDX guard 失败（float 值写入 u8，需要解释器做转换）。

## 3. 完整 SSA IR + 寄存器分配

新增 `src/ir.h` / `src/ir.c`：

* 从 bytecode 构建 CFG/basic blocks；计算可达性、迭代支配集、idom、dominator tree、
  dominance frontier；
* 进行完整 SSA 构造：每个 bytecode 变量在 join block 插入 phi，按 dominator tree
  DFS 重命名 def/use 并填充 phi incoming；
* 每个编译后的 JIT 函数都经过 IR 构建（`jit_ir_funcs` / `jit_ir_values` 统计）；
  `--dump-ir` 可打印 SSA IR 及寄存器分配事件；
* IR 是**编译期临时内存**，安装代码后立即释放，不在运行时保留任何 IR 结构。

寄存器分配为 memory-first 设计：

* 物理寄存器优先使用 caller-saved `w9..w15`（7 个）；跨 `OP_CALL` 且源使用次数
  >= 8 的区间使用 callee-saved `x25..x28`（4 个），按实际使用在 prologue/epilogue
  保存/恢复，native frame 从固定 32 B 变为按需扩展；
* spill slot 不新增栈空间，直接复用函数已有的 4 B VM frame slot（也是 GC 已知根）；
* 逐 basic block 计算 SSA value 的活跃区间，按 start 排序做线性扫描分配；区间冲突
  或压力溢出时保留在 canonical VM slot；
* 直接/间接 `OP_CALL` 前后对活跃 IR 寄存器执行 spill/reload（caller 只能在槽中
  保证 GC 可见性和跨 C helper 安全）；ARRAY/OBJ/CLOSURE/ASM/CALLV/CALLVA/GETCAP/
  SETCAP/GETGLOBAL/SETGLOBAL 以及 loop specialization 区域仍是 barrier；
* identity（`return x`）与常量（`return const`）叶子函数在调用点直接内联，不建
  VM/native frame；普通自递归/静态直接调用仍建立 4 B VM callee frame，但用成对
  `STP W` 填 nil，把 nil-fill 指令数减半；满足条件的简单 raw 自递归函数进一步走
  **native fast recursive entry**（见 5.2），递归调用完全不经 VM frame；
* 已禁用一个静态“跳过 nil-fill”分析：未初始化的 callee 槽 `< vm->sp` 仍会被 GC
  当作根，可能保留 stale heap 引用；现在只在确定每次调用都写满全部槽且不触发 GC
  时才可能安全，当前保持保守 nil-fill；
* 所有 `x9..x15` 在 cold helper 调用前由冷块写回 home slot，返回后重载（GC 可移动
  堆对象，寄存器中的 heap ref 必须让 GC 可见并更新）；
* 失败于 IR 构建时安全回退到纯 slot 路径。

## 4. Escape analysis / 标量替换

在 AST 阶段新增保守的 escape analysis + scalar replacement pass：

* 只处理 `let p = {k0:v0, k1:v1, ...};`（无 spread、无类型标注、非空字段）；
* 要求 `p` 在整个函数（包含嵌套 lambda）中**没有重名声明/遮蔽**，且 lambda 中不
  捕获 `p`；
* `p` 的每一次使用只能是：
  * `p.k` 读取（k 必须在对象形状里）；
  * `p.k = expr` 赋值目标；
* 任何 bare `p`、`let t = p`、作为参数/返回值/数组元素、`p[k]`、缺失字段访问、
  `p` 作为方法 callee、重新绑定 `p`、`typeof p` 等都会放弃替换；
* 替换后每个字段变成独立局部标量，字段初始化表达式保持原有求值顺序；
* 因为只用普通 4 B 局部槽保存字段，**不分配任何堆对象**，解释器和 JIT 都受益，
  GC 扫描也自动覆盖这些槽。

`tests/cases/40_scalar_replacement.tj` 验证局部对象被消除，而逃逸/别名对象仍走堆。
测试 38 中 `obj_bench` 的 4 个局部对象也被完全标量替换。

## 5. 年轻代 GC + 自适应大堆策略

年轻代位于 packed heap 顶部的连续区域 `[gc_young_start, heap_used)`：

* 默认 nursery 预算 **8192 cells = 32 KiB**，仅在需要时随堆容量存在，不映射额外
  semispace；
* minor GC：
  1. 只标记 young 区域中从 roots（VM stack/const/globals/fibers/thrown，以及 async
     scheduler 的 ready/wait fiber、wait targets 和 fiber 的 error/uncaught 值）以及 old
     对象字段可达的对象；
  2. 原地向下压缩存活 young 对象（`dst <= src` 的 `memmove`）；
  3. 改写 roots、old 对象字段和 young 对象字段中的引用；
* **不使用完整 forwarding table**：每 >=64 old cells 记录一个 `(old_off,new_off)`
  检查点，重定位时从最近检查点顺序扫描（最多跨 64 cells）。32 KiB nursery 下检查点
  上限约 1.1 KB，GC 辅助内存峰值约 1.4 KB；
* 存活 young 超过 nursery 一半或连续 8 次 minor 后，触发一次 full sweep 完成晋升
  并回收 old 代；`heap_sweep_gc` 会把全部存活对象视为 old，并重置 young 起点；
* 分配优先复用 old free list（包括新增的 **4-cell small_free4** 快速列表，2 字段
  对象 JIT 热路径直接从 `small_free4` pop，避免绕开 free list 导致堆增长）；
  只有 free list 空时才 bump 到 young 区；
* **自适应策略**：当 old 区已经远大于 nursery（> 16 × nursery）时，扫描 old 区的
  成本超过 minor 收益，此时 nursery 使用剩余 heap capacity 作为 bump 区，由 full
  sweep 负责回收；这样 binarytrees/nsieve 等大堆程序保持原有内存上界和速度，而小堆
  程序（GC stress、短生命周期对象）持续执行真正的 minor collection。

`--gc-end`/`tj_vm_collect()` 仍执行完整 sweep；JSON 的 `heap.gc_minor_count`
报告 minor 次数，`gc_aux_peak_bytes` 包含检查点表/工作栈峰值。

### 5.1 Raw memory 与 GC/JIT 边界

`raw_alloc<T>(n)` 的底层缓冲区由宿主 `calloc` 分配，不在 packed heap 内：

* `raw_ptr<T>` / `raw_slice<T>` wrapper 固定 4 cells = 16 B：header +
  `HJ_RAW_PTR_MARK(0x200)/HJ_RAW_SLICE_MARK(0x300) + TjNumKind` + 64-bit 地址；
* `object_word_count` 遇到 raw marker 直接按 4 cells 跳过，GC 不扫描地址字段；
  年轻代/压缩搬迁只移动 wrapper 并更新引用，不改变底层 malloc 地址；
* 没有额外 per-allocation GC 头或 handle 表；GC 不自动释放底层内存，
  `raw_free_memory` 必须由调用者手动调用且保证不重复释放/不使用悬空别名；
* raw wrapper 是固定 4 cells，GC sweep 回收后进入 exact-size `small_free4` 池，
  再次分配直接复用且跳过已经会被完整覆盖的 zero-fill；`(p + off)[idx]` 等临时
  wrapper 在 JIT 中由 raw fuse 消除，避免进入堆分配路径；
* `raw_slice` 的长度存在 header count 中，`len()` 内联与运行期一致；`raw_ptr` 的
  count 恒为 0，JIT 内联 `len()` 遇到 raw_ptr marker 会转到 helper 报相同的
  `len() is not defined for raw_ptr` 错误；
* raw 的 `GETIDX/SETIDX` 在 JIT 中有专用内联 fast path：识别 `0x200/0x300 + kind`
  marker，支持 `int/i8/i16/u8/u16/i32/u32/f32` 八种内联元素类型；快速路径直接检查
  非空地址、`raw_slice` bounds（`raw_ptr` 跳过 bounds）、非负 tag-0 int 索引，重构
  64-bit 地址后按宽度 load/store（int 做 29-bit 掩码、i8/i16 符号扩展回 tag 3
  small-int、u8/u16 零扩展）；`i32/u32/f32` 读取时内联复用 `small_free2` 或 young
  bump 分配 2-cell 数值对象，写入时直接解包匹配的 int/HJ_I32/HJ_U32/HJ_F32 值；
  宽索引/负索引、`i64/u64/f64` 元素、写值类型不匹配和所有错误边回退
  `tj_rt_getidx`/`tj_rt_setidx` cold helper。`p +/- int`、`p == q` 仍走 cold helper。

### 5.2 Raw JIT specialization 与调用约定

* **Raw type feedback**：`feedback_container_byte` 识别 raw_ptr/raw_slice 并记录
  `0x50|kind` / `0x60|kind`，`OP_ADD/SUB` 的 raw_ptr 指针算术反馈为 `0x50|kind`。
* **Guarded loop specialization**：循环头 guard 校验 raw marker、kind、非空地址和
  slice 长度，把 64-bit base 提升到 `x13/x15`、length 提升到 `w14/w16`；
  第三个 raw_ptr root 的 base 提升到 `x17`，超出寄存器预算的 base/len 落到
  当前函数帧尾部的 16 B spill 区，支持最多四根 raw/typed-array 循环；
  循环体内 raw `GETIDX/SETIDX` 直接进行 `base + idx * scale` 访问，guard 失败走
  cold deopt；`i32/u32/f32` 同样走内联 2-cell 分配。
* **函数入口 raw wrapper 解码提升**：对参数未被重写、经 MOV must-alias 追踪后
  所有 raw 反馈一致的函数参数，入口一次性解码 base 到 `x22`、slice length 到
  `w23`、valid 到 `w24`；函数体内 raw 访问复用它，guard 失败时 `w24=0` 自动走普通
  cold helper。只有函数内所有调用都是直接 self 递归时才允许 hoist（任何非 self
  调用/间接调用都可能经别名调用 `raw_free_memory` 清空 wrapper，必须回退到逐次
  wrapper 检查）；`x22..x24` 仅在需要时保存/恢复（每项 8 B），普通函数 native
  frame 仍是 32 B。
* **`(p + off)[idx]` 融合**：`analyze_raw_fuse` 匹配 `OP_ADD tmp, raw_ptr, off` 后
  单次使用的 `GETIDX/SETIDX ..., tmp, idx`（要求 `tmp` 在访问后死亡且第二个指令不是
  分支目标），在 native frame 中增加 24 B scratch（`base/off/kind/valid`）代替每次
  调用 `heap_make_raw_ptr` 构造临时 wrapper；访问直接计算
  `base + (off + idx) * scale`。cold 回退路径用原始 `base + off * elem_size` 重建
  临时语义再应用 `idx`，保证错误类型/越界/宽索引/分配失败与解释器完全一致。
  raw_slice 不支持 `p + int`，因此融合只接受 raw_ptr marker。
* **调用约定**：跨 `OP_CALL` 且使用次数 >= 8 的 IR 区间分配到 callee-saved
  `x25..x28` 并在每次直接调用前后 spill/reload 活跃寄存器；identity/常量叶子函数
  在调用点直接内联；VM frame nil-fill 用成对 `STP W` 写两个槽（禁用不安全的
  skip-nilfill 以保持 GC 根安全）。
* **Native fast recursive entry**：对仅做前向分支、仅直接 self 递归、raw 参数
  未被重写且所有 raw 站点均已 hoist 的简单函数（element kind 为非堆
  `int/i8/i16/u8/u16`），生成独立 fast native variant：
  - normal-ABI boundary thunk（64 B frame）一次解码 raw wrapper、校验其他标量参数
    非 heap、压入一个 wrapper VM root slot（容量不足时调用
    `tj_rt_fast_push_root` 扩容），再以寄存器参数调用内部入口；
  - 内部入口 ABI：`w0..w3 = args`，`x22/w23/w24 = raw base/len/valid`，
    `w25 = root slot`，`x20 = native slot 数组`；每层 native frame 仅
    `16 + align16(nregs * 4)` B（binarytrees 为 80 B），不再建立 VM callee frame，
    self-call 直接 `BL` 内部入口并用 `w0..w3` 传参；
  - 任何 cold/错误/类型不匹配边调用 `tj_rt_fast_deopt`：把 native 槽物化为
    `vm->stack[root .. root+nregs)` 帧，将 heap-tag 槽（只可能是 raw wrapper 副本）
    刷新为 root slot 中的最新 wrapper，然后从当前 bytecode PC 继续解释执行；返回时
    恢复完整 ABI（boundary 对 `x19/x22/x23/x24/x25` 做 64-bit 保存/恢复）；
  - fast_qualify 用前向 may-alias 数据流验证 wrapper 值只用于 MOV、hoisted
    GETIDX/SETIDX 和 self-call arg0，其他用途/非 self 调用/循环一律回退通用 JIT；
  - 该模式让 binarytrees raw 输入 15/18 分别达到 150 ms / 1570 ms，超过同机
    C++（180 / 1910 ms）与 Rust（170 / 1750 ms），同时输入 18 RSS 低约 40%。

## 6. 新增统计与诊断

`--json` 新增字段：

* `program.scalarized_objects`
* `jit.feedback_bytes` / `jit.feedback_funcs`
* `jit.loop_specs` / `jit.deopts`
* `jit.ir_funcs` / `jit.ir_values`
* `jit.fast_funcs`（生成 native fast recursive entry 的函数数）
* `jit.shared_bytes` / `jit.cache_hits` / `jit.cache_misses` / `jit.cache_puts`
  （Scheme C 共享 JIT code 映射与缓存指标）
* `heap.gc_minor_count`
* `module_cache`：Phase 1 的 `enabled/hits/misses/raw_hits/raw_misses/
  expanded_hits/path_hits/evictions/entries/bytes/max_bytes`

`total tracked_allocation_bytes` 已把 feedback 表计入统计。`--dump-ir` 打印每个被
JIT 编译函数的 SSA basic blocks、phi、指令和寄存器分配事件。

## 7. 模块缓存（Phase 1 / Phase 2）

* **Phase 1（`src/imports.c`）**：以 `(canonical_path, dev, ino, size, mtime_ns,
  ctime_ns)` 为 key 缓存 raw source、上下文无关的展开源码与依赖图，并缓存路径解析；
  expanded/path 缓存额外带 `cwd + TJ_PATH` 上下文，保证 daemon 跨请求/跨 `TJ_PATH`
  不串结果。`--no-module-cache` 可关闭；默认 16 MiB LRU。Zygote `--zygote` 预加载
  编译顶层程序时填充父进程缓存，fork 子进程 COW 共享。
* **Phase 2（`src/module_cache.c`）**：`ModuleArtifact` v4（magic `TJMA`，header 216 B，
  FNV-1a 64 blob hash，section 8 字节对齐）序列化 `Program` 的 bytecode/常量/字符串/
  名字/keys/asm/func 元数据/extern/FFI 结构体/依赖路径；依赖记录含 stat 与内容 hash，
  header 保存依赖图 `graph_hash` 和预计算的 `jit_program_hash`。独立 `--cache-daemon`
  维护内存 artifact LRU
  （默认 64 MiB），通过 Unix socket 协议 v1 + `SCM_RIGHTS` 传递共享 fd（Linux
  `memfd_create`，macOS 匿名 unlink 临时文件）；客户端校验 size/blob hash/header/
  依赖 stat 后 `mmap(PROT_READ, MAP_SHARED)` 打开只读 `Program` 视图。函数元数据
  `TjFunc` 压缩为 24 B 且整个 `funcs` 数组直接指向只读 mmap；运行期热度、JIT
  入口、OSR 偏移和禁用标志放入每 VM 的稀疏运行时侧表（`func_rt_map` 4 B/函数 +
  仅热函数的 `TjFuncRuntime` 池），feedback 同样使用 4 B/函数映射 + 稀疏 buffer
  数组；不在共享页上写入，也不把另一个进程的地址带入。支持传递依赖
  级联失效、`hit/miss/compiles/invalidations/evictions/bytes/entries/max_bytes` 指标、
  socket `0600` 权限、客户端失败回退本地编译。完整协议与边界见
  [docs/MODULE_CACHE.md](MODULE_CACHE.md)。
* **Scheme C（共享 JIT native code）**：daemon 增加 `JITB` blob cache，key 包含
  architecture/compiler version/ABI signature/program hash/feedback signature/
  `fid`/`osr_bc`；blob 序列化 PIC ARM64 机器码、helper/stub relocation、OSR 入口、
  `nregs/frame_bytes/save_mask/hoist` 和 deopt/GC-root ABI 版本。JIT 代码不再在
  literal pool 里嵌入 helper 绝对地址，而是从 `VM.rt_helpers[]` 间接加载；
  cold/numeric stub 经 `VM` 指针表访问，并打包为 `STPK` 作为特殊 `JITB`
  （`fid=UINT32_MAX`）在 daemon 缓存，由首个客户端发布、其余客户端直接映射共享
  可执行 stub pack。客户端命中后校验 key/blob hash/relocations，
  `mmap(PROT_READ, MAP_SHARED)` 后 `mprotect(PROT_READ|PROT_EXEC)` 直接复用共享
  机器码（平台拒绝时回退本地拷贝执行），并按 relocation 重建本 VM 所需 stub；
  支持 `--cache-stats` 的 `jit_*` 指标与 JIT blob LRU 淘汰。
* **Phase 1/2 运行时优化落地**：
  * OSR 在达到阈值前等待 feedback 完整（最多延后到 64 回边），避免短循环过早
    编译导致 specialization 不完整；调用入口热度仍由 `TjFuncRuntime.hot` 驱动；
  * daemon 在 fork 出的编译子进程里解析/编译/序列化大 package，父进程只保留共享
    fd 和依赖元数据，并在 miss 后调用 `malloc_zone_pressure_relief`/`malloc_trim`；
  * daemon 改为单线程 `poll` 多路复用，持久连接可复用且不会阻塞其他客户端；IPC
    请求字符串使用 daemon 复用的 `CacheRequestArena`（无 per-request malloc/free）；
  * 并发 `JIT_GET` miss 使用 daemon 侧 singleflight（`WAIT` 状态 + 客户端 1 ms
    重试），避免 30 个客户端同时重复编译同一个 JIT blob；
  * KMP-5000 same-function worker 直接静态引用 `K.G0.kmp_000`，移除 5000 次
    `map_set`/`map_get` 绑定与查找；
  * `TjFunc` 24 B 只读元数据 + `TjFuncRuntime` 每 VM 侧表，关闭 JIT 时不分配
    侧表；raw wrapper 复用 `small_free4` 且免 zero-fill；typed array 循环特化
    支持 i32/u32/f32，raw/typed 最多 4 个 root。
  * **阶段 A 完成**：artifact header 预存 `jit_program_hash`；客户端 fetch 路径
    合并为一次 artifact 校验（hash 只算一次，deps/open 复用已验证 header）；
    JIT blob fetch/PUT 去掉重复 `blob_hash` 扫描；默认信任同用户本地 daemon 的
    fd（校验 header/ranges/deps stat，不再强制扫描全部 3.5 MB 字节），
    `--cache-verify` 可恢复完整 hash 校验；`TjFuncRuntime`/feedback 改为稀疏
    映射 + 池化，5000 函数时每 VM 运行时元数据从约 160 KB 降到约 40 KB 级
    （仅热函数额外分配）。
  * **阶段 B 完成**：冷编译 AST 压缩（`Expr` 56→32 B、`Stmt` 48→40 B；parse arena
    从约 50 MB 降到约 33 MB），daemon 的单次编译子进程关闭 Phase 1 源/展开缓存，
    使 5000 函数 package 的 `--check` 峰值 RSS 从 76.5 MiB 降到约 53.7 MiB；
    daemon 改为**异步编译子进程**（`poll` 同时监听 client 与 job result fd），
    同 key 请求合并为 waiter，不同 key 在 `--cache-compile-jobs` 满时返回
    `WAIT` 并由客户端重试；新增 `--cache-dir` 持久化 artifact（原子写、0600、
    依赖 stat 校验/失效），以及 `--compile-artifact OUT` / `--artifact FILE`
    离线预编译与直接执行能力。

## 8. 验证与基准

```sh
cd preview_1
make clean && make -j4
make test
./tj --json --jit-threshold 4 tests/cases/39_loop_specialization.tj >/dev/null
./tj --json --jit-threshold 4 tests/cases/40_scalar_replacement.tj >/dev/null
./tj --dump-ir examples/fib.tj
./tests/test_module_cache
./tj --cache-daemon /tmp/tinyjit-cache.sock &
./tj --cache-socket /tmp/tinyjit-cache.sock tests/imports/main.tj
./tj --cache-stats /tmp/tinyjit-cache.sock
```

回归套件现在为 **58 个正向用例 + 72 个错误用例**，外加 `tests/test_module_cache.c`
缓存单元测试和 `tests/run.sh` 中的 Phase 1/Phase 2 集成测试，并在 `arm64` 上额外断言：

* 冷循环 0 B JIT 映射且 0 B feedback；
* `39_loop_specialization` 真正产生 `loop_specs >= 1`、`deopts >= 1`、
  `ir_funcs >= 1`；
* `40_scalar_replacement` 真正产生 `scalarized_objects >= 2`；
* `49_raw_memory` 覆盖 `raw_ptr<T>`/`raw_slice<T>` 及 `raw_memory_*` 别名、
  `raw_alloc`/`raw_ptr_of`/`raw_slice_of`/`raw_ptr_from_address`/`raw_slice_from_address`/
  `raw_address`/`raw_free_memory`、指针算术与相等比较、slice bounds/null 检查、
  GC 压力下地址稳定、hot JIT 访问和 FFI `ptr` 直传；raw 错误用例覆盖非法元素类型、
  长度错误、`len(raw_ptr)`、非整数索引、错误赋值和 JSON 序列化拒绝；
* `50_raw_jit_fastpath` 覆盖 int/i8/i16/u8/u16 的 JIT 内联 raw 读写、负值符号扩展、
  raw_ptr 负索引与 u64 宽索引回退，以及 JIT 下 raw_slice 越界/raw_ptr null 错误边；
* `51_raw_jit_loop_2cell` 覆盖 raw int/i32/u32/f32 循环特化、2-cell 数值分配和
  `loop_specs >= 1` 断言；
* `52_raw_fused_ptr_arith` 覆盖 `(p + off)[idx]` 融合读写、负偏移+索引、raw_ptr
  与 raw_slice/负索引回退，以及 cold scratch 路径（含堆 bump 满时触发
  `raw_scratch_get/set` 的回归）；
* `53_call_conv_leaf` 覆盖 identity/常量叶子函数内联与跨调用 IR 寄存器分配；
* `54_raw_loop_hoist_fallback` 覆盖 raw_ptr 循环特化、入口 hoist guard 失败回退
  `w24=0` 以及动态 raw kind 变化时的 deopt；
* 错误用例 `raw_hoist_free` 覆盖 raw 参数在函数内被 `raw_free_memory` 释放后再次
  索引必须与解释器一样报 `raw_slice index out of bounds (length 0)`，防止入口
  hoist 缓存跨过 wrapper 失效点（含非 self 调用时自动禁用 hoist）；
* `55_native_fast_recursive` 覆盖 raw_ptr/raw_slice 递归 fast entry、1800 层深递归、
  boundary guard 失败（raw_slice → raw_ptr 调用）回退解释器、`u8` small-int
  比较触发 in-body deopt 后继续执行，以及 raw_ptr/raw_slice 输出与解释器逐字节一致；
* `57_raw_loop_four_roots` 覆盖四个不同 raw root 的 guarded loop specialization
  （含第三个/第四个 root 的 spill 路径），`58_typed_loop_i32_u32_f32` 覆盖
  i32/u32/f32 typed-array 循环复制与 2-cell 数值内联分配；
* 错误用例 `fast_native_slice_bounds` 覆盖 fast recursive 深帧中的 raw_slice 越界：
  JIT fast 路径 deopt 物化 VM 帧后由解释器抛出与纯解释执行一致的
  `raw_slice index out of bounds (length 2)`；
* GC stress 同时触发 major 与 minor GC（`gc_minor_count > 0`）；
* `--dump-ir`、JSON schema、imports、http-server/merkletrees/matrix/nsieve/nbody/lru
  冒烟测试全部通过；
* 模块缓存单测覆盖 raw/expanded/path 缓存命中、stat 失效、`TJ_PATH` 上下文隔离、
  raw cache LRU、artifact 序列化/打开字段对比/坏 version/hash 拒绝、依赖失效、
  daemon 相对 `cwd` fetch、hit/miss 与级联 invalidation；
* 集成测试覆盖 `--no-module-cache`、daemon socket `0600`、版本/指标、artifact-backed
  JIT/ASM/FFI、传递依赖级联失效、`TJ_PATH` 切换、LRU 淘汰与重新编译、Zygote 父进程
  预加载缓存统计和 `--cache-socket` 不可用时自动回退本地编译；并验证共享 JIT code
  cache 首次 miss/put、共享 stub pack、第二次命中 `shared_bytes > 0`、本地 arena
  下降和输出逐字节一致；daemon 对 accepted client 设置 `SO_RCVTIMEO/SO_SNDTIMEO`；
  持久连接期间第二个客户端可并发 STATS/JIT_GET，且同 key 第二次并发 `JIT_GET`
  返回 `WAIT`；单测验证
  `JITB` 构建/校验/坏 key/hash/reloc 拒绝和 JIT LRU；
* 阶段 A/B 集成覆盖：`--compile-artifact`/`--artifact` 预编译执行与损坏 artifact
  拒绝；`--cache-dir` 写入磁盘后在 daemon 重启后直接命中（`hits>=1, misses=0,
  compiles=0`），修改依赖后失效重编译；`--cache-verify` 严格路径；异步编译期间
  `STATS` 在 0.5 s 内响应、同 key 多 client waiter 合并、不同 package 在
  `--cache-compile-jobs 1` 下经 `WAIT`/重试完成；
* `56_kmp_package` 覆盖 `std/kmp` 的字符串/byte_array 入口、prefix table、search/count、
  `search_from` 与空 pattern 边界；`make kmp` 跑 100 个并发 KMP job 的 shared cache
  与 C/Rust/Go/Python/Bun/Node/Lua/LuaJIT 对比（结果见 `bench/KMP.md`）；
* `make kmp500` 为每个语言生成含 500 个不同名字 KMP 函数的 package，100 个并发
  runtime 加载完整 package 并覆盖全部 500/500 函数，TinyJIT 使用 shared cache +
  lazy JIT（每 runtime 仅 JIT 6/503 函数）；结果见 `bench/KMP500.md`；
* `make kmp5000` 为每个语言生成含 5000 个不同名字 KMP 函数的 package，30 个并发
  runtime 全部加载并通过 exact partition 合计执行 5000/5000 函数；LuaJIT/Python/Lua
  均从源码 runtime 加载（无预编译 bytecode），C/Rust/Go 编译时间与编译器峰值 RSS
  计入 Total；TinyJIT shared cache 把 3.69 MB artifact 共享给 30 个 runtime，每
  runtime 只 JIT 167/5003 个函数；结果见 `bench/KMP5000.md`；
* `make kmp5000-recompile` 为 C/Rust/Go 每个 job 生成不同 script+input 并重新编译
  30 次，8 路并行编译后并发运行 30 个不同 binary；结果见 `bench/KMP5000.md`
  第 6 节；
* `make kmp5000-flow` 跑 30 条并行 compile+run pipeline（C/Rust/Go package
  库构建一次 + 30 个不同 task script 编译/链接/运行），并采样整个流程的
  并发内存最大峰值/平均值、进程总 RSS、CPU total/avg/max 与 wall，
  30 个 client 用不同参数调用同一个 `kmp_000`；Scheme C 复测中 TinyJIT shared
  cache flow wall 0.338 s / CPU_tot 0.955 s / peakMem 97.9 MB /
  avgConcM 62.8 MB / totMem 123.4 MB，`jit_hits=87, jit_misses=4,
  jit_puts=4, jit_entries=4, jit_bytes=50,504`；结果见 `bench/KMP5000_FLOW.md`；
  另测 KMP raw 变体：纯 `raw_slice` 版 shared CPU 2.837 s / peakMem 271.9 MB；
  worker 预分配 prefix buffer + 热循环 `raw_ptr` 优化版 shared wall 0.308 s /
  CPU 1.012 s / peakMem 100.4 MB / `jit_hits=87, jit_misses=4, jit_bytes=43,208`；
* UBSan 构建（`-O1 -fsanitize=undefined -fno-sanitize-recover=undefined`）全部通过。

同机对比（preview_1 vs 仓库父目录原 `tj`，单位秒 / 进程最大 RSS MB）：

| 工作负载 | 原 tj | preview_1 |
|---|---:|---:|
| binarytrees 15 | 0.23 s / 4.94 MB | 0.24 s / 5.08 MB |
| binarytrees 18 | 2.55 s / 23.88 MB | 2.42 s / 24.02 MB |
| nsieve 10 | 0.54 s / 11.52 MB | 0.59 s / 11.62 MB |
| nsieve 12 | 2.40 s / 40.81 MB | 2.58 s / 40.88 MB |
| nbody 1000 | 0.02 s / 1.83 MB | 0.03 s / 2.09 MB |
| merkletrees 10 | 0.01 s / 2.48 MB | 0.02 s / 2.45 MB |
| lru 10 1000 | <0.01 s / 1.80 MB | <0.01 s / 2.00 MB |
| matrix 32 | <0.01 s / 1.83 MB | <0.01 s / 1.92 MB |

堆峰值保持相同或略低（binarytrees 18 的 `peak_used_bytes` 与原版一致），增量内存主要
是每热函数几十到几百字节的 feedback、少量 JIT 冷 stub 代码（共享 16 KiB 映射页内）
和约 1.4 KB GC 辅助数组；`binarytrees 18` 的时间略优，其余在测量波动/约 0–10% 范围
内。所有对象/数组/栈仍然是 4 B 槽和 packed cell，没有额外 header 或 per-object
元数据。

启用 raw_ptr/raw_slice + 本轮 JIT specialization 后，binarytrees raw 版本进一步达到
输入 15 **150 ms / 3.30 MiB**、输入 18 **1570 ms / 10.39 MiB**（GC object 版本为
230 ms / 5.36 MiB 与 2460 ms / 24.28 MiB；同机 C++ 为 180 ms / 3.36 MiB 与
1910 ms / 17.45 MiB，Rust 为 170 ms / 3.62 MiB 与 1750 ms / 17.69 MiB）；完整对比与瓶颈说明见
[bench/BINARYTREES.md](../bench/BINARYTREES.md)。
