# preview_1: Memory-First Advanced JIT / Runtime Optimizations

`preview_1` is an experimental refactoring branch of TinyJIT. Its goal is to add
the following capabilities **without increasing native frame size, introducing
large persistent metadata, or adding heap object headers**:

1. Cold paths fully moved out of hot function bodies + cross-function shared
   cold-path stubs.
2. Persistent type feedback + guarded loop specialization / deopt + bounds/kind
   hoisting.
3. Complete SSA IR + linear-scan register allocation (temporary IR, freed after
   compilation).
4. Escape analysis / scalar replacement (AST-level, reusing zero heap slots).
5. Young-generation (copying nursery) GC + adaptive large-heap strategy.
6. Non-GC raw memory `raw_ptr<T>` / `raw_slice<T>` (aliases
   `raw_memory_ptr<T>` / `raw_memory_slice<T>`); wrapper is only 4 cells;
   underlying `calloc` memory is outside the GC heap; raw type feedback / loop
   specialization, entry wrapper decode hoisting and `(p + off)[idx]` fusion.
7. Two-level module cache: Phase 1 in-process/Zygote-parent stat-validated cache
   for raw source/expanded source/path resolution; Phase 2 standalone cache
   daemon + versioned `ModuleArtifact` + shared fd/mmap + dependency-graph
   cascading invalidation + LRU/permissions/metrics; plus Scheme C shared JIT
   native-code cache (PIC machine code + relocation/deopt/GC-root metadata +
   shared executable mmap). See [docs/MODULE_CACHE.md](MODULE_CACHE.md).
8. Latest optimization pass: unboxed native-int fast entry and block-local slot
   caching for recursive `raw_ptr<int>`/`raw_slice<int>` code; compact header-key
   fixed-shape 1–2 field objects (8 B/12 B); reusable pthread worker pool with
   true parallel loop dispatch (safe bodies) and bounded fiber C-stack pooling;
   disk-persistent JIT native blobs (`.tjmb`) plus `--jit-warmup`; JSON fast
   string/int paths, HTTP/1.1 keep-alive connection pooling, and FFI small-string
   argument buffers.

## 1. Cold Path Separation and Shared Stubs

Hot code keeps only fast paths. Every check that can fail (array/typed-array
kind, element kind, index bounds, object shape, numeric tag/overflow, stack
growth, helper calls, etc.) now emits only a short branch to
`b.cond`/`cbnz`; all failure paths are emitted in the **cold section** after the
function epilogue (and OSR entry), jumping back to the next bytecode via
`fixup_bc`.

Shared stubs live in the VM:

```c
void *cold_stubs[TJ_COLD_STUB_COUNT];
```

They are lazily generated on first need and shared by all JIT functions:

* C helper calls for `tj_rt_getidx/setidx/getprop/setprop/binop/neg/builtin/call/...`;
* `TJ_COLD_CALL_INDIRECT`: saves/restores `x9..x15`, calls a numeric stub through
  `x17`;
* After a call returns, recompute `x20` from `vm->stack + x21`, avoiding a stale
  pointer if a C helper grows the value stack or triggers GC;
* Cold paths write still-live allocated registers `x9..x15` back to their VM slots
  (GC root synchronization), then reload from slots after the helper returns; hot
  paths do none of these saves/restores.

Hot function bodies therefore contain no slow-path instructions, and cold stubs
are truly shared across functions.

## 2. Persistent Type Feedback + Guarded Loop Specialization / Deopt

### 2.1 First-Level Feedback Table

`VM->func_feedback` is an on-demand `nfuncs` pointer table. A function allocates a
`code_len`-byte feedback table only after reaching the warmup threshold
(`max(1, jit_threshold/2)`). With default threshold 64, a cold loop (e.g. 10
iterations) keeps **0 B feedback, 0 B JIT**. Each bytecode site uses 1 byte:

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

The interpreter updates feedback at hot `GETIDX/SETIDX/PROP/BINOP` executions;
feedback persists for the function's VM lifetime, reusable by OSR/subsequent
compilation, freed when the VM is destroyed. Reported `feedback_bytes` /
`feedback_funcs` account for this memory.

