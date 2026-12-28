# TinyJIT Design Notes

## 1. Goals and Boundaries

TinyJIT pursues two normally conflicting goals:

1. The language has a real native JIT, not a "pretend compiler inside a bytecode
   interpreter".
2. Runtime memory is as small as possible across bytecode/constants, value
   stack, heap objects, VM control structures and JIT code.

The design **trades general-language expressiveness and some peak performance
for explainable, measurable byte-level layouts**:

- Values are fixed 32-bit; default `int` is inline 29-bit; common fixed-width
  integers/floats use inline small-ints or 8/12 B compact heap numeric objects;
- Arrays and object fields are fixed-length, enabling a compact heap with no
  generic allocator header;
- Heap cell offsets are direct references, avoiding a handle table, with
  compaction GC rewriting references;
- JIT compiles only hot functions/loops, using 4 B VM slots as canonical state
  plus transient SSA IR for block-local linear-scan register allocation
  (`x9..x15`, cross-call hot values `x25..x28`);
- Executable pages follow hardware page size (16 KiB on Apple Silicon), so lazy
  mapping, OSR and inter-function page sharing control cost.

Non-goals: preemptive OS multithreading sharing one compact heap, a complete
general-purpose standard library, cross-architecture native JIT, incremental GC,
code-page unloading. Closures, exceptions, modules, type annotations and
cooperative fibers are added as controlled extensions while keeping 4 B value
slots and packed heap layout.

## 2. Overall Architecture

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

Source locations:

- `src/compiler.c`: lexer, parser, AST, register-window bytecode generation,
  disassembler.
- `src/vm.c`: VM, call dispatch, interpreter, builtins, runtime helpers, OSR
  entry.
- `src/heap.c`: cell heap, packed object access, non-moving mark-sweep +
  fragmentation fallback compacting GC.
- `src/jit_arm64.c`: ARM64 encoder, bytecode translation, PIC helper table,
  relocation/cache, code page management, fixups, OSR stub.
- `src/main.c`: CLI, human-readable/JSON memory reports.

## 3. Value Encoding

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

Defined in `src/tj.h`:

- `tj_make_int(v)` truncates `v` to low 29 bits; `tj_as_int(v)` sign-extends.
- Default `int` valid range is `[-2^28, 2^28 - 1]`, i.e.
  `[-268435456, 268435455]`; integer result overflow is not wrap-around.
- Explicit integer types: `i8/i16/u8/u16` inline in tag 3; `i32/u32` are 2-cell
  (8 B) heap objects; `i64/u64` are 3-cell (12 B) heap objects. Float `f32` is a
  2-cell (8 B) heap object, `f64` is a 3-cell (12 B) heap object.
- Numeric promotion: same signedness picks wider type; signed/unsigned mixed
  promotes to a signed type that can hold both; `u64` mixed arithmetic with
  signed integers requires explicit conversion. Integer comparisons are exact in
  `__int128`; floats follow IEEE-754.
- Heap references store `uint32_t` cell index directly in 29 bits; the heap
  header's 27-bit count/metadata field caps heap capacity at about 512 MiB.

Why not NaN-boxing? NaN-boxing still needs 64-bit values; to compress every stack
slot/array element to 4 bytes, TinyJIT keeps 29-bit fast integers inline and puts
wider numeric values on demand into compact heap objects.

## 4. Bytecode and Program

### 4.1 Instruction Format

Opcodes are defined in `src/tj.h` `TjOp`; first byte is opcode, following operands
use fixed patterns. Registers are `u8`, constant/key/function ids are `u16`
(little-endian).

| Instruction | Encoding | Length |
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
| `ASM` | `[op][dst][base][argc][snippet:u16]` | 4 (6 with snippet) |

Jump `rel` is relative to the **end of the instruction**. Compiler checks 16-bit
range within a function. `for`/`foreach` lower to ordinary conditional jumps;
`break`/`continue` collect fixups and insert necessary `OP_TRY_END`. Dynamic
function values use `CALLV`; calls with `...spread` construct a compact argument
array then use `CALLVA`. Closure environments, exception handlers and fiber state
all reuse 4 B `TjValue` slots.

Highest bit of `CALL` callee id distinguishes builtins:

- `0x0000..0x7FFF`: user function ids (compiler reserves synthetic entry, so real
  user function ids are fewer);
- `0x8000 | builtin_id`: builtin;
- thus at most ~32K user functions; constants/key indices use `u16`.

### 4.2 Program Storage

```c
Program {
  code[]        // bytecode for all functions stored contiguously
  consts[]      // 2 u32 per entry: [value or string blob offset, UINT32_MAX or string length]
  strings[]     // deduplicated string literals + 64-bit numeric constant payload byte blob
  names[]       // function names and object key names raw byte blob
  keys[]        // TjKey { off, len }, 8 B/item
  funcs[]       // TjFunc: code range, arity/min_arity/variadic, flags/reserved, JIT metadata
}
```

Constant rules (descriptor = 2 `u32`):

- Inline non-string constants (`int`, small int, bool, nil):
  `consts[2*i] = TjValue`, `consts[2*i+1] = UINT32_MAX`;
- 32-bit numeric constants (`i32/u32/f32`): `consts[2*i] = raw bits`,
  `consts[2*i+1] = TJ_CONST_NUM_FLAG | (kind << 27)`;
