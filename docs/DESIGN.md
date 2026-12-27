# TinyJIT 设计说明

## 1. 目标与边界

TinyJIT 同时追求两个通常冲突的目标：

1. 语言有真正的原生 JIT，而不是“字节码解释器里假装编译”。
2. 运行期内存尽可能小，覆盖字节码/常量、值栈、堆对象、VM 控制结构和 JIT 代码。

设计选择是**牺牲通用语言的表达力和部分峰值性能，换取可解释、可测量的字节级布局**：

- 值固定 32-bit；默认 `int` 是内联 29-bit，常见固定宽度整数和浮点数用内联 small-int 或 8/12 B 紧凑堆数值对象表示；
- 数组定长、对象字段定长，换取无通用分配器头的紧凑堆；
- 直接以堆 cell 偏移作引用，换取无 handle table，并由压缩 GC 重写引用；
- JIT 只做热点函数/循环，以 4 字节 VM 槽为 canonical 状态，同时用临时 SSA IR
  做块内线性扫描寄存器分配（`x9..x15`，跨调用热点值 `x25..x28`）；
- 可执行页按硬件页（Apple Silicon 16 KiB）分配，因此用延迟映射、OSR 和页内共享控制成本。

非目标：共享紧凑堆的抢占式 OS 多线程、完整通用标准库、跨架构原生 JIT、增量 GC、
代码页卸载。闭包、异常、模块、类型标注和协作式 fiber 已作为受控扩展加入，并保持
4 B 值槽和紧凑堆布局。

## 2. 总体架构

```text
 .tj source
     |
     v
 lexer -> parser -> AST -> register bytecode compiler
                                      |
                                      v
                         Program (immutable after compile)
                    code | consts | strings | names/keys | funcs
                                      |
                                      v
                 +--------------------+-------------------+
                 |                                        |
                 v                                        v
       bytecode interpreter                    ARM64 baseline JIT
       (all ops, all archs)                   (hot function / OSR)
                 |                                        |
                 +-----------+----------------------------+
                             |
                             v
               runtime helpers (C ABI) + VM state
               value stack | packed heap + compacting GC
```

源码位置：

- `src/compiler.c`：词法、语法、AST、寄存器分配式字节码生成、反汇编。
- `src/vm.c`：VM、调用分发、解释器、内置函数、runtime helper、OSR 入口。
- `src/heap.c`：cell 堆、对象打包访问、非移动 mark-sweep + 碎片化 fallback 压缩 GC。
- `src/jit_arm64.c`：ARM64 编码器、字节码翻译、PIC helper table、relocation/cache、代码页管理、fixup、OSR stub。
- `src/main.c`：CLI、可读/JSON 内存报告。

## 3. 值编码

```text
 31      30 29  28                         0
+---------+-----+---------------------------+
|  tag    |             payload           |
+---------+-----+---------------------------+

tag 000 (0): int29, two's complement
tag 001 (1): special: 0 nil, 1 false, 2 true
tag 010 (2): heap reference, cell offset in heap[]
tag 011 (3): inline typed small integer:
             bits 28..27 subkind (i8, i16, u8, u16),
             bits 26..0  value
tag 100..111: reserved; runtime rejects them
```

定义在 `src/tj.h`：

- `tj_make_int(v)` 把 `v` 截到低 29 位；`tj_as_int(v)` 做符号扩展。
- 默认 `int` 的合法范围是 `[-2^28, 2^28 - 1]`，即 `[-268435456, 268435455]`；整数结果溢出不是回绕。
- 显式整数类型：`i8/i16/u8/u16` 内联在 tag 3 中；`i32/u32` 是 2-cell（8 B）堆对象；`i64/u64` 是 3-cell（12 B）堆对象。浮点类型 `f32` 是 2-cell（8 B）堆对象，`f64` 是 3-cell（12 B）堆对象。
- 数值提升规则：同符号取较宽类型；有符号/无符号混合提升到能容纳两者的有符号类型；`u64` 与有符号整数混合算术需要显式转换。整数比较在 `__int128` 中精确进行，浮点遵循 IEEE-754。
- `heap reference` 直接存 `uint32_t` cell 下标，范围 29 位；堆 header 的 27-bit count/metadata 字段把堆容量限制为约 512 MiB。

为什么不是 NaN-boxing？NaN-boxing 仍需要 64-bit 值；为了把每个栈槽/数组元素压到 4 字节，保留 29-bit 快速整数，同时把需要更宽范围的数值按需放到紧凑堆对象中。

## 4. 字节码与 Program

### 4.1 指令格式

操作码定义在 `src/tj.h` 的 `TjOp`，每条指令第一个字节是 opcode，后续操作数按固定模式编码。寄存器号是 `u8`，常量/键/函数 id 是 `u16`（小端）。

| 指令 | 编码 | 长度 |
| --- | --- | ---: |
| `CONST` | `[op][dst][const:u16]` | 4 |
| `KEY` | `[op][dst][key_id:u16]` | 4 |
| `MOV` | `[op][dst][src]` | 3 |
| `ADD SUB MUL DIV MOD EQ NE LT LE GT GE` | `[op][dst][a][b]` | 4 |
| `NEG NOT` | `[op][dst][src]` | 3 |
| `JMP` | `[op][rel:i16]` | 3 |
| `JZ JNZ` | `[op][cond][rel:i16]` | 4 |
| `CALL` | `[op][dst][base][argc][fn:u16]` | 6 |
| `RET` | `[op][src]` | 2 |
| `RETNIL` | `[op]` | 1 |
| `ARRAY` | `[op][dst][base][count]` | 4 |
| `OBJ` | `[op][dst][base][pairs]` | 4 |
| `GETIDX` | `[op][dst][arr][idx]` | 4 |
| `SETIDX` | `[op][arr][idx][val]` | 4 |
| `GETPROP` | `[op][dst][obj][key:u16]` | 5 |
| `SETPROP` | `[op][obj][val][key:u16]` | 5 |
| `CLOSURE` | `[op][dst][env_base][env_count][fid:u16]` | 6 |
| `GETCAP` / `SETCAP` | `[op][dst/index][idx/src]` | 3 |
| `CALLV` | `[op][dst][fn_reg][base][argc]` | 5 |
| `CALLVA` | `[op][dst][fn_reg][args_array]` | 4 |
| `TRY` / `TRY_END` | `[op][rel:i16]` / `[op]` | 3 / 1 |
| `THROW` / `GETEXC` | `[op][src/dst]` | 2 |
| `GETGLOBAL` / `SETGLOBAL` | `[op][dst/key:u16][key/src]` | 4 |
| `ASM` | `[op][dst][base][argc][snippet:u16]` | 6 |