`raw_ptr` / `raw_slice` wrappers reuse the `HJ_TYPED_ARRAY` header but use
`0x200/0x300 + TjNumKind` raw markers. Feedback classifies them as
`0x50 | kind` / `0x60 | kind` (`TJ_FB_RAW_PTR_BASE` /
`TJ_FB_RAW_SLICE_BASE`); `OP_ADD/SUB` raw_ptr pointer arithmetic feedback is also
`0x50 | kind`. This feedback enters guarded loop specialization and function
entry hoisting rather than falling into `TJ_FB_OTHER`.

### 2.2 Guarded Loop Specialization

Before JIT compilation, scan bytecode CFG and choose the **outermost** loop
matching:

* Range contains only safely specializable opcodes (constants/MOV/integer
  arithmetic/branches/GETIDX/SETIDX);
* Each `GETIDX/SETIDX` site has definite feedback: `HJ_ARRAY`, `i8/i16/i32/u8/
  u16/u32/f32` typed array (2-cell numeric inline allocation supported), or
  raw_ptr/raw_slice + `int/i8/i16/u8/u16/i32/u32/f32` elements;
* Array registers trace back to an invariant root not written inside the loop
  (MOV copy chains allowed);
* Up to 4 distinct root arrays: first two bases/lengths use `x13/w14`, `x15/w16`;
  third root base uses `x17` (length written to 16 B spill area at function
  frame tail when needed); fourth root base/len both go to that spill area;
* No external jump enters the middle of the loop body.

Generate one-time guards at the loop header:

* Validate heap tag, array kind / typed element kind / raw marker + element kind,
  non-null address;
* Hoist base data pointers (raw uses 64-bit bare address) to `x13/x15`, lengths
  to `w14/w16`; third root base to `x17` (length to spill area when needed);
  fourth root base/len to the 16 B spill area at loop function frame tail;
* Guard failure goes directly to a cold deopt block.

`GETIDX/SETIDX` in the loop body become bounds-checked direct load/store; loop
backedges jump directly to the body entry after guards, not re-running guards.
Typed-array inner `flags[j]=1` loops and outer `flags[i]==0` loops are both
covered by the same outermost specialization. Comparisons also have small-u8 vs int29
fast paths. For raw `i32/u32/f32` elements, specialized loop reads directly reuse
`small_free2` or young bump allocation for 2-cell numeric objects instead of
entering the cold helper every time.

### 2.3 Deopt

Every possibly failing guard points to a shared cold deopt block:
`tj_rt_deopt(vm, fid, pc_rel, frame_base)` directly continues execution with
`interp_exec_at()` from the corresponding bytecode PC on the current JIT frame's
VM slots; when it returns, the JIT epilogue returns the result. Because the
translator always writes each bytecode result into its canonical VM slot, deopt
points need no extra register/stack maps. Test `39_loop_specialization.tj` covers:

* Loop header guard failure (typed array -> normal array);
* In-body SETIDX guard failure (float written to u8, requiring interpreter
  conversion).

## 3. Complete SSA IR + Register Allocation

New `src/ir.h` / `src/ir.c`:

* Build CFG/basic blocks from bytecode; compute reachability, iterative dominator
  sets, idom, dominator tree, dominance frontier;
* Full SSA construction: insert phi for each bytecode variable at join blocks,
  DFS-rename defs/uses along dominator tree and fill phi incoming;
* Every compiled JIT function passes through IR construction (`jit_ir_funcs` /
  `jit_ir_values` stats); `--dump-ir` prints SSA IR and register allocation events;
* IR is **compile-time temporary memory**, freed immediately after installing
  code; no IR structures are retained at runtime.

Register allocation is memory-first:

* Prefer caller-saved `w9..w15` (7 registers); intervals crossing `OP_CALL` with
  source use count >= 8 use callee-saved `x25..x28` (4 registers), saved/restored
  in prologue/epilogue according to actual use, expanding the original fixed 32 B
  native frame on demand;
* Spill slots allocate no new stack space: reuse existing 4 B VM frame slots
  (also known GC roots);
* Compute SSA value live intervals per basic block and linear-scan by start;
  conflicting intervals or pressure overflow stay in canonical VM slots;
* Before/after direct/indirect `OP_CALL`, spill/reload live IR registers (calls
  can only guarantee GC visibility and C-helper safety through slots);
  ARRAY/OBJ/CLOSURE/ASM/CALLV/CALLVA/GETCAP/SETCAP/GETGLOBAL/SETGLOBAL and loop
  specialization regions remain barriers;