- 64-bit numeric constants (`i64/u64/f64`): `consts[2*i] = offset`,
  `consts[2*i+1] = TJ_CONST_NUM_FLAG | (kind << 27)`, 8 B little-endian payload in
  `strings[]` byte blob;
- string constants: `consts[2*i] = offset`, `consts[2*i+1] = len`, content in
  `strings[]`; identical content deduplicated;
- VM startup materializes each constant into `vm->const_vals[i]` (4 B/item);
  heap numeric/string constants are allocated in heap; `const_vals` is a GC root;
- descriptor 8 B/item + runtime slot 4 B/item, wide numeric adds only 8 B blob;
  on average smaller than embedding string/large immediates in each instruction.

### 4.3 Register Allocation (Compiler Window)

Compiler uses a LIFO register window:

- Parameters occupy registers `0..arity-1`;
- Each expression first reserves result slot `dst`; subexpressions allocate
  temporarily at `dst+1` upward, then window rewinds to `dst+1` after;
- A `let` initializer result sits exactly at current window top; compiler keeps
  that slot permanently as local variable with no copy and no wasted extra slot;
- Block entry/exit saves/restores `reg_top` and local table, so local slots are
  reused by later blocks;
- Max active registers per function is `nregs`, limit 255 (slots `0..254`).

This is not global register allocation, but is simple and directly reduces value
stack and JIT slot accesses.

## 5. Calls and Value Stack

### 5.1 Value Stack

`VM.stack` is `uint32_t[]`:

- Starts with 32 slots (128 B);
- Grows ~4/3x, minimizing peak waste for small programs;
- Each active function frame is a contiguous `nregs` slot range on stack:
  `base .. base+nregs-1`;
- Calls copy arguments to `frame_base`, fill remaining slots with `TJ_NIL`; return
  sets `sp = frame_base`;
- No separate frame metadata array; call depth/peak only track `depth` and
  `depth_peak` counters;
- GC roots include current value stack `stack[0..sp)`, `const_vals[0..nconsts)`,
  module global slots `globals[0..globals_cap)`, pending `thrown_value`, and all
  reachable fibers' independent value stacks, result/yield values and caller
  chains; temporary helper roots (e.g. two operands of string concat) are briefly
  pushed in helper and `sp` restored after GC.

Roots are precise to "active frame slots" but do no register-level liveness:
slots in a frame that are no longer in lexical scope but not yet reused are
conservatively treated as roots. Thus each active frame may temporarily retain
up to `nregs` old objects until slot reuse/function return; this avoids
per-bytecode-position stack maps and their memory/complexity.

### 5.2 Call Dispatch

`vm_call(vm, fid, arg_base, argc)`:

1. Check function exists and argument count;
2. Ensure `frame_base + nregs <= stack_cap`;
3. Copy `stack[arg_base..arg_base+argc)` into new frame;
4. Fill uninitialized slots with nil, set `sp`, `depth`, `cur_fn`;
5. If function uncompiled and JIT available: increment `hot`, compile normal entry
   at threshold;
6. If compiled, call `jit_code(vm, stack + frame_base)`; otherwise `interp_exec`.

GC may move `vm->stack`'s backing array (growth), so interpreter recomputes
`vm->stack[frame_base + r]` after helper/function calls that may allocate. JIT
does after helper calls:

```text
ldr x9,  [x19, #offsetof(VM, stack)]
add x20, x9,  x21          // x21 = frame_base * 4
```

where `x21` is frame byte offset from `vm->stack`, unaffected by stack array
reallocation.

## 6. Heap Layout and Non-Moving GC

### 6.1 Object Layout

Heap is `uint32_t *heap`, allocated in cells with no separate allocator metadata.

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
  compact (1..2 fields, program keys <= 4096):
    heap[c] = kind=OBJECT | compact(bit26) | field_count(bits25..24)
              | key0:12(bits23..12) | key1:12(bits11..0)
    values at heap + c + 1 (aligned TjValue[])
    cells = 1 + field_count (8 B for one field, 12 B for two fields)
  legacy (>2 fields or >4096 keys):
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
  heap[c + 1] = 0x200 + TjNumKind (raw_ptr) or 0x300 + TjNumKind (raw_slice)
  heap[c + 2] = address low 32 bits
  heap[c + 3] = address high 32 bits
  cells = 4 (16 B, fixed)