跳转 `rel` 相对于**指令末尾**。编译器在函数内检查 16-bit 范围。`for`/`foreach`
展开为普通条件跳转；`break`/`continue` 由编译器收集 fixup 并插入必要的
`OP_TRY_END`。动态函数值用 `CALLV`，带 `...spread` 的调用先构造紧凑参数数组再用
`CALLVA`。闭包环境、异常 handler 和 fiber 状态都复用 4 B `TjValue` 槽。

`CALL` 的 callee id 最高位用于区分 builtin：

- `0x0000..0x7FFF`：用户函数 id（编译器保留 synthetic entry，实际用户函数 id 更少）；
- `0x8000 | builtin_id`：内置函数；
- 因此最多约 32K 个用户函数，常量/键索引用 `u16`。

### 4.2 Program 存储

```c
Program {
  code[]        // 所有函数的字节码连续存放
  consts[]      // 每项 2 个 u32: [value 或 string blob 偏移, UINT32_MAX 或 string 长度]
  strings[]     // 去重后的字符串字面量 + 64-bit 数值常量 payload 字节 blob
  names[]       // 函数名和对象 key 名原始字节 blob
  keys[]        // TjKey { off, len }，8 B/项
  funcs[]       // TjFunc：代码区间、arity/min_arity/variadic、flags/reserved、JIT 元数据
}
```

常量规则（描述符每项 2 个 `u32`）：

- 内联非字符串常量（`int`、small int、bool、nil）：`consts[2*i] = TjValue`，`consts[2*i+1] = UINT32_MAX`；
- 32-bit 数值常量（`i32/u32/f32`）：`consts[2*i] = raw bits`，`consts[2*i+1] = TJ_CONST_NUM_FLAG | (kind << 27)`；
- 64-bit 数值常量（`i64/u64/f64`）：`consts[2*i] = offset`，`consts[2*i+1] = TJ_CONST_NUM_FLAG | (kind << 27)`，8 B 小端 payload 存在 `strings[]` 字节 blob；
- 字符串常量：`consts[2*i] = offset`、`consts[2*i+1] = len`，内容在 `strings[]`；同内容去重；
- VM 启动时把每个常量物化到 `vm->const_vals[i]`（4 B/项）；堆数值和字符串常量在堆中分配，`const_vals` 是 GC 根；
- 常量描述 8 B/项 + 运行时槽 4 B/项，宽数值额外只占 8 B blob；均摊下来比在每条指令里内嵌字符串/大立即数更小。

### 4.3 寄存器分配

编译器使用一个 LIFO 的寄存器窗口：

- 参数占寄存器 `0..arity-1`；
- 每个表达式先占一个结果槽 `dst`，子表达式在 `dst+1` 之上临时分配，结束后把窗口回收到 `dst+1`；
- `let` 的初始化结果恰好位于当前窗口顶部，编译器直接把这个槽永久保留为局部变量，不做复制、不浪费额外槽；
- 块进入/退出保存/恢复 `reg_top` 和局部变量表，因此局部变量槽会被后续块复用；
- 函数最大活跃寄存器数是 `nregs`，上限 255（槽号 `0..254`）。

这个策略不是全局寄存器分配，但实现简单且直接减少值栈和 JIT 访问槽的数量。

## 5. 调用与值栈

### 5.1 值栈

`VM.stack` 是 `uint32_t[]`：

- 初始 32 槽（128 B）；
- 扩容时按约 4/3 倍增长，保证小程序的峰值浪费较小；
- 每个活跃函数的 frame 是栈上一段连续 `nregs` 槽：`base .. base+nregs-1`；
- 调用时把参数复制到 `frame_base`，其余槽填 `TJ_NIL`；返回后 `sp = frame_base`；
- 没有单独的 frame 元数据数组；调用深度/峰值只维护 `depth`、`depth_peak` 计数器；
- GC 根包括当前值栈 `stack[0..sp)`、`const_vals[0..nconsts)`、模块全局槽
  `globals[0..globals_cap)`、待处理 `thrown_value`，以及所有可达 fiber 的独立值栈、
  结果/yield 值和 caller 链；临时 helper 根（例如字符串拼接的两个操作数）在 helper
  内短暂压栈，GC 后恢复 `sp`。

注意根集合精确到“活跃 frame 的槽”，但不做寄存器级活跃性分析：一个 frame 内当前不在词法作用域中、尚未被复用的槽也会被保守当作根。因此每个活跃 frame 最多暂时多保留 `nregs` 个旧对象，随槽复用或函数返回而释放；这避免为每个字节码位置维护 stack map 的额外内存和复杂度。

### 5.2 调用分发

`vm_call(vm, fid, arg_base, argc)`：

1. 检查函数存在和参数个数；
2. 确保 `frame_base + nregs <= stack_cap`；
3. 把 `stack[arg_base..arg_base+argc)` 复制到新 frame；
4. 未初始化槽填 nil，设置 `sp`、`depth`、`cur_fn`；
5. 若函数未编译且 JIT 可用：增加 `hot`，达到阈值则编译正常入口；
6. 已编译走 `jit_code(vm, stack + frame_base)`；否则走 `interp_exec`。

GC 可能移动 `vm->stack` 的底层数组（扩容），所以解释器在可能调用 helper/函数后使用 `vm->stack[frame_base + r]` 重新计算；JIT 则在 helper 调用后执行：

```text
ldr x9,  [x19, #offsetof(VM, stack)]
add x20, x9,  x21          // x21 = frame_base * 4
```

其中 `x21` 是 frame 相对 `vm->stack` 的字节偏移，不受栈数组搬移影响。

## 6. 堆布局与非移动 GC

### 6.1 对象布局

堆是 `uint32_t *heap`，按 cell 分配，无独立分配器元数据。