* Identity (`return x`) and constant (`return const`) leaf functions inline at
  call sites without VM/native frames; ordinary self-recursive/static direct calls
  still build a 4 B VM callee frame but use paired `STP W` for nil-fill, halving
  nil-fill instructions; qualifying simple raw self-recursive functions further
  use **native fast recursive entry** (see 5.2) with no VM frame;
* A static "skip nil-fill" analysis is disabled: uninitialized callee slots
  `< vm->sp` are still treated as GC roots and could retain stale heap references;
  conservative nil-fill is kept;
* All `x9..x15` are written back to home slots by cold blocks before cold helper
  calls and reloaded after return (GC can move heap objects; heap refs in
  registers must be visible to GC and updated);
* If IR construction fails, safely fall back to the pure-slot path.

## 4. Escape Analysis / Scalar Replacement

Add a conservative escape analysis + scalar replacement pass at AST stage:

* Handle only `let p = {k0:v0, k1:v1, ...};` (no spread, no type annotation,
  non-empty fields);
* Require `p` to have **no duplicate declaration/shadowing** in the entire
  function (including nested lambdas), and not be captured by lambdas;
* Every use of `p` may only be:
  * `p.k` read (k must exist in object shape);
  * `p.k = expr` assignment target;
* Any bare `p`, `let t = p`, passing as argument/return/array element, `p[k]`,
  missing field access, `p` as method callee, rebinding `p`, `typeof p`, etc.
  abandons replacement;
* After replacement each field becomes an independent local scalar, field
  initializer expressions keeping original evaluation order;
* Because only ordinary 4 B local slots hold fields, **no heap object is
  allocated**, benefiting interpreter and JIT, and GC scanning automatically
  covers these slots.

`tests/cases/40_scalar_replacement.tj` verifies local objects are eliminated while
escaping/aliased objects still use the heap. The 4 local objects of `obj_test`
in test 38 are also fully scalar-replaced.

## 5. Young-Generation GC + Adaptive Large-Heap Strategy

The young generation is the contiguous region at the top of the packed heap
`[gc_young_start, heap_used)`:

* Default nursery budget **8192 cells = 32 KiB**, existing with heap capacity
  only when needed; no extra semispace mapped;
* Minor GC:
  1. Mark only young-region objects reachable from roots (VM stack/const/globals/
     fibers/thrown, plus async scheduler ready/wait fibers, wait targets and
     fiber error/uncaught values) and old-object fields;
  2. Compact live young objects downward in place (`dst <= src` `memmove`);
  3. Rewrite references in roots, old-object fields and young-object fields;
* **No full forwarding table**: record one `(old_off,new_off)` checkpoint per
  >=64 old cells; relocate by forward scanning from the nearest checkpoint (at
  most 64 cells). Under a 32 KiB nursery the checkpoint upper bound is ~1.1 KB
  and GC aux peak ~1.4 KB;
* When live young exceeds half the nursery or after 8 consecutive minors, trigger
  a full sweep to complete promotion and reclaim old space; `heap_sweep_gc` marks
  all live objects old and resets the young start;
* Allocation prefers the old free list (including new **4-cell small_free4**
  fast list; the JIT hot path for 2-field objects pops from `small_free4`
  directly, avoiding heap growth by bypassing the free list); bump into the young
  region only when the free list is empty;
* **Adaptive strategy**: when old space is much larger than the nursery
  (> 16x nursery), scanning old space costs more than minor benefits; use the
  remaining heap capacity as the nursery bump region and let full sweep reclaim.
  Large-heap programs keep original memory bounds and speed, while small-heap
  programs (GC stress, short-lived objects) continuously
  perform true minor collections.

`--gc-end`/`tj_vm_collect()` still perform full sweep; JSON
`heap.gc_minor_count` reports minor count; `gc_aux_peak_bytes` includes
checkpoint table/work stack peaks.

### 5.1 Raw Memory and GC/JIT Boundaries

The underlying buffer of `raw_alloc<T>(n)` is zeroed host memory (`calloc`, or anonymous `mmap` for >= 256 KiB), outside
the packed heap:

* `raw_ptr<T>` / `raw_slice<T>` wrapper is fixed 4 cells = 16 B: header +
  `HJ_RAW_PTR_MARK(0x200)` / `HJ_RAW_SLICE_MARK(0x300) + TjNumKind` + 64-bit
  address;