```

When a program has at most 4096 distinct keys, 1–2 field fixed-shape objects pack
two 12-bit key ids into the header payload and store only aligned values after
it (16 B -> 12 B for two-field nodes, 12 B -> 8 B for one field). Larger objects
keep the packed `u16` key-cell layout. GC scans values sequentially, C helpers
load `TjValue` directly, and JIT fast paths handle both layouts.

Typed arrays are one heap object for the whole array: GC does not scan raw numeric
payload, only skips the object via `object_word_count`; `byte_array`/`u8_array`
use 1 B/element, compressing large byte buffers from 4 B/element for a general
`array` to 1 B/element.

`raw_ptr<T>` / `raw_slice<T>` reuse `HJ_TYPED_ARRAY` header kind, but second cell
uses `HJ_RAW_PTR_MARK (0x200)` / `HJ_RAW_SLICE_MARK (0x300)` + element kind
marker, next two cells hold 64-bit bare address. `object_word_count` treats raw
marker as fixed 4 cells; GC mark/young-gen scan never reads payload, so it never
mistakes addresses for `TjValue` references; moving GC may move the wrapper
(updating stack/object references) but never rewrites address field; underlying
`calloc`/FFI memory is never inside GC heap, never scanned, never auto-freed.
This lets `raw_alloc` carry arbitrarily large buffers with no object header or
move risk; cost is manual lifecycle management via `raw_free_memory` (aliases/
double-free caller responsibility).

### 6.2 Allocation

`heap_alloc_words(vm, words)` order:

1. For 2/3-cell numeric objects pop O(1) small-object free cache first; otherwise
   first-fit external free list for `words`; when splitting, leave remainder at
   original offset with `HJ_FREE` header; if remainder is exactly 2/3 cells put
   into small-object cache;
2. Else split from `heap_used` bump tail;
3. Else trigger non-moving mark-sweep, retry free list and bump;
4. If total free cells suffice but all fragmented, call fallback in-place
   compaction;
5. Still insufficient: grow by 1.5x (large objects grow directly to `need`), up
   to 27-bit heap header metadata limit (~512 MiB).

Initial heap capacity is 64 cells (256 B); heap array is not allocated before
first allocation. Heap/free list/forwarding table/worklist share `buf_resize`:
under 256 KiB uses `malloc/realloc`; at/above threshold uses anonymous `mmap`;
large buffer growth copies then immediately `munmap`s old region, shrink frees
excess pages, preventing malloc cache from inflating peak RSS.

### 6.3 GC Algorithm

`heap_gc(vm)` default is **stop-the-world non-moving mark-sweep**:

1. **Mark**: start from `stack[0..sp)`, `const_vals[0..nconsts)`, module globals,
   `thrown_value`, and reachable fibers (including independent value stacks for
   `HJ_FIBER` handles); `gc_mark` sets `HJ_MARK` in object header, uses LIFO
   worklist scanning array elements, object aligned value arrays, closure
   environments and map key/value pairs; tree-shaped worklist depth is usually
   only tens of cells.
2. **Sweep**: linear scan `0..heap_used`. Live objects clear mark and keep
   original offset; adjacent dead objects and old `HJ_FREE` blocks coalesce into
   one new free block (`HJ_FREE | word_count`); blocks of exactly 2/3 cells go to
   small-object cache, others to free list. Free run extending to `heap_used`
   rewinds `heap_used` to its start.
3. **Non-moving**: live object cell offsets never change, so no forwarding table,
   no `memmove`, no rewriting of stack/constants/array/object heap references.
4. **Finish**: update `gc_count`, `gc_last_live`; keep free list/worklist for
   reuse; shrink heap capacity when far above `heap_used` to
   `1.5 * used + 32` (minimum 64 cells).

**Fallback compaction**: only when free list total is sufficient but largest
block is still smaller than request, or `nfree > 2048`, does `heap_compact` run
traditional mark + forwarding + in-place sliding compaction, packing all live
objects to low addresses and clearing free list.

Auxiliary memory stats:

```text
aux_words = gc_fwd_capacity_words + gc_worklist_capacity_words
          + free_capacity_blocks * sizeof(TjFreeBlock) / 4