```text
header (one u32):
  bit 31      mark
  bits 30..27 kind: 0 free block, 1 string, 2 array, 3 object,
                    4 i32, 5 u32, 6 i64, 7 u64, 8 f32, 9 f64,
                    10 map, 11 closure, 12 regex, 13 fiber, 14 typed array
  bits 26..0  count / metadata

string  at cell c:
  heap[c] = kind=STRING | byte_len
  bytes at (uint8_t*)(heap + c + 1), exactly byte_len bytes,
  cells = 1 + ceil(byte_len / 4)

array   at cell c:
  heap[c] = kind=ARRAY | count
  heap[c + 1 + i] = TjValue i
  cells = 1 + count

object  at cell c:
  heap[c] = kind=OBJECT | field_count
  keys   at (uint8_t*)(heap + c + 1), 2 bytes per key, packed little-endian
  values at heap + c + 1 + ceil(field_count / 2), aligned TjValue[]
  cells = 1 + ceil(field_count / 2) + field_count

free block at cell c:
  heap[c] = kind=FREE | word_count
  cells = word_count (only in otherwise dead heap space)

i32/u32/f32 at cell c:
  heap[c]     = kind=NUMBER (count 0)
  heap[c + 1] = 32-bit raw payload
  cells = 2 (8 B)

i64/u64/f64 at cell c:
  heap[c]     = kind=NUMBER (count 0)
  heap[c + 1] = low 32 bits
  heap[c + 2] = high 32 bits
  cells = 3 (12 B)

closure at cell c:
  heap[c]     = kind=CLOSURE | env_count
  heap[c + 1] = function id (builtin high bit distinguishes builtin)
  heap[c + 2 + i] = captured TjValue
  cells = 2 + env_count

regex at cell c:
  heap[c]     = kind=REGEX | pattern_byte_len
  heap[c + 1] = flags bitmask (i=1, g=2, m=4)
  pattern bytes packed at heap + c + 2
  cells = 2 + ceil(pattern_byte_len / 4)

fiber handle at cell c:
  heap[c]     = kind=FIBER | 0
  heap[c + 1] = index into VM fiber table
  cells = 2 (8 B)

typed array at cell c:
  heap[c]     = kind=TYPED_ARRAY | element_count
  heap[c + 1] = TjNumKind (int/i8/i16/i32/i64/u8/u16/u32/u64/f32/f64)
  payload bytes at heap + c + 2 (little-endian raw element values)
  cells = 2 + ceil(element_count * elem_size / 4)

raw_ptr/raw_slice wrapper at cell c:
  heap[c]     = kind=TYPED_ARRAY | slice_count (0 for raw_ptr)
  heap[c + 1] = 0x200 + TjNumKind (raw_ptr) 或 0x300 + TjNumKind (raw_slice)
  heap[c + 2] = address low 32 bits
  heap[c + 3] = address high 32 bits
  cells = 4 (16 B, 固定)
```

对象 key 仍按 `u16` 字节读写，但所有 value 都自然对齐且连续。新布局占用的 cell 数与原 6 字节交错布局完全相同（`1 + ceil(n/2) + n == 1 + ceil(3n/2)`），却让 GC 顺序扫描 value、C helper 直接加载 `TjValue`，并让 JIT 对 2 字段对象做对齐快速路径。

Typed array 是整个数组一个堆对象：GC 不需要扫描其原始数值 payload，只需按
`object_word_count` 跳过对象；`byte_array`/`u8_array` 每元素占 1 B，输入 12 的
`nsieve` 数组因此从通用 `array` 的 4 B/元素压缩到 1 B/元素（约 41 MB 数据）。

`raw_ptr<T>` / `raw_slice<T>` 复用 `HJ_TYPED_ARRAY` 的 header kind，但第二个 cell
使用 `HJ_RAW_PTR_MARK (0x200)` / `HJ_RAW_SLICE_MARK (0x300)` + 元素 kind 的 marker，
后两个 cell 保存 64-bit 裸地址。`object_word_count` 遇到 raw marker 直接按固定 4 cells
计算；GC 标记/年轻代扫描从不读取 payload，因此不会把地址当成 TjValue 引用；搬迁 GC
可以移动 wrapper 本身（更新栈/对象里的引用），但不会改写地址字段，底层 `calloc` / FFI
内存永远不在 GC 堆内、不被扫描、不被自动释放。这使 `raw_alloc` 可以在不增加对象头、
不引入移动风险的前提下承载任意大缓冲区；代价是生命周期必须由 `raw_free_memory` 手动
管理（别名/重复释放由调用者负责）。

### 6.2 分配

`heap_alloc_words(vm, words)` 的顺序：

1. 对 2/3-cell 数值对象先弹 O(1) small-object free cache；否则在外部 free list 中 first-fit 查找 `words` 的块；切分时把剩余部分留在原偏移并重写 `HJ_FREE` 头，若剩余恰为 2/3 cells 则放入 small-object cache；
2. 否则从 `heap_used` 的 bump 尾部切分；
3. 否则触发非移动 mark-sweep，再试 free list 和 bump；
4. 如果总空闲 cell 足够但都碎片化到放不下，调用 fallback 原地压缩；
5. 仍不够才按 1.5 倍增长（大对象直接增长到 `need`），最大不超过 27-bit heap header 元数据字段能表示的范围（约 512 MiB）。

初始堆容量为 64 cells（256 B），首次分配前不创建堆数组。堆/free list/forwarding 表/worklist 使用统一 `buf_resize`：小于 256 KiB 走 `malloc/realloc`，达到阈值后改用匿名 `mmap`；大 buffer 扩容时复制后立即 `munmap` 旧区，收缩时释放多余页，避免 malloc 缓存抬高峰值 RSS。

### 6.3 GC 算法

`heap_gc(vm)` 默认是 **stop-the-world 非移动 mark-sweep**：

1. **标记**：从 `stack[0..sp)`、`const_vals[0..nconsts)`、模块全局槽、`thrown_value`
   以及可达 fiber（含 `HJ_FIBER` 句柄引用的独立值栈）出发；`gc_mark` 给对象头置
   `HJ_MARK`，用 LIFO worklist 扫描数组元素、对象对齐的 value 数组、closure 环境和
   map 键值对；树形数据的 worklist 深度通常只有几十个 cell。
2. **Sweep**：线性扫描 `0..heap_used`。存活对象清除 mark 并保留原偏移；连续死亡对象和旧 `HJ_FREE` 块合并成一个新 free block（`HJ_FREE | word_count`），恰为 2/3 cells 的块进入 small-object cache，其余写入 free list。若一段空闲一直延伸到 `heap_used`，直接把 `heap_used` 回退到该段起点。
3. **无移动**：所有存活对象的 cell 偏移不变，因此不需要 forwarding 表、不需要 `memmove`、也不需要重写栈/常量/数组/对象里的任何堆引用。
4. **收尾**：更新 `gc_count`、`gc_last_live`；free list 与 worklist 保留复用；堆容量远大于 `heap_used` 时按 `1.5 * used + 32`（最低 64 cells）收缩。

**Fallback 压缩**：若 free list 总空闲足够但最大块仍小于请求，或 `nfree > 2048`，`heap_compact` 才运行一次传统标记 + forwarding + 原地滑动压缩，把所有存活对象重新 pack 到低地址并清空 free list。

辅助内存统计：

```text
aux_words = gc_fwd_capacity_words + gc_worklist_capacity_words
          + free_capacity_blocks * sizeof(TjFreeBlock) / 4
gc_aux_peak_bytes = max_over_GC(aux_words) * 4
```