* `object_word_count` skips raw markers as 4 cells; GC does not scan address
  fields; young-gen/compaction moves only the wrapper and updates references,
  never changing the underlying malloc address;
* No extra per-allocation GC header or handle table; GC does not free underlying
  memory automatically; callers must call `raw_free_memory` manually and ensure
  no double free/dangling alias use;
* Raw wrapper is fixed 4 cells; after GC sweep it enters the exact-size
  `small_free4` pool, and reallocation reuses it directly, skipping zero-fill
  that will be fully overwritten; temporary wrappers such as `(p + off)[idx]`
  are eliminated by raw fusion in JIT, avoiding heap allocation;
* `raw_slice` length lives in header count; `len()` inline matches runtime;
  `raw_ptr` count is always 0; JIT inline `len()` on raw_ptr marker routes to
  helper to raise the same `len() is not defined for raw_ptr` error;
* Raw `GETIDX/SETIDX` has dedicated JIT inline fast paths: recognizes
  `0x200/0x300 + kind` markers, supports `int/i8/i16/u8/u16/i32/u32/f32` eight
  inline element kinds; fast path checks non-null address, `raw_slice` bounds
  (`raw_ptr` skips bounds), non-negative tag-0 int index, reconstructs 64-bit
  address then loads/stores at width (int masks to 29-bit, i8/i16 sign-extend to
  tag 3 small-int, u8/u16 zero-extend); `i32/u32/f32` reads inline reuse
  `small_free2` or young bump to allocate a 2-cell numeric object, writes unpack
  matching int/HJ_I32/HJ_U32/HJ_F32 values directly; wide/negative index,
  `i64/u64/f64` elements, mismatched write types and all error edges fall back to
  `tj_rt_getidx`/`tj_rt_setidx` cold helpers. `p +/- int` and `p == q` still use
  cold helpers.

### 5.2 Raw JIT Specialization and Calling Convention

* **Raw type feedback**: `feedback_container_byte` recognizes raw_ptr/raw_slice
  and records `0x50|kind` / `0x60|kind`; `OP_ADD/SUB` raw_ptr pointer arithmetic
  feedback is `0x50|kind`.
* **Guarded loop specialization**: loop header guards validate raw marker, kind,
  non-null address and slice length, hoist 64-bit base to `x13/x15`, length to
  `w14/w16`; a third raw_ptr root base uses `x17`, roots beyond the register
  budget write base/len into the 16 B spill area at the current function frame
  tail, supporting up to four raw/typed-array loop roots; in-body raw
  `GETIDX/SETIDX` directly access `base + idx * scale`, guard failure goes to
  cold deopt; `i32/u32/f32` likewise use inline 2-cell allocation.
* **Function-entry raw wrapper decode hoisting**: for parameters not rewritten
  and with consistent raw feedback after MOV must-alias tracking, decode base
  once into `x22`, slice length into `w23`, valid into `w24`; in-body raw access
  reuses it, and on guard failure `w24=0` automatically uses ordinary cold
  helpers. Hoisting is allowed only when all calls in the function are direct
  self-recursion (any non-self/indirect call may call `raw_free_memory` through
  an alias and clear the wrapper, requiring per-access wrapper checks);
  `x22..x24` are saved/restored only when needed (8 B each), ordinary function
  native frames remain 32 B.
* **`(p + off)[idx]` fusion**: `analyze_raw_fuse` matches `OP_ADD tmp, raw_ptr,
  off` followed by single-use `GETIDX/SETIDX ..., tmp, idx` (tmp dies after the
  access and the second instruction is not a branch target); add 24 B scratch in
  the native frame (`base/off/kind/valid`) instead of calling
  `heap_make_raw_ptr` to construct a temporary wrapper on every access; access
  computes `base + (off + idx) * scale` directly. Cold fallback reconstructs
  temporary semantics with original `base + off * elem_size` before applying
  `idx`, preserving exact error-type/out-of-bounds/wide-index/allocation-failure
  behavior. `raw_slice` does not support `p + int`, so fusion only accepts
  raw_ptr markers.
* **Calling convention**: IR intervals crossing `OP_CALL` with uses >= 8 allocate
  to callee-saved `x25..x28` and spill/reload active registers around every
  direct call; identity/constant leaf functions inline at call sites; VM frame
  nil-fill uses paired `STP W` to write two slots (unsafe skip-nilfill disabled
  to keep GC roots safe).