gc_aux_peak_bytes = max_over_GC(aux_words) * 4
```

The default sweep path uses no forwarding table (`gc_fwd_cap == 0`), keeping GC
auxiliary memory small (for example, a 64-cell worklist + 16-entry free list);
the fwd table grows only when fallback compaction triggers.

### 6.4 Object Construction and GC Roots

`ARRAY`, `OBJ`, `append`, string concat can trigger GC:

- `heap_make_array_from_stack` / `heap_make_object_from_stack` allocate first
  (maybe triggering sweep/fallback compaction), then read values from
  `vm->stack[base...]` to fill new object;
- Object field key ids are encoded on stack as `int` (`OP_KEY`), GC does not
  change them;
- `heap_concat_strings` temporarily pushes both operands to
  `stack[save], stack[save+1]` and raises `sp`; GC rewrites those roots; after
  allocation reload references, concatenate bytes, restore `sp`;
- `builtin_append` arguments live in caller frame; after GC reload
  `vm->stack[arg_base]` and `arg_base+1`.

GC invariants:

- Any `TjValue` heap-reference payload points to an allocated object's header
  cell;
- Every slot in `stack[0..sp)` is a root, including call arguments and
  temporaries;
- No helper that may allocate can keep using old C local heap references after GC;
- JIT MUST reload `x20` (stack pointer) after helpers that may allocate/grow stack
  and read rewritten slots.

## 7. JIT Design

### 7.1 Trigger Policy and OSR

`TjFunc` is read-only 24 B metadata; runtime hotness, JIT entry and OSR offset
live in per-VM lazily allocated `TjFuncRuntime` side table (`hot` 16-bit, default
threshold 64):

- Each `vm_call` into uncompiled function increments `hot`; compile normal entry
  at threshold;
- Interpreter accumulates backedge count when executing `JMP`/`JZ`/`JNZ` forming
  a **backward edge**; at threshold calls `tj_jit_compile(vm, fid, target_rel)`
  where `target_rel` is loop header bytecode offset within function; low
  thresholds/early edges wait for function feedback completeness (at most delayed
  to 64 backedges) before OSR;
- Compilation appends an **OSR stub** at end of function code: same prologue as
  normal entry then `b` to native instruction at `bc_map[target_rel]`; interpreter
  passes current `stack + frame_base` to stub; native loop continues and returns
  through normal epilogue;
- `TjFuncRuntime.osr_off` stores OSR stub byte offset from
  `TjFuncRuntime.jit_code` (0 = none); `TjFunc.reserved2` only holds static FFI
  metadata;
- Threshold 64 means a 10-iteration cold loop creates no executable page under
  default config.

At OSR entry, temporary register slots used by loop conditions are overwritten
at next condition evaluation; cross-backedge live locals are all in fixed slots,
so state is complete.

### 7.2 Code Pages and W^X

`jit_arm64.c` manages a `JitChunk` linked list:

```text
mmap page(s) 16 KiB (or larger for a single large function)
chunk->base / cap / used / apple_jit
first-fit: place code in tail gaps of existing chunks first; only mmap new page
if none fit
```

- macOS arm64: `mmap(..., PROT_READ|PROT_WRITE|PROT_EXEC, MAP_PRIVATE|MAP_ANONYMOUS|MAP_JIT)`;
  before writing `pthread_jit_write_protect_np(0)`, after writing
  `__builtin___clear_cache` + `pthread_jit_write_protect_np(1)`.
- Non-MAP_JIT path: mmap RW, `mprotect(RW)` before write, `mprotect(RX)` + clear
  cache after.
- Each function compiles once; local code regions are `munmap`ed together in
  `tj_jit_free`.
- With `--cache-socket`, Scheme C is used: JIT code emits only position-
  independent instructions; helpers load indirectly through `VM.rt_helpers[]`,
  cold/numeric stubs through VM pointer tables, with no host addresses in literal
  pools. Compatible machine code is cached as `JITB` blobs in daemon; after
  validation clients `mmap(PROT_READ, MAP_SHARED)` + `mprotect(PROT_READ|PROT_EXEC)`
  shared executable pages (fallback to local copy execution if platform rejects).
  Cold/numeric stubs are packed as special `STPK` blob; `JitSharedMap` is
  `munmap`ed in `tj_jit_free`.
- Statistics separate `jit_code_bytes` (actual instructions+stubs),
  `jit_arena_used_bytes` (local 8-byte-aligned usage), `jit_mapped_bytes` (local
  private page mappings), `jit_shared_bytes` (shared JIT blob mappings), and
  `jit_cache_hits/misses/puts`, making page-tail waste and sharing gains visible.

### 7.3 ABI and Register Conventions

JIT functions follow ARM64 C ABI:

```text
x0 = VM *vm          -> x19 (callee-saved)
x1 = TjValue *regs   -> x20 (callee-saved)
x21 = regs - vm->stack (byte offset, callee-saved)
x22 = entry-hoisted 64-bit raw base (callee-saved when needed)
w23 = entry-hoisted raw_slice length (callee-saved when needed)
w24 = entry-hoisted valid flag (callee-saved when needed)
w0 = return value
```

Base 32-byte native frame, appended on demand in prologue/epilogue:

```text
sub sp, sp, #32
stp x19, x20, [sp, #0]
stp x21, x30, [sp, #16]
// optional: actually used x22..x28 callee-saved registers (8 B each)
// optional: raw fuse scratch 24 B (base/off/kind/valid)
// optional: f64 loop native double shadow slots
...
ldp x21, x30, [sp, #16]
ldp x19, x20, [sp, #0]
add sp, sp, #32
ret
```

Cold functions without hoist/fuse/cross-call registers remain 32 B. `x29` is not
modified, so no save needed. OSR stub copies the same prologue and additionally
performs entry raw hoist and loop guard.

Simple raw self-recursive functions satisfying `fast_qualify` do not use the
generic prologue; they generate two-level native fast entry:

```text
boundary thunk (TjFuncRuntime.jit_code, C ABI entry):
  frame 64 B: saves full x19/x22/x23/x24/x25/x30
  decode raw wrapper once -> x22/w23/w24; validate other args non-heap
  push 1 wrapper root slot at vm->stack[vm->sp] (helper grows when full)
  w0..w3 = args, w25 = root slot -> BL internal entry
  on return vm->sp = root slot, restore all callee-saved registers, ret

internal entry (fast ABI):
  w0..w3 = args; x19 = vm; x22/w23/w24 = decoded raw base/len/valid; w25 = root slot
  frame = 16 + align16(nregs * 4) B
  x20 = sp + 16 (native slot array, nil-initialized)
  self-call directly BL internal entry, w0 = latest wrapper from root slot
  cold/error edge -> tj_rt_fast_deopt materializes VM frame and continues interpreting
```

`tj_rt_fast_deopt` copies native slots to
`vm->stack[root_idx .. root_idx+nregs)`, replaces heap-tag slots (only possible
raw wrapper copies) with latest wrapper from root slot, then calls
`interp_exec_at` from current bytecode PC. `fast_qualify` uses forward may-alias
dataflow to verify wrapper values are used only for MOV, hoisted raw access and
self-call arg0; loops, non-self calls, returning wrappers, computed properties
etc. fall back to generic JIT.

### 7.4 Translation Pipeline

1. Disassemble bytecode, build `bc_map[bc_offset] = native_instruction_index`.
2. Emit native instructions sequentially; record `bc_map` at each bytecode start.
3. For jumps/conditional jumps/returns/OSR branches, emit placeholder then record
   fixup; resolve after whole function (including OSR stub) is emitted.
4. When calling C helper, load indirectly via
   `ldr x16, [x19, #offsetof(VM,rt_helpers)+slot*8]; blr x16`, recording that
   instruction position/helper slot in relocation metadata; no absolute host
   addresses in machine code; function end only does 4-byte alignment.
5. Copy temporary `uint32_t[]` into executable chunk.

### 7.5 Typical Code Generation: `OP_ADD`

```text
ldr w9,  [x20, a*4]        // raw a
ldr w10, [x20, b*4]        // raw b
orr w11, w9, w10
lsr w11, w11, #29
cbnz w11, slow             // either not int -> helper
lsl w9, w9, #3; asr w9, w9, #3     // decode int29
lsl w10, w10, #3; asr w10, w10, #3
add w11, w9, w10
lsl w12, w11, #3; asr w12, w12, #3
cmp w12, w11
b.ne slow                  // 29-bit overflow / type error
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

Comparisons/arithmetic opcodes share the same fast-path structure:

- `EQ/NE` on two ints directly `cmp + csel`;
- other comparisons decode two ints then `cmp + csel`;
- `DIV/MOD` first check divisor zero (`cbz` to slow); `MOD` uses `sdiv + msub`;
- non-int29 numeric values use per-opcode lazily generated, VM-shared ARM64
  fast-path stubs: same-type arithmetic/comparison/negation/`sqrt` for
  `i8/i16/i32/i64/u8/u16/u32/u64/f32/f64` execute native ARM64 instructions and
  range/overflow checks in the stub; result objects allocated by compact heap
  allocator; mixed-type promotion, float `fmod`, overflow errors and heap-full/GC
  paths fall back to `tj_rt_binop` / `tj_rt_neg` / `tj_rt_sqrt` runtime helpers;
- `NEG` has int fast path; `NOT` calls pure helper `tj_rt_not` (no GC);
- arrays/objects/non-self-recursive calls fall back to runtime helpers then
  reload `x20` before storing result; frequent 2-field object allocation and
  self-recursive calls have dedicated native fast paths (see 7.6).

`JZ/JNZ` uses helper-free truthiness check:

```text
w10 = value ^ 0x20000000
cmp w10, #1
b.ls target      // JZ: only 0x20000000(nil) or 0x20000001(false) satisfies
b.hi target      // JNZ
```

### 7.6 Frequent Native Fast Paths

**2-field object allocation (`OP_OBJ pairs==2`, <=4096 keys)**: JIT directly
reads key/value slots, checks `heap_used + 3 <= gc_young_limit` (or pops
`small_free3`), and writes 3 compact cells:

```text
heap[off]     = kind=OBJECT | compact | count=2 | key0:12 | key1:12
heap[off + 1] = value0                     // naturally aligned
heap[off + 2] = value1
```

Also updates `heap_used`, `heap_allocs`, `heap_peak_used`, returns `TAG_HEAP | off`.
Only on heap full falls back to `tj_rt_make_object` (triggers GC/growth). This
avoids C ABI round-trips on hot node allocations.

**Object property read (`OP_GETPROP`)**: check heap tag and `HJ_OBJECT`, then read
the compact header key bits (`key0`/`key1`) and load `heap[off+1]` / `heap[off+2]`
directly; objects with >2 fields or >4096 program keys use the legacy packed
key-cell layout, still handled inline for 1-4 fields. Missing keys/maps fall back
to `tj_rt_getprop`.

**Self-recursive call (`OP_CALL callee == self`, `argc <= 4`, `nregs <= 24`)**:

1. Take new frame base from `vm->sp`, check `base + nregs <= stack_cap`; fallback
   `tj_rt_call` if insufficient.
2. Copy args on VM value stack, fill remaining registers with paired `STP W`
   writing two slots per instruction, update `sp` and `stack_peak`; nil-fill
   skip analysis disabled due to stale GC root risk.
3. Set `x0 = vm`, `x1 = new_regs`, directly call this function's native entry via
   `BL` (relative jump, no runtime function pointer).
4. Before call spill active IR registers to VM slots; after return reload `x20`
   (recursion may grow/move value stack), restore `sp = frame_base + nregs` and
   reload active registers.

Still only 4 B VM slots and on-demand native frames, no per-call heap objects.
Recursive calls use direct `BL`/static-target `BLR` instead of `vm_call` dispatch.
Identity/constant leaf functions inline at call sites with no frame.

**Raw JIT specialization**:

- Feedback records `0x50|kind` (raw_ptr) / `0x60|kind` (raw_slice); guarded loop
  specialization validates marker/kind/non-null address/length at loop header,
  hoists raw base to `x13/x15`, length to `w14/w16`; third raw_ptr root base uses
  `x17`, remaining roots write base/len to 16 B spill area at frame tail,
  supporting up to four raw/typed root loops; in-body directly
  `base + idx * scale`, failure deopts.
- Function entry hoist: decode unmodified raw params once into `x22/w23/w24`; each
  in-body raw `GETIDX/SETIDX` only checks `w24`, index and (slice) bounds. On guard
  failure `w24=0`, later accesses use ordinary cold helper. Only direct self-
  recursive calls allowed in function; any non-self/indirect call may execute
  `raw_free_memory` through alias and clear wrapper, disabling hoist to preserve
  interpreter semantics.
- `(p + off)[idx]` fusion: `OP_ADD` + single-use `GETIDX/SETIDX` writes 24 B
  native scratch (base/off/kind/valid); access computes
  `base + (off + idx) * scale`, avoiding temporary raw_ptr wrapper allocation;
  cold fallback reconstructs temporary semantics with
  `base + off * elem_size`.
- Inline raw element types: `int/i8/i16/u8/u16/i32/u32/f32`; `i32/u32/f32` reads
  reuse `small_free2` or young bump allocation for 2-cell numeric objects, writes
  unpack matching types; `i64/u64/f64`, wide x64 index and error edges use cold
  helper.
- Native fast recursive entry: qualifying raw self-recursive functions use
  register arguments and native slot array, no per-level VM frame; 80 B native
  frame replaces old VM frame+prologue; self-call directly `BL`, reading latest
  wrapper from root slot; any slow edge materializes full VM frame through
  `tj_rt_fast_deopt`.

### 7.7 Helper Table

| Helper | Trigger | May GC / change stack |
| --- | --- | --- |
| `tj_rt_call(vm,fid,base,argc)` | user function call | yes (new frame) |
| `tj_rt_builtin(vm,bid,base,argc)` | builtin call | yes (`append`/`str`/`typeof` allocate) |
| `tj_rt_binop(vm,op,a,b)` | non-int arithmetic/comparison, overflow error, string concat | string concat allocates and may grow stack |
| `tj_rt_neg(vm,a)` | non-int or overflowing unary neg | error only |
| `tj_rt_not(a)` | logical not | no |
| `tj_rt_make_array(vm,base,count)` | `OP_ARRAY` | allocates, may GC |
| `tj_rt_make_object(vm,base,pairs)` | `OP_OBJ` | allocates, may GC |
| `tj_rt_getidx/setidx` | array index | no |
| `tj_rt_getprop/setprop` | object property | no |
| `tj_rt_fast_push_root(vm,wrapper)` | grow fast boundary root-slot stack when full | may grow stack |
| `tj_rt_fast_deopt(vm,fid,pc,slots,nregs,root)` | fast body cold/error edge materializes VM frame | yes (may continue running arbitrary code) |

Because ARM64 C ABI callee-saved `x19..x28` survive helper calls and `x20` is
derived from `vm->stack`, all helpers that may change the stack array uniformly
reload `x20` on return. This is a correctness-first conservative rule.

## 8. Network Support

`src/net.c` only provides low-level non-blocking I/O and event multiplexing:

- All sockets set `O_NONBLOCK`; after listen/connect/accept set `TCP_NODELAY` and
  `SO_NOSIGPIPE` when supported;
- `net_watch(fd, events)` maintains fd-indexed `uint8_t` interest table; on macOS
  kqueue adds/removes `EVFILT_READ/EVFILT_WRITE`; on Linux epoll
  `EPOLL_CTL_ADD/MOD/DEL`;
- `net_wait(timeout_ms)` writes ready events into reusable `TjNetReady` array;
  `net_ready(i)` returns packed int `(fd << 2) | events` without GC heap object;
- `sock_read` reads up to 8 KiB and creates compact heap string; `sock_write`
  writes string bytes directly;
- Network buffers and kqueue/epoll fds live in C heap/kernel, not GC heap;
  `tracked_allocation_bytes` excludes them; peak RSS includes resident pages.

## 9. Memory Statistics Definitions

`--json` fields and meanings:

- `program.used_bytes` / `program.capacity_bytes`: bytecode, constant
  descriptors, string blob, names, key table, function metadata, runtime const
  slots; buffers are trimmed to exact length after compile, so usually equal.
- `jit.code_bytes`: native code currently used by VM (including OSR stub, local
  stubs and cached shared main-function code).
- `jit.arena_used_bytes`: local `JitChunk` 8-byte-aligned usage;
  `jit.mapped_bytes`: local page-granularity mapping; `jit.shared_bytes`: shared
  JIT blob `MAP_SHARED` mapping; `jit.cache_hits/misses/puts`: JIT code cache
  counts.
- `stack.capacity_bytes` / `peak_bytes`: value stack current capacity and observed
  peak (4 B/slot); `jit_saved_frame_bytes = jit_depth_peak * 32` is only an
  estimate of generated-code saved register frames, excluding host C helper
  stack.
- `heap.used_bytes` / `live_words` / `objects`: current heap high-water mark
  (including internal free blocks), live cells after last GC, live object count
  in current heap (skipping `HJ_FREE`); `peak_capacity_bytes` /
  `peak_used_bytes` are historical peaks; `gc_aux_peak_bytes` is peak capacity of
  reused GC auxiliary buffers (free list + mark worklist + forwarding table only
  grown on fallback compaction).
- `totals.tracked_allocation_bytes`: program capacity + private JIT page map +
  shared JIT map + chunk metadata + value stack capacity + heap capacity + `VM`
  struct. Excludes OS/malloc internal fragmentation and host C stack; in
  multi-process scenarios shared-page RSS should be interpreted with OS PSS/
  first-touch semantics.

## 10. Why No Handle Table?

Storing handles (indices) avoids rewriting all references when GC moves objects,
but needs:

- one handle table entry per object (at least 4 B);
- handle table growth/free management;
- an extra indirection on every heap access.

TinyJIT puts the cell offset directly in the 29-bit payload, so heap access is one
step `heap[cell]`; default non-moving mark-sweep needs no reference updates at
all, and only fragmentation fallback compaction scans and rewrites stacks,
constant slots and all object fields. Heap objects are usually much larger than a
4 B handle, and root sets are small (value stack + constant slots), so direct
offsets use less memory and are faster.

## 11. Known Tradeoffs and Extension Directions

- **Integer range**: default `int` keeps 29-bit inline fast path;
  `i8/i16/i32/i64/u8/u16/u32/u64` and `f32/f64` are provided as separate types;
  wide numeric values allocate compact heap objects on demand while keeping every
  value slot 4 B.
- **Fixed arrays/objects**: `append` returns a new array; ordinary objects, class
  instances and module objects place all known fields/methods into packed layout
  at creation, avoiding in-place resize or per-object capacity. Temporary objects
  from destructuring/spread remain ordinary compact arrays/objects; general
  dynamic key collections use map/resize.
- **Raw memory lifetime**: `raw_alloc` / `raw_slice_from_address` underlying
  memory is managed by host allocator/FFI; GC does not reclaim it; each wrapper is
  only 4 cells, no extra allocator header. Suitable for FFI buffers, arenas and
  large raw buffers; no borrow checking, auto-free or alias invalidation tracking;
  must not point to movable/reclaimable GC heap objects.
- **Lightweight JIT register allocation**: canonical state remains in 4 B VM
  slots (OSR/GC/deopt need no stack maps); only block-local intervals use
  caller-saved `x9..x15`, cross-call hot values used >= 8 times use `x25..x28`;
  cost is remaining slot load/store and larger code than a full SSA register JIT.
- **Code pages not reclaimed**: each function compiles at most once; programs
  loading many one-shot hot functions in phases could add code-page GC or
  generational code regions.
- **Portable JIT**: only ARM64 implemented; x86-64 needs a new encoder/translator
  while runtime helpers, GC, OSR interfaces can reuse directly.
- **Concurrency**: coroutine/async/thread/spawn use single-thread cooperative
  fibers and lazy kqueue/epoll async event loop; GC, heap and code pages need no
  locks; `parallel for/foreach` outline safe bodies into worker-VM jobs on the
  per-VM pthread worker pool (atomic handles/raw addresses shared), while unsafe
  bodies fall back to deterministic sequential order. Shared-heap multithreading
  still needs per-thread VM or a stop-the-world protocol.

## 12. Inline Assembly and Concurrency Extensions

### 12.1 `asm("...")`

- Syntax is an expression: `asm("instructions", arg0, ...)`, up to 4 integer args.
- Arguments insert `i64` conversion at compile time; JIT directly loads args into
  `x0..x3`; after executing instructions `x0` becomes `i64` return via
  `tj_rt_asm_result`.
- Compiler in `src/asm.c` assembles supported ARM64 subset into
  `Program.asm_words`; bytecode uses 6-byte `OP_ASM`; JIT emits those 32-bit
  instructions directly when translating `OP_ASM`; interpreter executes same
  subset with a register simulator.
- Allowed registers only `x0..x17`; `x18..x30`/`sp`/`xzr`, memory access and
  branches forbidden, protecting JIT-reserved `x19=vm`, `x20=regs`, `x21=frame`.

### 12.2 Concurrency

Detailed design, memory cost and limits: [docs/CONCURRENCY.md](CONCURRENCY.md).
Current implementation:

- `coroutine`/`yield`, `async`/`await`, `thread`/`spawn`/`join` share cooperative
  fibers; `async fn` calls automatically enter ready queue, driven by
  kqueue (macOS)/epoll (Linux) event loop, supporting task/timer/fd waits,
  `await_all`/`await_any`/`await_timeout`, cascading cancel, error rethrow/
  deadlock detection and automatic drain at program end;
- Scheduler ready ring, backend fd, fd watch table, event buffer are all lazily
  allocated; with no async used there is almost zero extra resident memory;
- Each fiber has independent 4 B value stack, exception handler stack and 64 KiB
  `ucontext` C stack (completed stacks return to a bounded per-VM pool of up to 4);
  switching saves/restores VM stack/sp/cur_fn/depth/jit_depth/exception state;
- In async tasks, `sleep_ms`, socket/HTTP (incl. curl fallback), `fd_read/fd_write`,
  child-process capture and exit waits, pthread completion and `mutex_lock`/
  `cond_wait` suspend the current task onto the event loop; child exit uses Linux
  `pidfd_open`/macOS `EVFILT_PROC`; pthread/async sync uses per-VM lazily created
  self-pipe; DNS and filesystem APIs remain synchronous boundaries;
- GC roots current fiber, caller chain, ready queue, fibers waiting on task/timer/
  fd, wait targets and reachable `HJ_FIBER` handles' value stacks/results/errors,
  reclaiming unreachable fiber resources; `--stats`/`--json` count live fibers,
  native C stacks and independent value stacks in totals;
- async/coroutine/thread functions set `F_COROUTINE | F_JIT_DISABLED` and run in
  interpreter; ordinary functions inside fibers can still JIT; JIT direct-call
  path explicitly excludes coroutine targets;
- Functions with default parameters, variadics, closures, exceptions, module
  globals or coroutine marker disable JIT or fall back on translation failure;
  ordinary functions can still JIT;
- `parallel for`/`parallel foreach` dispatch parallel-safe bodies to isolated
  worker-VM jobs through the pthread worker pool and fall back to deterministic
  sequential execution otherwise. POSIX child process API remains for
  process-level isolation/multi-core.

### 12.3 Syntax and Semantic Extensions

New syntax is implemented in `src/compiler.c` lexer/AST/bytecode compiler, runtime
in `src/vm.c`/`src/heap.c`, keeping zero third-party dependencies:

- Control flow: `for (init; cond; update)`, `foreach (x in seq)`, `for (x in seq)`,
  `break`/`continue`;
- Functions: lambda, first-class functions, closures (`HJ_CLOSURE` capture
  environment), default parameters (`TJ_MISSING` sentinel), `...rest` variadics,
  destructuring params, `...spread` call/array/object spread;
- Exceptions: per-fiber `jmp_buf` handler stack, `try`/`catch`/`throw`,
  `return`/`break`/`continue` auto-pop;
- Types and objects: always-on compile-time mandatory static type checking/
  inference pass (runs after parse, before scalar replacement, temporary arena
  freed after compile, zero runtime memory; see `docs/LANGUAGE.md` 9.1.1 or
  `docs/AGENT_SPEC.md`), `type` aliases, `struct`/`class`/`new`, runtime field/
  param/return check fallback, hidden `__class` field; `T[]` array type supports
  struct/class (`Point[]`, `struct Point[]`, `Point[][]`, `M.Item[]`), array
  annotations recursively check element types;
- Modules: `module`/`namespace` (including dotted nesting) create compact runtime
  objects, module fields/functions accessed via closures and global slots; CLI/
  compiler preprocessing `import` (relative paths, nesting, module wrapping,
  `export` prefix); Phase 1 (`src/imports.c`) caches raw source, context-
  independent expanded source, dependency graph and path resolution keyed by
  canonical path + `dev/ino/size/mtime/ctime` fingerprint, Zygote parent preload
  shared by fork COW; Phase 2 (`src/module_cache.c`) serializes read-only
  `Program` data into versioned `ModuleArtifact` v4 (header prestores
  `jit_program_hash`; `TjFunc` 24 B read-only view, runtime state in per-VM
  sparse `func_rt_map` + `TjFuncRuntime`/feedback pool), served by standalone Unix
  socket daemon (`poll` multiplex + persistent connections + async fork compile
  child + `--cache-compile-jobs` + singleflight + optional `--cache-dir`
  persistent artifacts), delivered via shared fd + `mmap(MAP_SHARED)`, supporting
  transitive dependency cascading invalidation, LRU and hit/miss/compiled/
  invalidated/evicted/bytes metrics; same daemon implements Scheme C `JITB`
  shared JIT native-code cache keyed by architecture/compiler version/ABI
  signature/program hash/feedback signature/fid/OSR offset caching PIC machine
  code, relocation and deopt/GC-root metadata; see `docs/MODULE_CACHE.md`;
  compile AST uses compact layout (`Expr` 32 B, `Stmt` 40 B) and one-shot daemon
  compile child disables Phase 1 source/expanded cache;
- Regex: `/pattern/flags` literal stored as `HJ_REGEX`; POSIX regex compiled and
  freed per call, no resident cache;
- Typed arrays: `int_array`, `i8/i16/i32/i64_array`, `u8/u16/u32/u64_array`,
  `f32/f64_array`, `byte_array` and explicit-width aliases; elements stored
  contiguously at raw width in one `HJ_TYPED_ARRAY` heap object, supporting
  index read/write/range checks, copy construction, `len`, `foreach`, `append`,
  `seq_slice`, spread, JSON/print and type annotations; JIT `GETIDX/SETIDX`
  inline fast paths for u8/i8/u16/i16, 2-cell heap numeric inline allocation for
  i32/u32/f32; other widths use helpers for semantic consistency. Guarded loop
  specialization also supports these typed array kinds and up to four roots'
  base/len/kind hoisting;
- Raw memory: `raw_ptr<T>` / `raw_slice<T>` (exact aliases
  `raw_memory_ptr<T>` / `raw_memory_slice<T>`), `T` restricted to concrete numeric
  types; `raw_alloc<T>` uses zeroed host (`calloc`/large anonymous `mmap`) non-GC memory,
  `raw_ptr_of`/`raw_slice_of`/`raw_ptr_from_address`/`raw_slice_from_address`/
  `raw_address`/`raw_free_memory` provide view conversion, address interop and
  manual free. `raw_slice` supports bounds-checked indexing, `len`, `foreach`,
  `seq_get(_opt)`; `raw_ptr` supports unchecked indexing, element-scaled
  `+/- int`, address equality. FFI `ptr` params/fields directly accept raw values;
  JIT `GETIDX/SETIDX` inline fast paths for `int/i8/i16/u8/u16/i32/u32/f32` raw
  elements (raw marker/kind/non-negative tag-0 index/non-null address/slice bounds
  guard + direct load/store, 2-cell types inline allocation), other widths/
  negative/wide indices and error edges use shared cold helpers; guarded loop
  specialization supports raw_ptr/raw_slice feedback and hoists base/len;
  function entry can hoist raw wrapper decode (`x22/w23/w24`);
  `(p + off)[idx]` fuses eliminating temporary wrapper allocation; pointer
  arithmetic/comparison still use helpers; `len(raw_slice)` inlines header count,
  `len(raw_ptr)` falls back to helper to keep identical error.