默认 sweep 路径完全不使用 forwarding 表（`gc_fwd_cap == 0`），所以 binarytrees 输入 18 的 `gc_aux_peak_bytes` 只有 **384 B**（64-cell worklist + 16-entry free list）；只有触发 fallback compaction 时 fwd 表才会增长。

### 6.4 对象构造与 GC 根

`ARRAY`、`OBJ`、`append`、字符串拼接都可能触发 GC：

- `heap_make_array_from_stack` / `heap_make_object_from_stack` 先分配（可能触发 sweep 或 fallback 压缩），然后从 `vm->stack[base...]` 读取值写入新对象；
- 对象字段的 key id 在栈上以 `int` 编码（`OP_KEY`），GC 不改变它；
- `heap_concat_strings` 在分配前把两个操作数临时压到 `stack[save], stack[save+1]` 并抬高 `sp`，GC 重写这两个根；分配后重新读取引用，拼接字节，再恢复 `sp`；
- `builtin_append` 的参数位于调用者 frame 中，GC 后重新读取 `vm->stack[arg_base]` 和 `arg_base+1`。

GC 不变式：

- 任意 `TjValue` 的堆引用 payload 都指向某个已分配对象的 header cell；
- `stack[0..sp)` 中的每个槽都是根，包括调用参数和临时值；
- 任何可能分配对象的 helper 都不能在 GC 后继续使用旧 C 局部变量中的堆引用；
- JIT 在可能分配/扩容的 helper 调用后必须恢复 `x20`（栈指针）和读取被重写后的槽。

## 7. JIT 设计

### 7.1 触发策略与 OSR

`TjFunc` 是只读 24 B 元数据；运行期热度、JIT 入口和 OSR 偏移保存在每 VM 懒分配
的 `TjFuncRuntime` 侧表（`hot` 16-bit，默认阈值 64）：

- 每次 `vm_call` 进入未编译函数时 `hot++`；达到阈值后在正常入口编译；
- 解释器执行 `JMP`/`JZ`/`JNZ` 且形成**向后回边**时累积回边计数；达到阈值后调用
  `tj_jit_compile(vm, fid, target_rel)`，其中 `target_rel` 是循环头的函数内字节码
  偏移；短阈值/较早回边会等待函数 feedback 完整（最多延后到 64 回边）再 OSR；
- 编译结果在函数末尾附加一个 **OSR stub**：它与普通入口使用相同 prologue，然后 `b` 到 `bc_map[target_rel]` 对应的 native 指令；解释器把当前 `stack + frame_base` 传给 stub，native 循环直接继续执行并最终从正常 epilogue 返回；
- `TjFuncRuntime.osr_off` 保存 OSR stub 相对 `TjFuncRuntime.jit_code` 的字节偏移
  （0 表示没有）；`TjFunc.reserved2` 仅保留静态 FFI 元数据；
- 阈值 64 意味着 10 次迭代的冷循环在默认配置下完全不创建可执行页。

OSR 进入时，循环条件使用的临时寄存器槽会在下一次条件求值时被覆盖；跨回边活跃的局部变量都在固定槽里，因此状态完整。

### 7.2 代码页与 W^X

`jit_arm64.c` 管理 `JitChunk` 链表：

```text
mmap page(s) 16 KiB (or larger for a single large function)
chunk->base / cap / used / apple_jit
first-fit: 先在已有 chunk 的尾部空隙中放代码，放不下才 mmap 新页
```

- macOS arm64：`mmap(..., PROT_READ|PROT_WRITE|PROT_EXEC, MAP_PRIVATE|MAP_ANONYMOUS|MAP_JIT)`；写代码前 `pthread_jit_write_protect_np(0)`，写完后 `__builtin___clear_cache` + `pthread_jit_write_protect_np(1)`。
- 非 MAP_JIT 路径：mmap RW，写前 `mprotect(RW)`，写后 `mprotect(RX)` + clear cache。
- 每个函数只编译一次；本地代码区在 `tj_jit_free` 统一 `munmap`。
- 启用 `--cache-socket` 时使用 Scheme C：JIT 代码只生成位置无关指令，helper 通过
  `VM.rt_helpers[]` 间接加载，cold/numeric stub 通过 VM 指针表加载，不把 host 地址
  写进 literal pool；兼容的机器码以 `JITB` blob 缓存在 daemon，客户端校验后
  `mmap(PROT_READ, MAP_SHARED)` + `mprotect(PROT_READ|PROT_EXEC)` 共享执行页
  （平台拒绝时回退到本地拷贝执行）；cold/numeric stub 打包为 `STPK` 特殊 blob
  共享，`JitSharedMap` 在 `tj_jit_free` 统一 `munmap`。
- 统计把 `jit_code_bytes`（真实指令+stub）、`jit_arena_used_bytes`（本进程 8 字节对齐后占用）、`jit_mapped_bytes`（本进程私有页映射）、`jit_shared_bytes`（共享 JIT blob 映射）和 `jit_cache_hits/misses/puts` 分开，页尾浪费和共享收益都可见。

### 7.3 ABI 与寄存器约定

JIT 函数符合 ARM64 C ABI：

```text
x0 = VM *vm          -> x19（callee-saved）
x1 = TjValue *regs   -> x20（callee-saved）
x21 = regs - vm->stack（字节偏移，callee-saved）
x22 = 入口 hoist 的 64-bit raw base（按需 callee-saved）
w23 = 入口 hoist 的 raw_slice 长度（按需 callee-saved）
w24 = 入口 hoist valid flag（按需 callee-saved）
w0 = 返回值
```

基础 32 字节 native frame，按需在 prologue/epilogue 追加：

```text
sub sp, sp, #32
stp x19, x20, [sp, #0]
stp x21, x30, [sp, #16]
// 可选：x22..x28 中实际使用的 callee-saved 寄存器（每项 8 B）
// 可选：raw fuse scratch 24 B（base/off/kind/valid）
// 可选：f64 循环 native double shadow 槽
...
ldp x21, x30, [sp, #16]
ldp x19, x20, [sp, #0]
add sp, sp, #32
ret
```

没有 hoist/fuse/跨调用寄存器的冷函数仍保持 32 B。`x29` 未被修改，因此不需要保存。
OSR stub 复制同一 prologue，并额外执行 entry raw hoist 和循环 guard。

满足 `fast_qualify` 的简单 raw 自递归函数不使用上面的通用 prologue，而是生成
两级 native fast entry：