* **Native fast recursive entry**: for simple functions with only forward
  branches, only direct self-recursion, unmodified raw parameters and all raw
  sites hoisted (element kind non-heap `int/i8/i16/u8/u16`), generate a separate
  fast native variant:
  - normal-ABI boundary thunk (64 B frame) decodes the raw wrapper once, validates
    other scalar args as non-heap, pushes one wrapper VM root slot (growing via
    `tj_rt_fast_push_root` when full), then calls the internal entry with register
    args;
  - internal entry ABI: `w0..w3 = args`, `x22/w23/w24 = raw base/len/valid`,
    `w25 = root slot`, `x20 = native slot array`; each native frame is only
    `16 + align16(nregs * 4)` B, no VM callee frame is
    built, self-calls directly `BL` the internal entry with `w0..w3`;
  - any cold/error/type-mismatch edge calls `tj_rt_fast_deopt`: materializes
    native slots into `vm->stack[root .. root+nregs)`, refreshes heap-tag slots
    (which can only be raw wrapper copies) from the latest wrapper in the root
    slot, then continues interpreting from the current bytecode PC; on return
    restores full ABI (boundary saves/restores `x19/x22/x23/x24/x25` as 64-bit);
  - `fast_qualify` uses forward may-alias dataflow to verify wrapper values are
    used only for MOV, hoisted GETIDX/SETIDX and self-call arg0; other uses,
    non-self calls or loops fall back to general JIT;

## 6. New Statistics and Diagnostics

New `--json` fields:

* `program.scalarized_objects`
* `jit.feedback_bytes` / `jit.feedback_funcs`
* `jit.loop_specs` / `jit.deopts`
* `jit.ir_funcs` / `jit.ir_values`
* `jit.fast_funcs` (number of functions with native fast recursive entry)
* `jit.shared_bytes` / `jit.cache_hits` / `jit.cache_misses` / `jit.cache_puts`
  (Scheme C shared JIT code mapping and cache metrics)
* `heap.gc_minor_count`
* `module_cache`: Phase 1 `enabled/hits/misses/raw_hits/raw_misses/
  expanded_hits/path_hits/evictions/entries/bytes/max_bytes`

`totals.tracked_allocation_bytes` now includes feedback tables. `--dump-ir` prints
each JIT-compiled function's SSA basic blocks, phis, instructions and register
allocation events.

## 7. Module Cache (Phase 1 / Phase 2)

* **Phase 1 (`src/imports.c`)**: keyed by `(canonical_path, dev, ino, size,
  mtime_ns, ctime_ns)`, caches raw source, context-independent expanded source
  and dependency graph, plus path resolution; expanded/path caches carry a
  `cwd + TJ_PATH` context so daemon requests across cwd/`TJ_PATH` never mix
  results. `--no-module-cache` disables it; default 16 MiB LRU. Zygote `--zygote`
  preload compiling top-level program fills the parent cache; forked children
  share through COW.
* **Phase 2 (`src/module_cache.c`)**: `ModuleArtifact` v4 (magic `TJMA`, header
  216 B, FNV-1a 64 blob hash, section 8-byte alignment) serializes `Program`
  bytecode/constants/strings/names/keys/asm/function metadata/extern/FFI
  structs/dependency paths; dependency records include stat and content hash;
  header stores dependency graph `graph_hash` and precomputed
  `jit_program_hash`. A standalone `--cache-daemon` maintains an in-memory
  artifact LRU (default 64 MiB) and passes shared fds via Unix socket protocol v1
  + `SCM_RIGHTS` (Linux `memfd_create`, macOS anonymous unlinked temp file);
  clients validate size/blob hash/header/dependency stats then
  `mmap(PROT_READ, MAP_SHARED)` a read-only `Program` view. Function metadata
  `TjFunc` is compacted to 24 B and the entire `funcs` array points directly at
  read-only mmap; runtime hotness, JIT entry, OSR offset and disable flags live in
  a per-VM sparse runtime side table (`func_rt_map` 4 B/function + a
  `TjFuncRuntime` pool only for hot functions); feedback also uses a 4 B/function
  map + sparse buffer array; never written into shared pages, never imports
  another process's addresses. Supports transitive-dependency cascading
  invalidation, `hit/miss/compiles/invalidations/evictions/bytes/entries/
  max_bytes` metrics, socket `0600` permissions and client fallback to local
  compile. Full protocol/limits in [docs/MODULE_CACHE.md](MODULE_CACHE.md).