```text
boundary thunk (TjFuncRuntime.jit_code, C ABI 入口):
  frame 64 B：保存 full x19/x22/x23/x24/x25/x30
  一次解码 raw wrapper -> x22/w23/w24；校验其余参数非 heap
  在 vm->stack[vm->sp] 压入 1 个 wrapper root slot（满时 helper 扩容）
  w0..w3 = args, w25 = root slot -> BL internal entry
  返回后 vm->sp = root slot，恢复全部 callee-saved 寄存器并 ret

internal entry (fast ABI):
  w0..w3 = args；x19 = vm；x22/w23/w24 = decoded raw base/len/valid；w25 = root slot
  frame = 16 + align16(nregs * 4) B（binarytrees 为 80 B）
  x20 = sp + 16（native slot 数组，nil 初始化）
  self-call 直接 BL internal entry，w0 = 从 root slot 读取的最新 wrapper
  cold/错误边 -> tj_rt_fast_deopt 物化 VM 帧并继续解释执行
```

`tj_rt_fast_deopt` 会把 native 槽拷贝到 `vm->stack[root_idx .. root_idx+nregs)`，
把 heap-tag 槽（只可能是 raw wrapper 副本）替换为 root slot 的最新 wrapper，然后从
当前 bytecode PC 调用 `interp_exec_at`。fast_qualify 使用前向 may-alias 数据流验证
wrapper 只用于 MOV、hoisted raw 访问和 self-call arg0；循环、非 self 调用、返回
wrapper、计算属性等都会回退通用 JIT。

### 7.4 翻译流程

1. 反汇编字节码，建立 `bc_map[bc_offset] = native_instruction_index`。
2. 顺序发射 native 指令；每条 bytecode 指令开头记录 `bc_map`。
3. 跳转/条件跳转/返回/OSR 分支先发射占位，再记录 fixup，等整个函数（含 OSR stub）发射完后解析。
4. 需要调用 C helper 时，通过 `ldr x16, [x19, #offsetof(VM,rt_helpers)+slot*8]; blr x16` 间接加载，并把该指令位置/helper 槽写入 relocation 元数据；不把绝对 host 地址写进机器码，函数末尾仅做 4 字节对齐。
5. 把临时 `uint32_t[]` 复制进可执行 chunk。

### 7.5 典型代码生成：`OP_ADD`

```text
ldr w9,  [x20, a*4]        // raw a
ldr w10, [x20, b*4]        // raw b
orr w11, w9, w10
lsr w11, w11, #29
cbnz w11, slow             // 任一不是 int -> helper
lsl w9, w9, #3; asr w9, w9, #3     // decode int29
lsl w10, w10, #3; asr w10, w10, #3
add w11, w9, w10
lsl w12, w11, #3; asr w12, w12, #3
cmp w12, w11
b.ne slow                  // 29-bit overflow / 类型错误
lsl w11, w11, #3; lsr w11, w11, #3 // encode int29
str w11, [x20, dst*4]
b done
slow:
  mov x0, x19; mov w1, #OP_ADD
  ldr w2, [x20, a*4]; ldr w3, [x20, b*4]
  ldr x16, literal(tj_rt_binop); blr x16
  ldr x9, [x19, #stack]; add x20, x9, x21
  str w0, [x20, dst*4]
done:
```

比较/算术 opcode 使用相同快速路径结构：

- `EQ/NE` 对两个 int 直接 `cmp + csel`；
- 其他比较对两个 int 解码后 `cmp + csel`；
- `DIV/MOD` 先检查除数是否为 0（`cbz` 到 slow），`MOD` 用 `sdiv + msub`；
- 非 int29 的数值由按 opcode 惰性生成、VM 内共享的 ARM64 fast-path stub 处理：`i8/i16/i32/i64/u8/u16/u32/u64/f32/f64` 的同类型算术、比较、取负和 `sqrt` 在 stub 中直接执行原生 ARM64 指令和范围/溢出检查，结果对象通过紧凑堆 allocator 分配；混合类型提升、浮点 `fmod`、溢出报错和堆满/GC 路径回退到 `tj_rt_binop` / `tj_rt_neg` / `tj_rt_sqrt` 等 runtime helper；
- `NEG` 有 int 快速路径；`NOT` 调用纯 helper `tj_rt_not`（无 GC）；
- 数组/一般对象/非自递归调用等回退对应 runtime helper，然后重新加载 `x20` 再写结果；高频的 2 字段对象和自递归调用有专门的原生快速路径（见 7.6）。

`JZ/JNZ` 用无 helper 的真值检查：

```text
w10 = value ^ 0x20000000
cmp w10, #1
b.ls target      // JZ：只有 0x20000000(nil) 或 0x20000001(false) 满足
b.hi target      // JNZ
```

### 7.6 高频原生快速路径

**2 字段对象分配 (`OP_OBJ pairs==2`)**：在 JIT 内直接读 key/value 槽、检查 `heap_used + 4 <= heap_cap`，成功时用 4 个 cell 写入：

```text
heap[off]     = 0x60000002                 // kind=OBJECT, count=2
heap[off + 1] = key0 | (key1 << 16)        // 两个 u16 key 打包
heap[off + 2] = value0                     // 自然对齐
heap[off + 3] = value1
```

同时更新 `heap_used`、`heap_allocs`、`heap_peak_used`，返回 `TAG_HEAP | off`。堆满时才回退 `tj_rt_make_object`（由它触发 GC/扩容）。这消除了 binarytrees 中 6800 万次节点分配的 C ABI 往返。

**2 字段对象属性读取 (`OP_GETPROP`)**：检查值 tag 为 heap、对象头恰为 `0x60000002`，检查打包 key word 的低/高 16 位是否等于目标 key，然后直接从对齐的 `heap[off+2]` / `heap[off+3]` 加载；对象形状不匹配才回退 `tj_rt_getprop`。这消除了每次 `check_tree` 访问 `node.left/right` 的 helper 调用。

**自递归调用 (`OP_CALL callee == self`, `argc <= 4`, `nregs <= 24`)**：

1. 从 `vm->sp` 取新 frame base，检查 `base + nregs <= stack_cap`；不够则回退 `tj_rt_call`。
2. 在 VM 值栈上复制参数、把剩余寄存器用成对 `STP W` 填 nil（每指令两个槽），更新 `sp` 和 `stack_peak`；nil-fill 省略分析因 stale GC root 风险已禁用。
3. 设置 `x0 = vm`、`x1 = new_regs`，用 `BL` 直接调用本函数 native 入口（相对跳转，不需要运行期函数指针）。
4. 调用前把活跃的 IR 分配寄存器 spill 回 VM 槽，返回后重新加载 `x20`（递归内部可能扩容并移动值栈）、恢复 `sp = frame_base + nregs` 并 reload 活跃寄存器。

整个过程仍只使用 4 字节 VM 槽和按需扩展的 native frame，不增加任何 per-call 堆对象。binarytrees 输入 18 的 `vm_call` 派发次数从 1.37 亿降到约 105 万，其余调用都走直接 `BL`/静态目标 `BLR` 路径。identity/常量叶子函数在调用点直接内联，不建立任何 frame。

**Raw JIT specialization**：

- 反馈表记录 `0x50|kind`（raw_ptr）/`0x60|kind`（raw_slice），guarded loop
  specialization 在循环头校验 marker/kind/非空地址/length 后把 raw base 提升到
  `x13/x15`、length 提升到 `w14/w16`；第三个 raw_ptr root 的 base 提升到 `x17`，
  其余 root 的 base/len 写入函数帧尾部 16 B spill 区，支持最多四根 raw/typed root
  循环；循环体内直接 `base + idx * scale`，失败 deopt。
- 函数入口 hoist：对未被重写的 raw 参数一次性解码到 `x22/w23/w24`，函数体内每次
  raw `GETIDX/SETIDX` 只检查 `w24`、索引和（slice 时）bounds。guard 失败时
  `w24=0`，后续访问自动走普通 cold helper；函数内只允许直接 self 递归调用，
  任何非 self 调用/间接调用都可能通过别名执行 `raw_free_memory` 清空 wrapper，
  因此会禁用 hoist，保证与解释器语义一致。
- `(p + off)[idx]` 融合：`OP_ADD` + 单次使用 `GETIDX/SETIDX` 直接写入 24 B
  native scratch（base/off/kind/valid），访问计算 `base + (off + idx) * scale`，
  避免每步分配临时 raw_ptr wrapper；cold 回退按 `base + off * elem_size` 重建
  临时 raw_ptr 语义。
- 内联 raw 元素类型为 `int/i8/i16/u8/u16/i32/u32/f32`；`i32/u32/f32` 读取时在
  JIT 内复用 `small_free2` 或 young bump 分配 2-cell 数值对象，写入时直接解包匹配
  类型的值；`i64/u64/f64`、x64 宽索引和错误边回退 cold helper。
- Native fast recursive entry：满足条件的 raw 自递归函数走寄存器传参与 native
  slot 数组，不再为每层递归建立 VM frame；80 B 级 native frame 替代原来的
  VM frame + prologue；self-call 直接 `BL`，每次调用只读取 root slot 中的最新
  wrapper；任何慢边通过 `tj_rt_fast_deopt` 物化完整 VM 帧回退解释器。

### 7.7 Helper 表

| helper | 触发 | 可能 GC/改栈 |
| --- | --- | --- |
| `tj_rt_call(vm,fid,base,argc)` | 用户函数调用 | 是（新 frame） |
| `tj_rt_builtin(vm,bid,base,argc)` | 内置函数调用 | 是（`append`/`str`/`typeof` 分配） |
| `tj_rt_binop(vm,op,a,b)` | 非 int 算术/比较、溢出错误、字符串拼接 | 字符串拼接会分配并可能扩栈 |
| `tj_rt_neg(vm,a)` | 非 int 或溢出的一元负 | 只报错 |
| `tj_rt_not(a)` | 逻辑非 | 否 |
| `tj_rt_make_array(vm,base,count)` | `OP_ARRAY` | 分配，可能 GC |
| `tj_rt_make_object(vm,base,pairs)` | `OP_OBJ` | 分配，可能 GC |
| `tj_rt_getidx/setidx` | 数组下标 | 否 |
| `tj_rt_getprop/setprop` | 对象属性 | 否 |
| `tj_rt_fast_push_root(vm,wrapper)` | fast boundary root slot 栈满时扩容 | 可能扩容栈 |
| `tj_rt_fast_deopt(vm,fid,pc,slots,nregs,root)` | fast body cold/错误边物化 VM 帧 | 是（可能继续执行任意代码） |

因为 C ABI 的 callee-saved 寄存器保证 `x19..x28` 跨 helper 保持，而 `x20` 是 `vm->stack` 派生指针，所以所有可能改变栈数组的 helper 调用后统一重新加载 `x20`。这是正确性优先的保守规则。

## 8. 网络与 http-server 支持

`src/net.c` 只提供低层非阻塞 I/O 与事件多路复用：

- socket 全部设为 `O_NONBLOCK`，监听/连接/接受后设置 `TCP_NODELAY` 与
  `SO_NOSIGPIPE`（平台支持时）；
- `net_watch(fd, events)` 维护按 fd 索引的 `uint8_t` 关注表，并在
  macOS kqueue 上增删 `EVFILT_READ/EVFILT_WRITE`，在 Linux epoll 上
  `EPOLL_CTL_ADD/MOD/DEL`；
- `net_wait(timeout_ms)` 把就绪事件写入可复用的 `TjNetReady` 数组；
  `net_ready(i)` 返回打包整数 `(fd << 2) | events`，不分配 GC 堆对象；
- `sock_read` 最多读 8 KiB 并创建紧凑堆字符串；`sock_write` 直接写字符串字节；
- 这些网络缓冲和 kqueue/epoll fd 在 C 堆/内核中，不在 GC 堆里；
  `tracked_allocation_bytes` 不包含它们，峰值 RSS 会包含实际驻留页。

`bench/http_server.tj` 在语言层实现完整状态机：

- `roles/bufs/vals/outs` 四个定长数组按 fd 索引，`array(n, fill)` 一次分配；
- 并发窗口 128：先创建一批非阻塞 client，再在事件循环中按完成数补充；
- client 状态 `2=connecting, 3=write pending, 4=read response`；
- server 状态 `5=read request, 6=write pending`，监听 fd 状态 `1`；
- `make_request`/`make_response`、`Content-Length` 解析、JSON `"value"` 数字解析、
  `parse_uint`/`find_digit` 等全是 TinyJIT 函数，会被 JIT 编译；
- 每条连接使用 `Connection: close`，client 读到 EOF 后累加结果。

输入 3000 的本机结果：约 0.10–0.13 s / 1.9 MB RSS；JIT 代码 18,688 B
（2 个代码页），堆峰值 28,456 B，GC 约 350 次，值栈峰值 216 B，
`tracked_allocation` 65,860 B。JIT 与解释器速度几乎一致（0.10–0.13 s），
说明该负载主要耗时在内核网络/系统调用。

## 9. 内存统计口径

`--json` 字段与含义：