* **Scheme C (shared JIT native code)**: daemon adds a `JITB` blob cache keyed by
  architecture/compiler version/ABI signature/program hash/feedback signature/
  `fid`/`osr_bc`; blob serializes PIC ARM64 machine code, helper/stub
  relocation, OSR entries, `nregs/frame_bytes/save_mask/hoist` and deopt/GC-root
  ABI version. JIT code no longer embeds absolute helper addresses in literal
  pools, loading indirectly from `VM.rt_helpers[]`; cold/numeric stubs are
  accessed via VM pointer tables and packed as `STPK` special `JITB`
  (`fid=UINT32_MAX`) cached in the daemon, published by the first client and
  directly mapped as shared executable stub packs by other clients. On hit the
  client validates key/blob hash/relocations, does
  `mmap(PROT_READ, MAP_SHARED)` then `mprotect(PROT_READ|PROT_EXEC)` to reuse
  shared machine code directly (falling back to local copy execution if the
  platform rejects it), and rebuilds per-VM stub references via relocations;
  supports `--cache-stats` `jit_*` metrics and JIT blob LRU eviction.
* **Phase 1/2 runtime optimization implementations**:
  * OSR waits for feedback completeness before threshold (at most delayed to 64
    backedges), avoiding premature compilation of short loops with incomplete
    specialization; call-entry hotness is still driven by `TjFuncRuntime.hot`;
  * The daemon parses/compiles/serializes large packages in a forked compile
    child; the parent keeps only shared fd and dependency metadata and calls
    `malloc_zone_pressure_relief`/`malloc_trim` after a miss;
  * The daemon uses single-threaded `poll` multiplexing; persistent connections
    are reusable without blocking other clients; IPC request strings use a
    daemon-reused `CacheRequestArena` (no per-request malloc/free);
  * Concurrent `JIT_GET` misses use daemon-side singleflight (`WAIT` status +
    client 1 ms retry), avoiding 30 clients duplicating the same JIT blob;
  * `TjFunc` 24 B read-only metadata + per-VM `TjFuncRuntime` side table, no side
    table when JIT disabled; raw wrappers reuse `small_free4` without zero-fill;
    typed-array loop specialization supports i32/u32/f32; raw/typed up to 4 roots.
  * **Phase A completed**: artifact header prestores `jit_program_hash`; client
    fetch path merged into one artifact validation (hash computed once, deps/open
    reuse validated header); JIT blob fetch/PUT removes duplicate `blob_hash`
    scans; default trusts same-user local daemon fd (validates header/ranges/deps
    stat without rescanning all 3.5 MB bytes), `--cache-verify` restores full
    hash validation; `TjFuncRuntime`/feedback changed to sparse map + pooling,
    reducing per-VM runtime metadata for 5000 functions from ~160 KB to ~40 KB
    (only hot functions allocate extra).
  * **Phase B completed**: cold-compile AST compaction (`Expr` 56->32 B, `Stmt`
    48->40 B; parse arena ~50 MB -> ~33 MB), daemon one-shot compile child
    disables Phase 1 source/expanded cache, reducing `--check` peak RSS on the
    5000-function package from 76.5 MiB to ~53.7 MiB; daemon uses **async compile
    child** (`poll` watches clients and job result fds concurrently), coalesces
    same-key requests as waiters, returns `WAIT` for different keys when
    `--cache-compile-jobs` is full and clients retry; new `--cache-dir`
    persistent artifacts (atomic write, 0600, dependency stat validation/
    invalidation), and `--compile-artifact OUT` / `--artifact FILE` offline
    precompile and direct execution.

## 8. Validation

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

The regression suite is now **57 positive cases + 72 error cases**, plus
`tests/test_module_cache.c` unit tests and Phase 1/Phase 2 integration tests in
`tests/run.sh`; on `arm64` it additionally asserts:

* Cold loops have 0 B JIT mapping and 0 B feedback;
* `39_loop_specialization` truly produces `loop_specs >= 1`, `deopts >= 1`,
  `ir_funcs >= 1`;