- `program.used_bytes` / `program.capacity_bytes`：字节码、常量描述、字符串 blob、名字、key 表、函数元数据、运行时 const 槽；编译后 buffer 已 trim 到精确长度，因此两者通常相等。
- `jit.code_bytes`：当前 VM 使用的 native code（含 OSR stub、本地 stub 和缓存共享主函数代码）。
- `jit.arena_used_bytes`：本进程本地 `JitChunk` 按 8 B 对齐后的占用；`jit.mapped_bytes`：本地页粒度映射；`jit.shared_bytes`：共享 JIT blob 的 `MAP_SHARED` 映射；`jit.cache_hits/misses/puts`：JIT code cache 计数。
- `stack.capacity_bytes` / `peak_bytes`：值栈当前容量和观测到的峰值（4 B/槽）；`jit_saved_frame_bytes = jit_depth_peak * 32` 只是生成代码保存寄存器帧的估算，不含 host C helper 栈。
- `heap.used_bytes` / `live_words` / `objects`：当前堆高水位（含内部 free block）、最近一次 GC 后的存活 cell、当前堆中存活对象数（跳过 `HJ_FREE`）；`peak_capacity_bytes` / `peak_used_bytes` 是历史峰值；`gc_aux_peak_bytes` 是 GC 复用辅助缓冲（free list + mark worklist + 仅在 fallback 压缩时增长的 forwarding 表）的容量峰值。
- `totals.tracked_allocation_bytes`：program 容量 + 私有 JIT 页映射 + 共享 JIT 映射 + chunk 元数据 + 值栈容量 + 堆容量 + `VM` 结构。它不包含 OS/malloc 内部碎片，也不包含 host C 栈；多进程场景下共享页应按 OS 的 PSS/first-touch 语义看 RSS。

## 10. 为什么不用 handle table？

如果值存 handle（索引），GC 移动对象时无需改所有引用，但需要：

- 每个对象一个 handle 表项（至少 4 B）；
- handle 表本身的扩容/空闲管理；
- 每次堆访问多一次间接寻址。

TinyJIT 直接把 cell 偏移放进 29-bit payload，堆访问是 `heap[cell]` 一步；默认非移动 mark-sweep 完全不需要更新引用，只有碎片化 fallback 压缩时才扫描并重写栈、常量槽和所有对象字段。堆对象通常比 4 B handle 大得多，而且根集合很小（值栈 + 常量槽），因此直接偏移更省内存、也更快。

## 11. 已知取舍与可扩展方向

- **整数范围**：默认 `int` 保持 29-bit 内联快速路径；`i8/i16/i32/i64/u8/u16/u32/u64` 和 `f32/f64` 已作为独立类型提供，宽数值按需分配紧凑堆对象，仍保持每个值槽 4 B。
- **数组/对象定长**：`append` 返回新数组；普通对象、class 实例和模块对象在创建时把
  已知字段/方法一起放入打包布局，避免原地 resize 或 per-object capacity。解构/展开
  产生的临时对象仍是普通紧凑数组/对象；需要通用动态键集合时再引入 map/resize。
- **Raw memory 生命周期**：`raw_alloc` / `raw_slice_from_address` 的底层内存由宿主
  allocator/FFI 管理，GC 不回收；每个 wrapper 仅 4 cells、无额外分配器头。它适合
  FFI 缓冲、arena 和大块原始缓冲区；不提供借用检查、自动释放或 alias 失效追踪，
  不能指向会被移动/回收的 GC 堆对象。
- **JIT 寄存器分配保持轻量**：canonical 状态仍在 4 B VM 槽（OSR/GC/deopt 无需 stack map），只对 block-local 活跃区间使用 caller-saved `x9..x15`，对跨调用且使用 >= 8 次的热点值使用 `x25..x28`；代价是仍存在槽 load/store，且代码量比完全 SSA 寄存器 JIT 大。
- **代码页不回收**：每个函数最多编译一次；如果程序分阶段加载大量一次性热点函数，可以增加代码页 GC 或分代代码区。
- **可移植 JIT**：当前只实现 ARM64；x86-64 需要新的编码器/翻译器，但 runtime helper、GC、OSR 接口可以直接复用。
- **并发**：coroutine/async/thread/spawn 基于单线程协作式 fiber 与懒初始化的
  kqueue/epoll async 事件循环，GC、堆和代码页仍不需要锁；`parallel for/foreach`
  当前确定性顺序执行并记录 hint。真正 OS 多核并行使用隔离 VM 的 pthread worker
  或子进程，共享堆多线程需要每线程 VM 或 stop-the-world 协议。

## 12. 内嵌汇编与并发扩展

### 12.1 `asm("...")`

- 语法是表达式：`asm("instructions", arg0, ...)`，最多 4 个整数参数。
- 参数在编译期插入 `i64` 转换，JIT 直接把参数装载到 `x0..x3`；执行指令后
  `x0` 通过 `tj_rt_asm_result` 转成 `i64` 返回值。
- 编译器在 `src/asm.c` 中把受支持的 ARM64 子集汇编为 `Program.asm_words`，
  字节码使用 6 字节 `OP_ASM`；JIT 在 `OP_ASM` 翻译时直接发出这些 32-bit 指令，
  解释器用同一子集的寄存器模拟器执行。
- 允许寄存器仅 `x0..x17`，禁止 `x18..x30`/`sp`/`xzr`、内存访问和分支；这样不会
  破坏 `x19=vm`、`x20=regs`、`x21=frame` 等 JIT 保留状态。

### 12.2 并发

详细设计、内存成本和限制见 `docs/CONCURRENCY.md`。当前落地：

- `coroutine`/`yield`、`async`/`await`、`thread`/`spawn`/`join` 共用协作式 fiber；
  `async fn` 调用自动进入 ready queue，由 kqueue（macOS）/epoll（Linux）事件循环驱动，
  支持 task/timer/fd 等待、`await_all`/`await_any`/`await_timeout`、取消级联、
  错误重抛/deadlock 检测和程序结束自动 drain；
- 调度器 ready ring、backend fd、fd watch 表、event buffer 全部懒分配；未使用 async
  时几乎零额外常驻内存；
- 每个 fiber 有独立 4 B 值栈、异常 handler 栈和 64 KiB `ucontext` C 栈，切换时
  保存/恢复 VM 的 stack/sp/cur_fn/depth/jit_depth/异常状态；
- async task 内 `sleep_ms`、socket/HTTP（含 curl 回退）、`fd_read/fd_write`、
  子进程捕获与退出等待、pthread 完成等待以及 `mutex_lock`/`cond_wait` 都会挂起当前
  任务并接入事件循环；子进程退出用 Linux `pidfd_open`/macOS `EVFILT_PROC`，pthread/
  async sync 用 per-VM 懒创建 self-pipe 唤醒；DNS 与文件系统 API 仍为同步边界；
- GC 将当前 fiber、caller 链、ready queue、等待 task/timer/fd 的 fiber、wait targets
  和可达 `HJ_FIBER` 句柄对应的值栈/结果/错误值作为根，并回收不可达 fiber 的资源；
  `--stats`/`--json` 统计存活 fiber、原生 C 栈和独立值栈并计入总计；
- async/coroutine/thread 函数设置 `F_COROUTINE | F_JIT_DISABLED` 在解释器执行；普通
  函数在 fiber 内仍可 JIT，JIT 直接调用路径显式排除 coroutine 目标；
- 带默认参数、可变参数、闭包、异常、模块全局或 coroutine 标记的函数禁用 JIT 或
  翻译失败回退解释器，普通函数仍可 JIT；
- `parallel for`/`parallel foreach` 已支持语法并安全确定性顺序执行，保留 parallel
  hint；不冒充共享堆多核线程。POSIX 子进程 API 仍用于真正进程级隔离/多核。

### 12.3 语法与语义扩展

新增语法均在 `src/compiler.c` 完成词法/AST/字节码编译，运行时在 `src/vm.c`/`src/heap.c`
实现，保持无第三方依赖：

- 控制流：`for (init; cond; update)`、`foreach (x in seq)`、`for (x in seq)`、
  `break`/`continue`；
- 函数：lambda、一等函数、闭包（`HJ_CLOSURE` 捕获环境）、默认参数（`TJ_MISSING`
  哨兵）、`...rest` 可变参数、解构参数、`...spread` 调用/数组/对象展开；
- 异常：每 fiber 的 `jmp_buf` handler 栈、`try`/`catch`/`throw`、`return`/`break`/
  `continue` 自动弹栈；
- 类型与对象：始终开启的编译期强制静态类型检查/推导 pass（解析后、标量替换前运行，
  临时 arena 编译结束即释放，零运行时内存；见 `docs/LANGUAGE.md` 9.1.1）、
  `type` 别名、`struct`/`class`/`new`、字段/参数/返回值运行时类型检查兜底、
  隐藏 `__class` 字段；`T[]` 数组类型支持 struct/class（如 `Point[]`、`struct Point[]`、
  `Point[][]`、`M.Item[]`），数组标注递归校验元素类型；
- 模块：`module`/`namespace`（含点分嵌套）在运行时创建紧凑对象，模块字段/函数通过
  闭包和全局槽访问；CLI/编译器预处理 `import`（相对路径、嵌套、模块包裹、`export` 前缀）；
  Phase 1（`src/imports.c`）按 canonical path + `dev/ino/size/mtime/ctime` 指纹缓存
  raw source、上下文无关展开源码、依赖图和路径解析结果，Zygote 父进程预加载后由
  fork 子进程 COW 复用；Phase 2（`src/module_cache.c`）把 `Program` 的只读数据序列化为
  版本化 `ModuleArtifact` v4（header 预存 `jit_program_hash`；`TjFunc` 24 B 只读视图，
  运行时状态在每 VM 稀疏 `func_rt_map` + `TjFuncRuntime`/feedback 池），由独立
  Unix socket daemon（`poll` 多路复用 + 持久连接 + 异步 fork 编译子进程 +
  `--cache-compile-jobs` + singleflight + 可选 `--cache-dir` 持久化 artifact）通过
  共享 fd + `mmap(MAP_SHARED)` 交给客户端，支持传递依赖级联失效、LRU 和
  hit/miss/compiled/invalidated/evicted/bytes 指标；同一 daemon 还实现 Scheme C 的
  `JITB` 共享 JIT native code cache，按
  architecture/compiler version/ABI signature/program hash/feedback signature/
  fid/OSR 偏移缓存 PIC 机器码、relocation 与 deopt/GC-root 元数据；详见
  `docs/MODULE_CACHE.md`；
  编译期 AST 采用紧凑布局（`Expr` 32 B、`Stmt` 40 B）且一次性 daemon 编译子进程
  关闭 Phase 1 源/展开缓存；5000 函数 KMP package 的 `--check` 峰值 RSS 从约
  76.5 MiB 降到约 53.7 MiB；
- 正则：`/pattern/flags` 字面量存储为 `HJ_REGEX`，POSIX regex 每次调用编译并释放，
  不常驻缓存。
- Typed arrays：`int_array`、`i8/i16/i32/i64_array`、`u8/u16/u32/u64_array`、
  `f32/f64_array`、`byte_array` 及显式宽度别名；元素按原始宽度连续存储在一个
  `HJ_TYPED_ARRAY` 堆对象中，支持索引读写/类型范围检查、复制构造、`len`、`foreach`、
  `append`、`seq_slice`、展开、JSON/打印和类型标注；JIT 的 `GETIDX/SETIDX` 对
  u8/i8/u16/i16 生成内联 fast path，并对 i32/u32/f32 走 2-cell 堆数值内联分配；
  其余宽度通过 helper 保证语义一致。guarded loop specialization 同样支持这些
  typed array kind 与最多四个 root 的 base/len/kind 提升。
- Raw memory：`raw_ptr<T>` / `raw_slice<T>`（完全别名 `raw_memory_ptr<T>` /
  `raw_memory_slice<T>`），`T` 限定具体数值类型；`raw_alloc<T>` 用 `calloc` 分配非
  GC 内存，`raw_ptr_of`/`raw_slice_of`/`raw_ptr_from_address`/`raw_slice_from_address`/
  `raw_address`/`raw_free_memory` 提供视图转换、地址互操作和手动释放。`raw_slice`
  支持 bounds-checked 索引、`len`、`foreach`、`seq_get(_opt)`；`raw_ptr` 支持无
  bounds 的索引及按元素宽度的 `+/- int`、地址相等比较。FFI `ptr` 参数/字段直接接受
  raw 值；JIT 的 `GETIDX/SETIDX` 为 `int/i8/i16/u8/u16/i32/u32/f32` raw 元素生成
  内联 fast path（raw marker/kind/非负 tag-0 索引/非空地址/slice bounds guard +
  直接 load/store，2-cell 类型内联分配），其他宽度/负索引/宽索引和错误边回退共享
  cold helper；guarded loop specialization 支持 raw_ptr/raw_slice 反馈并提升
  base/len，函数入口可 hoist raw wrapper 解码（`x22/w23/w24`），`(p + off)[idx]`
  可融合消除临时 wrapper 分配；pointer 算术/比较仍走 helper；`len(raw_slice)` 可
  内联 header count，`len(raw_ptr)` 回退 helper 保持报错一致。