* `40_scalar_replacement` truly produces `scalarized_objects >= 2`;
* `49_raw_memory` covers `raw_ptr<T>`/`raw_slice<T>` and `raw_memory_*` aliases,
  `raw_alloc`/`raw_ptr_of`/`raw_slice_of`/`raw_ptr_from_address`/
  `raw_slice_from_address`/`raw_address`/`raw_free_memory`, pointer arithmetic
  and equality, slice bounds/null checks, address stability under GC pressure,
  hot JIT access and direct FFI `ptr` passing; raw error cases cover illegal
  element types, wrong lengths, `len(raw_ptr)`, non-integer index, wrong
  assignment and JSON serialization rejection;
* `50_raw_jit_fastpath` covers int/i8/i16/u8/u16 JIT inline raw reads/writes,
  negative value sign extension, raw_ptr negative index and u64 wide-index
  fallback, plus JIT raw_slice out-of-bounds/raw_ptr null error edges;
* `51_raw_jit_loop_2cell` covers raw int/i32/u32/f32 loop specialization, 2-cell
  numeric allocation and `loop_specs >= 1`;
* `52_raw_fused_ptr_arith` covers `(p + off)[idx]` fused reads/writes, negative
  offset+index, raw_ptr with raw_slice/negative-index fallback and cold scratch
  path (including heap bump full triggering `raw_scratch_get/set` regression);
* `53_call_conv_leaf` covers identity/constant leaf inlining and cross-call IR
  register allocation;
* `54_raw_loop_hoist_fallback` covers raw_ptr loop specialization, entry hoist
  guard failure returning `w24=0`, and deopt when dynamic raw kind changes;
* Error case `raw_hoist_free` covers raw parameter freed by `raw_free_memory`
  inside the function and then indexed again; must report same
  `raw_slice index out of bounds (length 0)` as interpreter, preventing entry
  hoist cache crossing wrapper invalidation (hoist disabled on non-self calls);
* `55_native_fast_recursive` covers raw_ptr/raw_slice recursive fast entry,
  1800-level deep recursion, boundary guard failure (raw_slice -> raw_ptr call)
  fallback to interpreter, `u8` small-int comparison triggering in-body deopt
  then continuing, and byte-identical raw_ptr/raw_slice output;
* `57_raw_loop_four_roots` covers four distinct raw root guarded loop
  specializations (including third/fourth root spill path);
  `58_typed_loop_i32_u32_f32` covers i32/u32/f32 typed-array loop copy and 2-cell
  numeric inline allocation;
* Error case `fast_native_slice_bounds` covers out-of-bounds raw_slice inside a
  deep fast recursive frame: JIT fast path deopts and materializes VM frame,
  interpreter throws the same `raw_slice index out of bounds (length 2)`;
* GC stress triggers both major and minor GC (`gc_minor_count > 0`);
* `--dump-ir`, JSON schema and imports smoke tests all pass;
* Module cache unit tests cover raw/expanded/path cache hits, stat invalidation,
  `TJ_PATH` context isolation, raw cache LRU, artifact serialize/open field
  comparison/bad version/hash rejection, dependency invalidation, daemon
  relative `cwd` fetch, hit/miss and cascading invalidation;
* Integration tests cover `--no-module-cache`, daemon socket `0600`, version/
  metrics, artifact-backed JIT/ASM/FFI, transitive dependency cascading
  invalidation, `TJ_PATH` switching, LRU eviction and recompilation, Zygote
  parent preload cache stats and auto local-compile fallback when
  `--cache-socket` is unavailable; verify shared JIT cache first miss/put,
  shared stub pack, second hit `shared_bytes > 0`, local arena decrease and
  byte-identical output; daemon sets `SO_RCVTIMEO/SO_SNDTIMEO` on accepted
  clients; while a persistent connection is held, a second client can
  concurrently STATS/JIT_GET, and a same-key second concurrent JIT_GET returns
  `WAIT`; unit tests verify `JITB` build/validate/bad key/hash/reloc rejection
  and JIT LRU;
* Phase A/B integration covers `--compile-artifact`/`--artifact` precompiled
  execution and corrupted artifact rejection; `--cache-dir` disk writes hit
  directly after daemon restart (`hits>=1, misses=0, compiles=0`), invalidation
  recompiles after dependency change; `--cache-verify` strict path; during async
  compile `STATS` responds within 0.5 s, same-key multi-client waiters coalesce,
  different packages complete via `WAIT`/retry under `--cache-compile-jobs 1`;
* UBSan build (`-O1 -fsanitize=undefined -fno-sanitize-recover=undefined`) all
  pass.
