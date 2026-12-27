# TinyJIT

A **minimal interpreted language + ARM64 native JIT + memory-first runtime**. It is
not meant to be a general-purpose scripting language; the goal is to push the
runtime memory required by a dynamic-language program close to its theoretical
minimum:

- Every language value is exactly **4 bytes** (a tagged 32-bit micro-value).
- Small integers are inline in the 4-byte value; wider integers and floats are
  stored on demand as compact 8 B (`i32`/`u32`/`f32`) or 12 B
  (`i64`/`u64`/`f64`) heap objects.
- The operand/local stack uses **4 bytes per slot**, with no per-frame heap
  allocation.
- Bytecode instructions are **1–6 bytes** each; constants, strings and function
  metadata are compactly deduplicated.
- Heap objects have no generic `malloc` header: array = `4 B header + 4 B/element`,
  object = `4 B header + 6 B/field`, string = `4 B header + raw bytes`, wide numeric
  object = `8 B` or `12 B`.
- The heap is one contiguous `uint32_t` cell array. By default it uses **non-moving
  mark-sweep GC + coalescing free lists**, falling back to in-place sliding
  compaction only under fragmentation.
- The JIT allocates executable memory only for functions/loops that actually get
  hot; cold loops have **0 bytes of JIT mapping**, and hot code is first-fit packed
  into shared 16 KiB pages.
- **Loop OSR** is supported: a long-running loop can enter compiled ARM64 code in
  the middle of interpreted execution without re-entering the function.
- **`preview_1` additions**: cold paths fully separated from hot function bodies
  with shared cold/std/numeric stub packs; persistent type feedback + guarded loop
  specialization/deopt (up to 4 raw/typed roots with base/len/kind hoisting);
  transient SSA IR + linear-scan register allocation (`x9..x15`, plus callee-saved
  `x25..x28` across calls); raw function-entry wrapper decode hoisting and
  `(p + off)[idx]` fusion; native fast recursive entry for raw self-recursive
  functions (register arguments + native slot arrays, no per-level VM frame); AST
  escape analysis/scalar replacement; copying young-generation GC (adaptive for
  very large heaps); read-only 24 B `TjFunc` + per-VM `TjFuncRuntime` side tables.
  See [docs/PREVIEW_1.md](docs/PREVIEW_1.md).

The implementation is dependency-free C11, about 10,000 lines: compiler, bytecode
interpreter, packed heap/GC, JSON/MD5, kqueue/epoll async event loop, a real
`async/await` task scheduler, and a handwritten ARM64 machine-code generator.
Design details: [docs/DESIGN.md](docs/DESIGN.md).

> For AI agents and tooling, use the complete English specification:
> [docs/AGENT_SPEC.md](docs/AGENT_SPEC.md). It covers the full grammar, type rules,
> runtime/CLI behavior, Zygote IPC wire protocol, cache daemon protocol, builtins,
> limitations and agent recipes in one document.

## Quick Start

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
make kmp5000-flow                # whole-flow: 30 clients x same KMP function (different inputs)
make ipc-cli                     # build only the tiny IPC client tinyjit-ipc-cli
```

Building and running `tj` needs only a C11 compiler. The statistical validation
scripts used by `make test` / `make bench` / `make binarytrees` / `make http-server`
/ `make merkletrees` / `make matrix` / `make nbody` / `make json-serde` / `make lru`
/ `make knucleotide` / `make kmp` / `make kmp500` / `make kmp5000` /
`make kmp5000-recompile` / `make kmp5000-flow` additionally use Python 3 (standard
library only).

`tj` supports:

```text
tj [options] file.tj
tj [options] -                 # read source from stdin

  --no-jit                     run only the compact bytecode interpreter
  --jit-threshold N            compile after N calls/loop backedges (default 64)
  --arg N                      pass integer args (repeatable), read via arg()/arg(i)
  --str-arg S                  pass a string arg, read via str_arg()
  --stats                      print a human-readable memory report to stderr
  --json                       print a JSON memory report to stderr
  --gc-end                     force compacting GC before the final report
  --dump-bytecode              disassemble bytecode
  --dump-jit                   list compiled functions, native code sizes and OSR entries
  --dump-ir                    print transient SSA IR and register-allocation events
  --check                      force type checking/inference and compile without running
  --zygote SOCKET              prewarm VM/modules and fork a child process per request
  --zygote-call SOCKET FN      submit one task call to a running Zygote server
  --cache-daemon SOCKET        start the artifact + shared JIT native-code cache daemon
  --cache-socket SOCKET        share artifacts and JIT native code via daemon (fallback local)
  --cache-stats SOCKET         query cache daemon metrics as JSON
  --cache-max-bytes N          max cached bytes (daemon default 64 MiB / Phase 1 default 16 MiB)
  --cache-dir DIR              persistent daemon artifact cache directory
  --cache-compile-jobs N       max concurrent daemon compile child processes (default 1)
  --cache-verify               force full artifact/blob hash verification on clients
  --compile-artifact OUT       precompile a source package to an artifact file
  --artifact FILE              run a precompiled artifact file directly
  --no-module-cache            disable the Phase 1 in-process source/expanded/path cache
```

Examples:

```sh
./tj --stats --gc-end bench/layout.tj
./tj --json --jit-threshold 4 tests/cases/06_osr_loop.tj >/dev/null
./tj --no-jit examples/fib.tj
```

### Zygote Mode (prewarmed parent + fork per task)

`--zygote SOCKET file.tj` starts a prewarmed parent process:

- It compiles and runs the top-level code of `file.tj` once (imports, module
  initialization, constant materialization and optional JIT warmup).
- The parent stays single-threaded and quiescent, handling only accept/reap.
- Each `--zygote-call` request forks a child process that inherits the VM, packed
  heap, module objects, constants, JIT code pages and already-loaded FFI libraries.
- A child triggers copy-on-write only when it modifies its own stack/heap/module
  state; it exits when the task ends, isolating crashes, leaks and mutable state.

```sh
# Terminal 1: top level only defines modules/functions (maybe one-time warmup)
./tj --jit-threshold 4 --zygote /tmp/tinyjit.sock tests/zygote_app.tj

# Terminal 2: submit a task; --arg/--str-arg are function arguments and also
# available through arg()/str_arg()
./tj --zygote-call /tmp/tinyjit.sock add_task --arg 5
./tj --zygote-call /tmp/tinyjit.sock echo_task --arg 2 --arg 3 --str-arg hello

# Shell-only agent hot path: standalone ultra-thin client (no VM/compiler, ~34 KB)
TINYJIT_SOCKET=/tmp/tinyjit.sock ./tinyjit-ipc-cli add_task --arg 5
./tinyjit-ipc-cli -s /tmp/tinyjit.sock echo_task --arg 2 --arg 3 --str-arg hello
```

A resident agent/supervisor should talk to the server directly over the Unix
domain socket (do not restart a `tj --zygote-call` client process for every task).
If an agent can only execute one shell command at a time, use the independently
built `tinyjit-ipc-cli`, which avoids loading the full `tj` compiler/VM/heap/JIT
code. On the current machine its median latency is about 0.68 ms faster than
`tj --zygote-call` (and still slower than a resident host's direct IPC at about
0.59 ms). The complete IPC protocol, persistent Python client example and
cross-language implementation guide are in
[docs/ZYGOTE_IPC.md](docs/ZYGOTE_IPC.md). Runnable examples are provided in
`examples/zygote_client.py`, `examples/agent_supervisor.py` (AI agent supervisor
start/cleanup example) and `examples/zygote_app.tj`; the `tinyjit-ipc-cli` startup
comparison is in [bench/IPC_CLI.md](bench/IPC_CLI.md).

Conventions and constraints:

- Top-level code runs once in the parent; tasks must enter through a named function
  specified by `--zygote-call SOCKET FUNCTION`.
- Function argument order is all `--arg` integers, then at most one optional
  `--str-arg` string.
- The child captures task `print` output and return value: the client prints task
  stdout first, then the non-`nil` return value.
- Task runtime errors produce a non-zero client exit code and an error message on
  stderr.
- Do not leave pthreads, network event loops, active fibers or child processes in
  the `--zygote` parent after preload (preload should be pure initialization with
  no active background threads). Children reset RNG, pthread lock/network state
  and close inherited unrelated fds.
- Zygote is currently POSIX/Unix-domain-socket only (macOS/Linux), not Windows.
- Every target task function must already be defined in the Program compiled when
  the server starts; this mode does not compile new task source at runtime.

### Module Cache (Phase 1 / Phase 2) and Shared JIT Code Cache (Scheme C)

Compile-time `import` uses two cache levels to reduce repeated disk reads, repeated
expansion and repeated compilation:

* **Phase 1 (in-process / Zygote parent)**: `src/imports.c` caches raw source,
  context-independent expanded source and path-resolution results keyed and
  validated by `(canonical_path, dev, ino, size, mtime_ns, ctime_ns)`. The Zygote
  `--zygote` preload phase caches common modules in the parent; forked children
  share them through copy-on-write.
* **Phase 2 (standalone cache daemon)**: `--cache-daemon SOCKET` keeps serializable
  `ModuleArtifact`s (bytecode/constants/names/function metadata/FFI/dependency
  graph) in memory, shares fds over a Unix socket with `SCM_RIGHTS`, and clients
  validate by blob hash + dependency stat then read directly via
  `mmap(PROT_READ, MAP_SHARED)`. `TjFunc` is a 24 B read-only view; JIT runtime
  state lives in per-VM sparse `TjFuncRuntime`/feedback side tables. The artifact
  header prestores `jit_program_hash`; clients validate once (trusting a local
  same-user daemon by default; `--cache-verify` forces full hash verification).
  It supports `--cache-dir` persistent cache, transitive-dependency cascading
  invalidation, LRU, versioning, socket `0600` permissions and
  hit/miss/compiled/... metrics. The daemon uses a single-threaded `poll`
  multiplexer + persistent connections + a reusable request arena + asynchronous
  forked compile children (`--cache-compile-jobs` controls concurrent memory
  budget).
* **Scheme C (shared JIT native code)**: the same daemon maintains a second-level
  `JITB` blob cache keyed by `(arch, compiler_version, ABI signature,
  program/bytecode hash, feedback signature, fid, osr_bc)`, caching
  position-independent ARM64 machine code + relocation/guard/deopt/GC-root
  metadata. After validation, clients map shared executable pages with
  `mmap(PROT_READ, MAP_SHARED)` + `mprotect(PROT_READ|PROT_EXEC)` (falling back to
  read-only blob copy execution if the platform disallows it), skipping duplicate
  JIT codegen and main-function executable-memory allocation. Cold/numeric stubs
  are packed into a special shared `STPK` blob. Concurrent misses are collapsed by
  daemon singleflight (`WAIT` retry), avoiding 30 clients recompiling the same
  function.

The cold compile path also tightens memory: `Expr` AST nodes 56 -> 32 B, `Stmt`
48 -> 40 B; the daemon's one-shot compile child disables the Phase 1 source/expanded
cache. The peak RSS of `--check` on the 5000-function KMP package dropped from
about 76.5 MiB to about 53.7 MiB. Optional precompile/persistent cache:

```sh
./tj --compile-artifact pkg.tjma app.tj   # offline precompile
./tj --artifact pkg.tjma                  # execute precompiled artifact
./tj --cache-daemon /tmp/tj.sock --cache-dir /var/tmp/tj-artifacts
```

```sh
# Start a resident artifact daemon
./tj --cache-daemon /tmp/tinyjit-cache.sock &

# Clients read the daemon artifact via mmap; fall back to local compile if absent
./tj --cache-socket /tmp/tinyjit-cache.sock app.tj
./tj --cache-socket /tmp/tinyjit-cache.sock --json app.tj

# Query daemon metrics
./tj --cache-stats /tmp/tinyjit-cache.sock
```

`--cache-stats` returns both `hits/misses/...` and
`jit_hits/jit_misses/jit_puts/jit_evictions/jit_bytes/jit_entries/jit_max_bytes`.
Full formats, protocol, security boundaries, metric fields and tests are in
[docs/MODULE_CACHE.md](docs/MODULE_CACHE.md).

## Language

The complete English specification for agents is [docs/AGENT_SPEC.md](docs/AGENT_SPEC.md).
The original detailed Chinese tutorial and grammar are in
[docs/LANGUAGE.md](docs/LANGUAGE.md).

TinyJIT is a small but complete dynamic language with **always-on mandatory static
type checking and type inference**: functions/recursion, `let`, assignment,
`if/else`, `while`, `for`, `foreach`, `break`/`continue`, arrays, objects,
strings, lambdas/closures/first-class functions, default/variadic parameters,
destructuring/spread, `try`/`catch`/`throw`, regex literals, `type`/`struct`/
`class`/type annotations (including `task<T>` / `coroutine<T>`),
`module`/`namespace`/`import`, cooperative `coroutine`/`yield`, a real event-loop
driven `async`/`await`, `thread`/`spawn`/`join`, and `parallel for`/`parallel
foreach`. Common integer and floating-point types, compact int/uint/float/byte
typed arrays, non-GC raw memory `raw_ptr<T>`/`raw_slice<T>` (aliases
`raw_memory_ptr<T>`/`raw_memory_slice<T>`) and extensive math builtins are also
available.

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

Top-level statements automatically form an entry function; ordinary `fn`s are
declared at top level or inside a `module`. Top-level functions are global names,
support forward calls and mutual recursion. Function values/anonymous functions
are created with `fn(x) { ... }` and can be passed as arguments, returned and
stored in object fields.

Top-level `let` bindings are local to the implicit entry function and are not
visible inside separately declared top-level `fn`s; pass values as arguments or
keep shared mutable state in a `module` object.

### Values

| Type | Encoding / storage | Notes |
| --- | --- | --- |
| `int` | tag 0 + low 29-bit two's complement | default fast integer; range `-268435456 .. 268435455`; overflow is a runtime error |
| `i8` / `i16` | tag 3 + inline 8/16-bit two's complement | 4 B, no heap object |
| `u8` / `u16` | tag 3 + inline 8/16-bit unsigned | 4 B, no heap object |
| `i32` / `u32` | tag 2 + 2-cell heap object | 8 B = 1 header + 1 32-bit payload |
| `i64` / `u64` | tag 2 + 3-cell heap object | 12 B = 1 header + 2 32-bit payloads |
| `f32` / `f64` | tag 2 + 2/3-cell heap object | IEEE-754 single/double, 8 B / 12 B |
| `nil` / `bool` | tag 1 + special id | `nil`, `false`, `true` |
| `string` | tag 2 + heap cell offset | immutable byte string; length may include `\0` |
| `array` | tag 2 + heap cell offset | fixed-length array; `a[i]` read/write; `append` returns a new array |
| `typed array` | tag 2 + heap cell offset | one compact numeric buffer with raw `i8/i16/i32/i64/u8/u16/u32/u64/f32/f64/int` elements (`byte_array` = `u8`, 1 B/element) |
| `raw_ptr<T>` / `raw_memory_ptr<T>` | tag 2 + 4-cell heap wrapper | 64-bit raw address only; memory from `calloc`/FFI, not GC-managed |
| `raw_slice<T>` / `raw_memory_slice<T>` | tag 2 + 4-cell heap wrapper | 64-bit raw address + length; bounds-checked indexing; non-GC memory |
| `object` | tag 2 + heap cell offset | fixed field set; `o.x` read/write; field keys become compile-time `u16` key ids |
| `regex` | tag 2 + heap cell offset | compact object holding pattern bytes and flags |
| `coroutine` | tag 2 + heap cell offset | 4 B handle to a cooperative fiber (not an OS thread handle) |

All values are `uint32_t`. There is no generic 8/16-byte boxed value; wide integers
and floats are stored as 8 B/12 B compact heap objects.

### Operators and Semantics

- Operators: `+ - * / % == != < <= > >= && || !`, unary `-`, parentheses.
- `+` adds two numbers or concatenates two strings; other types are an error.
- Integer arithmetic promotes by width: same signedness picks the wider type;
  mixing signed/unsigned promotes to a signed type that can hold both
  (e.g. `u8 + i8 -> i16`, `u32 + i32 -> i64`); mixing `u64` with signed integers
  needs an explicit conversion.
- Integer overflow and unsigned underflow are runtime errors; `/` truncates toward
  zero; `%` has the sign of the dividend (C semantics); integer divide/modulo by
  zero is an error.
- Floating-point follows IEEE-754: `f32` with `f32` stays `f32`; any `f64` operand
  promotes to `f64`; floating divide by zero yields `inf`/`nan`; floating `%` uses
  `fmod`.
- `==`/`!=` compare numbers by value across numeric types, strings by content, and
  arrays/objects by identity; floating `NaN` is not equal to itself.
- Only `nil` and `false` are falsy; `0`, empty strings, empty arrays and empty
  objects are truthy.
- `&&`/`||` short-circuit and normalize their result to `bool`.
- Decimal integers, `"..."` strings, escapes `\n \r \t \\ \" \0 \xHH`, `//` and
  `/* ... */` comments are supported.
- Numeric literals: plain decimal integers are `int`; suffix `i8 i16 i32 i64 u8
  u16 u32 u64` selects an integer type; float literals with a decimal point or
  exponent default to `f64`, and suffix `f32`/`f64` selects precision (e.g.
  `3.14f32`, `9000000000i64`, `18446744073709551615u64`).
- Local variables have block scope and shadowing. Closures capture a value
  snapshot at creation time; writes inside a closure update only that closure's
  own capture slot, not a shared mutable upvalue across closures.
- `for (init; cond; update)`, `for`/`foreach (x in iterable)`, `break`, `continue`
  are supported; `foreach` iterates arrays and strings, and `seq_get(seq, i)`
  returns an array element or a one-byte string for a string.
- Destructuring: `let [a, b = 2, ...rest] = arr;`, `let {x, y: z = 1, ...rest} = obj;`
  and function-parameter destructuring; arrays/objects/call arguments support
  `...spread`, user functions support default parameters and `...rest`.
- `try { ... } catch (e) { ... }` / catch without variable / `throw value;` are
  supported; runtime errors and explicit `throw` are distinct, and
  `return`/`break`/`continue` leaving `try` automatically pops the handler frame.
- Regex literals `/pattern/flags` (flags `i`, `g`, `m`) work with `regex_match`,
  `regex_search`, `regex_find`, `regex_index`, `regex_replace`, `regex_split`.

### Compact Typed Arrays (int / uint / float / byte)

An ordinary `array` stores a 4 B `TjValue` per element and is suited to arbitrary
mixed values; dense numeric buffers use typed arrays, which store elements
contiguously at raw width in one compact heap object (no per-element allocation):

| Constructor | Element type | Bytes/element | Notes |
| --- | --- | ---: | --- |
| `int_array(n[, fill])` | `int` (29-bit) | 4 B | read back as default `int` |
| `i8_array` / `i16_array` / `i32_array` / `i64_array` | signed integer | 1 / 2 / 4 / 8 B | assignment range-checked to target width |
| `u8_array` / `u16_array` / `u32_array` / `u64_array` | unsigned integer | 1 / 2 / 4 / 8 B | negative or out-of-range assignment errors |
| `f32_array` / `f64_array` | IEEE-754 float | 4 / 8 B | converted to f32/f64 on assignment |
| `byte_array(n[, fill])` | `u8` | **1 B** | alias of `u8_array`, ideal for bool/byte buffers |

Aliases: `uint_array` = `u32_array`, `float_array`/`double_array` = `f64_array`,
plus explicit-width names such as `int8_array`, `uint16_array`, `float32_array`,
`float64_array`.

```text
let flags = byte_array(1024);       // 1 KiB data, zero-filled by default
flags[7] = 1;
let a = i32_array([1, -2, 300000000]); // copy and convert from array initializer
let b = u8_array(4, 255);           // four 255s; fill defaults to 0 when omitted
let c = f64_array(2, 1.25);
let d = i64_array(u32_array([1, 2, 3])); // copy/convert between typed arrays
print(flags[7], len(a), a[2], c[0]);

// Type annotations and ordinary array checks also understand typed arrays
let x: byte_array = flags;
let y: array<u8> = flags;
```

Behavior:

- `len(a)` returns the element count; `a[i]` reads the corresponding numeric type
  (8/16-bit as inline small ints; `i32/u32/i64/u64/f32/f64` as compact numeric
  objects); `a[i] = value` range-checks and writes raw bytes.
- Supports `foreach`, `seq_get`, `seq_get_opt`, `append` (returns a new typed array
  of the same type), `seq_slice` (same-type slice), array spread/concatenation,
  `print`, `str`, `typeof` (returns the concrete type name such as `"u8_array"`)
  and `json_stringify` (emits a JSON array).
- Copy-constructible from a normal array, a string (by bytes) or another typed
  array; one argument is the element count, two arguments are `(count, fill)`.
- Type annotations can use `u8_array`, `byte_array`, `array<u8>`, etc.;
  `array<u8>` checks typed-array element type (ordinary arrays recursively check
  every element).
- Element reads/writes perform numeric conversion/range checks; JIT generates
  native fast paths for `GETIDX`/`SETIDX` on ordinary arrays and
  `byte_array`/`u8_array` (tag/kind/bounds guard + direct load/store); other widths
  and error paths fall back to runtime helpers.

Memory comparison: on `nsieve` input `12`, `byte_array(40,960,000)` holds about
39.06 MiB of data, reducing TinyJIT peak RSS from 158.0 MB with a general array to
40.8 MB; full comparison in [bench/NSIEVE.md](bench/NSIEVE.md).

### Raw Memory: `raw_ptr<T>` / `raw_slice<T>`

To bypass GC for a large buffer, pass pointers directly to C FFI, or manage
lifecycles manually, use the non-GC raw memory types. The long and short names are
exact aliases with identical compile and runtime cost:

```text
raw_ptr<T>      == raw_memory_ptr<T>       // 64-bit address only, no length
raw_slice<T>    == raw_memory_slice<T>     // 64-bit address + length
```

`T` must be a concrete numeric type: `int/i8/i16/i32/i64/u8/u16/u32/u64/f32/f64`
(including `type` aliases resolving to them). Other types are compile-time errors.

```text
let s: raw_slice<i32> = raw_alloc<i32>(4);   // calloc, zero-initialized, non-GC memory
s[0] = 10;
s[1] = -20;
s[2] = 300000000i32;
print(typeof(s), len(s), s[1]);              // raw_slice 4 -20

let p: raw_ptr<i32> = raw_ptr_of(s);
p[2] = 99;                                   // raw_ptr has no length and no bounds check
let p2: raw_ptr<i32> = p + 2;                // advance by element width (4 B)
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
raw_free_memory(s);                          // manual free; GC does not reclaim this
```

| Function | Behavior |
| --- | --- |
| `raw_alloc<T>(n)` | `calloc` `n` elements of `T`, zero-initialized; returns `raw_slice<T>` (`n >= 0`) |
| `raw_null<T>()` | returns `raw_ptr<T>` with address 0 |
| `raw_ptr_of(slice)` | `raw_slice<T>` -> `raw_ptr<T>` |
| `raw_slice_of(ptr, len)` | `raw_ptr<T>` + non-negative length -> `raw_slice<T>` |
| `raw_ptr_from_address<T>(addr)` | `u64`/integer address -> `raw_ptr<T>` (for FFI `ptr` results) |
| `raw_slice_from_address<T>(addr, len)` | address + length -> `raw_slice<T>` |
| `raw_address(raw)` | `raw_ptr`/`raw_slice` -> `u64` address |
| `raw_free_memory(raw)` | `free(addr)` and zero this wrapper's address; does not clear other aliases; double-free is UB |

Behavior and boundaries:

- `raw_ptr<T>` indexing `p[i]` has no length check, only null pointer/address
  overflow checks; supports `p +/- int` (scaled by element width) and `==`/`!=`
  (address and element type). `raw_slice<T>` indexing checks `0 <= i < len`, and
  supports `len`, `foreach`, `seq_get`/`seq_get_opt`. `len(raw_ptr)` and
  `foreach (p in raw_ptr)` are errors.
- The runtime wrapper itself is a 4-cell (16 B) GC heap object: `header`, raw marker
  (distinguishes ptr/slice and element width), 64-bit address. GC may move the
  wrapper but never rewrites the raw address inside. The underlying `raw_alloc`
  memory lives in the host `calloc` heap; GC does not scan, move or free it.
- **Point only to non-GC memory**: do not save addresses of ordinary arrays, typed
  arrays, objects or C structs into `raw_ptr`, because GC compaction/young-gen
  copying moves them. FFI `ptr` parameters and extern-struct `ptr` fields accept
  `raw_ptr`/`raw_slice` directly; a C-returned `ptr` is still `u64` and is
  converted with `raw_ptr_from_address<T>` / `raw_slice_from_address<T>`.
- `raw_free_memory` clears only the passed wrapper; aliases (`raw_ptr_of`/
  `raw_slice_of`, etc.) are not invalidated. Callers must free each address once
  and never access any alias afterward. Forgetting to free leaks memory.
- `raw_slice`'s `len` is only the declared view length; the actual accessible
  range of `raw_slice_of`/`raw_slice_from_address` is guaranteed by the caller;
  out-of-range access can crash or corrupt memory.
- Static type checking rejects mismatched element types such as `raw_slice<i32>`
  vs `raw_slice<i64>`; there is no implicit conversion. `append`, `seq_slice`,
  `array_concat` and `json_stringify` explicitly reject raw memory.
- `typeof` returns `"raw_ptr"`/`"raw_slice"`. In JIT, `raw_slice` `len()` reads
  the header count inline; `GETIDX`/`SETIDX` on `raw_ptr`/`raw_slice` with
  `int/i8/i16/u8/u16/i32/u32/f32` elements has inline fast paths (raw marker,
  element kind, non-negative tag-0 index, non-null address and `raw_slice` bounds
  guard + direct load/store; `i32/u32/f32` inline 2-cell numeric allocation); raw
  feedback feeds guarded loop specialization that hoists base/len, function entry
  can decode raw parameters once into `x22/w23/w24`, and `(p + off)[idx]` fuses to
  eliminate temporary raw_ptr wrapper allocation. Negative/wide indices,
  `i64/u64/f64` elements, pointer arithmetic and raw equality fall back to shared
  cold helpers with byte-identical interpreter semantics. When `pthread` copies
  raw arguments it copies the raw address value, not the underlying memory;
  cross-thread synchronization/lifetime is the caller's responsibility. After
  Zygote fork, parent/child address spaces are COW-independent; never treat a raw
  address as a cross-process shared pointer.

### Type Annotations, Struct and Class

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

- **Mandatory static type checking and inference (always on, no disable switch)**:
  after parsing and before scalar replacement/bytecode generation, the compiler
  runs a dedicated static type checking/inference pass. `--check`, normal runs and
  `--zygote` preload all use the same checks; type mismatches fail at compile time
  with `type error`.
  - Inference scope: unannotated `let`, loop/destructuring variables, array/object
    literals, function/lambda parameters (defaults and call-site iteration),
    unannotated function/method/constructor return values (multi-round fixed-point
    iteration), module variables, class field initializers, FFI constructors and
    `extern fn` signatures, plus `type` aliases, `struct`/`class`, `module`-
    qualified types.
  - Mandatory check scope: explicit annotations, assignment/array elements/object
    fields/class and FFI field writes, function and lambda arguments and return
    values, arithmetic/comparison/concatenation operands, integer indices,
    destructuring shapes, class member existence, common builtin argument types and
    return values, calls on non-function values, etc.
  - Annotation semantics preserve exact runtime matching with no implicit narrowing
    or conversion: for example `let x: i32 = 1;` is rejected at compile time
    (plain `1` is 29-bit `int`); write `1i32` or `i32(1)`.
  - Inferred numeric locals may widen across numeric kinds on reassignment (e.g.
    `let x = 0; x = i32(41) + 1i32;`) to match dynamic runtime assignment; non-
    numeric type conflicts are still rejected.
  - Dynamic boundaries stay progressively safe: explicit `any`, statically unknown
    internal types (dynamic objects/Maps, some OS/FFI pointer returns, unannotated
    parameters reused across types) remain dynamic values, with runtime
    `type_check` fallbacks at function entry, return, annotated `let` and fields.
  - **Zero runtime memory overhead**: type graphs, constraint tables and scopes are
    allocated in a temporary compile arena and freed immediately after checking;
    nothing is written to `Program`, VM or heap.
  - Annotation positions: `let x: T = ...`, function/lambda parameters and return
    values (`): T` or `-> T`), class/struct fields.
- Built-in type names: `any`, `number`, `float`, `int`, `i8/i16/i32/i64`,
  `u8/u16/u32/u64`, `f32/f64`, `bool`, `string`, `array`, `object`, `function`,
  `raw_ptr<T>`, `raw_slice<T>`, `nil`; `T[]` is an array with recursive element
  checks, `?T` allows `nil`. `array<T>` / `optional<T>`, `raw_ptr<T>`/
  `raw_memory_ptr<T>`, `raw_slice<T>`/`raw_memory_slice<T>` and typed-array type
  names such as `u8_array`/`byte_array`/`i32_array`/`f64_array` are also accepted.
- `type Name = Type;` is a compile-time alias producing no runtime heap object;
  aliases may reference types declared later.
- `struct` is a positionally constructed object; `class` supports field defaults,
  `init`/`constructor` initializer methods and `this` method calls. Constructed
  objects carry a hidden `__class` field for annotation checks. Both
  `new Name(...)` and `Name(...)` invoke the constructor.
- Struct/class arrays use `T[]`, e.g. `let pts: Point[] = [Point(1, 2)];`; the
  prefix forms `struct Point[]` / `class Point[]` are also accepted, along with
  nested arrays `Point[][]`, function parameters/returns, struct fields and module
  types `M.Item[]`. Array element annotations recursively verify `__class`; normal
  arrays store object references (each element is a separate compact heap object).
- Class objects, like ordinary objects, fix their field shape at creation time:
  fields and method names are placed into the object at construction, avoiding
  per-object dynamic key tables.

### Destructuring and Spread Examples

```text
let [a, b = 20, ...rest] = [1, 2, 3, 4];
let {x, y: renamed = 9, ...other} = {x: 5, w: 7};
fn add3(a, b, c) { return a + b + c; }
let args = [10, 20, 30];
print(add3(...args));       // 60
print([0, ...args, 40]);    // [0, 10, 20, 30, 40]
print({...{a: 1, b: 2}, b: 3, c: 4}); // {a: 1, b: 3, c: 4}
```

Default destructuring values are passed with a special `missing` sentinel; the
default branch is evaluated only when a default is explicitly provided. Object
rest/spread still yields packed `HJ_OBJECT` values and introduces no hash table.

### Lambdas, Closures and First-Class Functions

```text
fn make_adder(n) {
  return fn(x = 1) { return x + n; };
}
let add5 = make_adder(5);
fn apply(f, x) { return f(x); }
print(apply(add5, 3));      // 8
print(apply(sqrt, 16));     // 4
```

Function values are stored as `HJ_CLOSURE`: `[header env_count][fid][env0..envN]`,
still 4 B per slot; captured environments are allocated on the compact heap and
participate in GC/compaction. Named functions can be passed as values and builtins
can be called as function values. Default/variadic parameters, closures and
functions depending on new opcodes fall back to the interpreter in JIT while
preserving semantics.

### Modules, Namespaces and Import

```text
// lib.tj
export fn add(a, b) { return a + b; }
export let base = 10;

// main.tj
import "lib.tj" as Lib;
print(Lib.add(1, 2));
import { add as plus } from "lib.tj";
import * as Helpers from "sub/helper.tj";
let lib2 = import("lib.tj");        // compile-time-resolved literal import()
let lib3 = import("sub/helper.tj");

module Math {
  let base = 10;
  fn add(a, b = 2) { return a + b + base; }
  namespace Deep { fn square(x) { return x * x; } }
}
print(Math.add(1), Math.Deep.square(5));
```

- `module Name { ... }` / `namespace Name { ... }` creates a compact runtime
  object; internal `let`s become object fields and `fn`s become closures capturing
  the module object, so module state is mutable and visible to module functions.
  Module objects are also registered in VM global slots; other top-level functions
  can access them as `Module.name`.
- Dotted namespace nesting `module A.B { ... }` is supported.
- `import "path.tj";` includes source; `import "path.tj" as M;`, `import M from
  "path.tj";`, `import * as M from "path.tj";` and `import { a, b as c } from
  "path.tj";` all work.
- Literal `import("path.tj")` resolves to a module value at compile time;
  non-literal dynamic paths are compile-time errors (single Program, no runtime
  compiler in the minimal memory model).
- `tj_compile()` / `tj_compile_ex()`, CLI file mode and stdin mode share the same
  import expansion; relative paths resolve against the current source file (cwd
  for stdin), with nested imports and `export` supported.
- Bare package names resolve via `:`-separated `TJ_PATH` directories, `stdlib/`,
  then `stdlib/` next to the executable. `std/fs`, `std/os`, `std/path`,
  `std/http`, `std/url`, `std/time`, `std/crypto`, `std/json`, `std/map`,
  `std/net`, `std/kmp` ship with the repository.

### Dynamic Objects and Map

```text
let k = "answer";
let x = 5, y = 6;
let o = { x, y, [k]: 42, "static": true };
o["extra"] = 7;
print(o.x, o[k], o["extra"], len(o));

let m = map("a", 1);           // dynamic-key Map / dictionary
map_set(m, "b", 2);
print(map_get(m, "b"), map_has(m, "a"), map_keys(m));
let merged = {...o, ...m, c: 3};
```

- Object literals with computed properties `[expr]: value` and `map(...)` use
  `HJ_MAP`: a 3-cell header + a backing array for arbitrary dynamic add/delete;
  string keys compare by content, numeric keys by numeric value.
- Without detected dynamic string-key access, purely static `{x, y}` / `{a: 1}`
  literals stay compact fixed `HJ_OBJECT`s, preserving JIT 2-field inline
  allocation and GETPROP/SETPROP fast paths. Once source uses string-key
  `obj[k]` / `obj["new"]`, object literals automatically degrade to `HJ_MAP` to
  support arbitrary new fields.
- Object spread `{...a, ...b}` mixes HJ_OBJECT and HJ_MAP and produces a Map
  automatically.
- `map()`, `map_set/get/has/delete/keys/values`, `len(map)`, `typeof` map checking
  and JSON object interoperability are supported.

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

- `extern struct` maps to `HJ_CSTRUCT` native byte payload following the C ABI
  (natural alignment, nested struct layout); its constructor `Vec(...)`, field
  reads/writes and nested field accesses (`o.inner.a = x`) all happen in the VM.
- `extern fn` supports `i8/i16/i32/i64/u8/u16/u32/u64/f32/f64/ptr/cstr/bool/void`
  and extern struct parameters; struct parameters are passed as pointers to their
  payload; C functions returning a struct by value are compile-time errors.
- A `cstr` return automatically converts to a string; `ptr` interoperates with
  `u64`, typed-array data pointers, C struct payloads and
  `raw_ptr<T>`/`raw_slice<T>` (raw values pass their internal 64-bit address,
  copying no memory).
- `from "lib"` or `extern "lib" fn ...` loads lazily with `dlopen`/`dlsym` and
  caches symbols; `"c"`/`""` searches current-process symbols, `"m"` searches
  libm. ARM64 uses handwritten ABI thunks (x0-x7 / d0-d7); JIT automatically
  routes synthetic extern/constructor functions through runtime helpers.

### Regex Literals

```text
let re = /^a+b$/i;
print(regex_match(re, "AAb"));       // true
print(regex_find(/[0-9]+/, "x123y")); // 123
print(regex_replace(/([a-z]+)([0-9]+)/g, "a1 b22", "$2:$1")); // 1:a 22:b
print(regex_split(/,+/, "a,,b,c"));  // ["a", "b", "c"]
```

`regex_match` requires a full-string match, `regex_search` finds anywhere,
`regex_find` returns the first matching string or `nil`, `regex_index` returns
the byte offset or `-1`, `regex_replace` supports `g` global replacement and
`$1`/`\1` capture groups, and `regex_split` returns an array of strings. The
implementation uses POSIX `regcomp`/`regexec`; each call compiles and frees
immediately, with no resident regex cache in the VM, prioritizing low memory.

### Built-in Functions

| Call | Behavior |
| --- | --- |
| `print(...)` | prints any number of values separated by spaces; arrays/objects are recursively formatted (depth-limited against cycles) |
| `len(x)` | string byte length, array/typed array/`raw_slice` element count, or object field count; `len(raw_ptr)` errors |
| `append(arr, value)` | returns a new array with one element appended, leaving the original unchanged |
| `typeof(x)` | returns the type name string |
| `str(x)` | scalar to string; arrays/objects return `<array:N>` / `<object:N>` |
| `assert(cond)` | raises a runtime error if `cond` is falsy |
| `array(n, fill)` | creates a fixed-length array of length n filled with `fill` |
| `char_code(s, i)` | returns byte i of string s (0-255), or -1 out of range |
| `str_slice(s, start, count)` | returns a new string from a byte slice |
| `str_find(s, needle, start)` | finds substring from start, returning byte index or -1 |
| `str_count(s, needle)` | counts overlapping occurrences of needle in s (empty needle returns 0) |
| `str_replace(s, from, to)` | returns a new string replacing all non-overlapping occurrences |
| `random()` / `random(n)` | no argument returns `[0, 1)` `f64`; integer n returns `[0, n)` pseudo-random integer |
| `arg()` / `arg(i)` | returns the i-th `--arg N` integer (default 0), or `nil` if absent |
| `int(x)` / `i8(x)` / `i16(x)` / `i32(x)` / `i64(x)` | converts numeric value to signed integer type; float truncates toward zero; out of range errors |
| `u8(x)` / `u16(x)` / `u32(x)` / `u64(x)` | converts numeric value to unsigned integer type; negative/out-of-range errors |
| `f32(x)` / `f64(x)` | converts numeric value to float type |
| `sqrt(x)` | square root; `f32` returns `f32`, other numeric inputs return `f64` |
| `raw_alloc<T>(n)` | `calloc` n zeroed numeric elements, returns non-GC `raw_slice<T>` |
| `raw_null<T>()` | returns null `raw_ptr<T>` |
| `raw_ptr_of(slice)` | `raw_slice<T>` -> `raw_ptr<T>` |
| `raw_slice_of(ptr, len)` | `raw_ptr<T>` + length -> `raw_slice<T>` |
| `raw_ptr_from_address<T>(addr)` | `u64`/FFI address -> `raw_ptr<T>` |
| `raw_slice_from_address<T>(addr, len)` | address + length -> `raw_slice<T>` |
| `raw_address(raw)` | returns raw address `u64` |
| `raw_free_memory(raw)` | manually `free`s and zeroes wrapper address; GC does not reclaim raw memory |

`int(x)` converts to the default 29-bit fast integer type. All conversion
functions and the integer arguments of array/string/network builtins accept any
integer type above (floats are type errors); calls to conversion functions with
literal arguments fold at compile time.

### Math Functions

Scalar math methods common to JavaScript `Math`, Python `math` and Lua `math` are
implemented:

- Rounding/sign: `abs`, `fabs`, `floor`, `ceil`, `round`, `trunc`, `sign`, `fround`
- Powers/roots/exponentials/logs: `sqrt`, `cbrt`, `pow`, `exp`, `exp2`, `expm1`,
  `log`, `log2`, `log10`, `log1p`
- Trig/hyperbolic: `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2`, `sinh`,
  `cosh`, `tanh`, `asinh`, `acosh`, `atanh`
- Angles: `degrees` / `deg` (radians to degrees), `radians` / `rad` (degrees to radians)
- Float tools: `hypot`, `fmod`, `remainder`, `copysign`, `fma`, `ldexp`, `scalbn`,
  `frexp`, `modf`, `nextafter`, `isclose`
- Predicates: `isnan`, `isinf`, `isfinite`, `signbit`
- Special functions: `erf`, `erfc`, `gamma` (Gamma), `lgamma` (ln|Gamma|)
- Integer/general: `gcd`, `lcm`, `isqrt`, `clz32`, `imul`, `clamp`, `min`, `max`

Type rules:

- Unary float functions (`sqrt`, trig/hyperbolic, exp/log, `cbrt`, `erf`, `gamma`,
  etc.) return `f32` for `f32` input, `f64` for other numeric inputs.
- Binary/ternary float functions return `f64` if any `f64` is present; otherwise
  compute and return `f32` if any `f32` is present; all-integer inputs return `f64`.
- `abs` preserves integer type (abs of the minimum signed value overflows and
  errors); `floor`, `ceil`, `round`, `trunc` return integer inputs unchanged;
  `min`, `max`, `clamp` return the selected argument's original type.
- `round` follows JavaScript `Math.round` semantics (0.5 rounds toward `+inf`,
  preserving `-0`); `frexp(x)` returns `[mantissa, exponent]`, `modf(x)` returns
  `[fraction, integer]`.
- `min`/`max`/`hypot`/`gcd`/`lcm` accept zero or more arguments; `log(x[, base])`
  accepts an optional base; `isclose(a, b[, rel_tol[, abs_tol]])` accepts optional
  tolerances; `clz32`/`imul` use ECMAScript ToUint32/ToInt32 semantics.
- All math functions work in both the interpreter and ARM64 JIT code; `sqrt` keeps
  a native `fsqrt` fast path, others execute through builtin helpers.

### Networking, Event Loop and Real `async/await`

| Call | Behavior |
| --- | --- |
| `tcp_listen(port)` | creates a non-blocking listening socket bound to `127.0.0.1`; `nil` on failure |
| `tcp_connect(port)` | creates a non-blocking client socket and starts loopback connect; inside an async task suspends until writable and checks `SO_ERROR`; `nil` on failure |
| `sock_accept(fd)` | accepts one connection; inside async suspends until readable when none pending; non-async returns `nil` immediately |
| `sock_read(fd)` | non-blocking read: returns data string; async awaits readable on EAGAIN; non-async returns `nil` on EAGAIN; EOF/error returns `""` |
| `sock_write(fd, s)` | non-blocking write: returns bytes written; async awaits writable on EAGAIN; non-async returns `nil` on EAGAIN; error returns -1 |
| `sock_close(fd)` | unregisters event watchers, wakes waiters and closes fd |
| `sock_error(fd)` | reads `SO_ERROR` (to check non-blocking connect success) |
| `net_watch(fd, events)` | updates watched events: `1`=readable, `2`=writable, `3`=both, `0`=unregister |
| `net_wait(timeout_ms)` | low-level wait via kqueue (macOS)/epoll (Linux); returns ready event count |
| `net_ready(i)` | returns the i-th ready event `(fd << 2) \| events` |

`async/await` is not the old "only manually run the function when await is called"
model: calling an `async fn` creates a task and places it in the event loop ready
queue, and a single-threaded task scheduler advances it automatically. The
scheduler lazily allocates the ready ring, kqueue/epoll backend, fd watch table
and event buffer, and can wait simultaneously for task completion, timer
deadlines and fd readability/writability. It exits automatically when no active
tasks remain; if all remaining tasks can make no progress it reports
`async deadlock`.

| Syntax / call | Behavior |
| --- | --- |
| `async fn f(...) {}` / `async f(...)` | declares an async function; calling returns a task handle and enqueues it immediately; also `async fn(...) { ... }` lambda, async class method or module member |
| `await expr` | cooperatively waits for a task handle and returns its result; returns ordinary values unchanged; waiting on a pthread handle inside an async task waits through a lazily created per-VM self-pipe with no timer polling; failed tasks rethrow the original throw value or error message, catchable with `try/catch` |
| `sleep_async(ms)` / `async_sleep(ms)` | suspends the current task until the timer deadline; `sleep_ms(ms)` inside async uses the same cooperative path |
| `run_event_loop([timeout_ms])` / `async_run` | drains the event loop and returns the count of tasks completed this call; optional timeout returns first and leaves remaining tasks for later drain; callable inside an async task to drive other tasks |
| `task_done(task)` / `async_done(task)` | queries whether a task has completed (including cancelled/failed) |
| `task_cancel(task)` / `async_cancel(task)` | cancels a task; waiting tasks complete immediately, running tasks terminate at the next await/yield/sleep/fd wait checkpoint and cascade-cancel their created child tasks and current await target |
| `await_all(tasks)` / `async_all(tasks)` | waits for an array of tasks and returns a result array; any failed task throws to the waiter; does not auto-cancel siblings |
| `await_any(tasks)` / `await_race(tasks)` / `async_race(tasks)` | waits for and returns the first completed (by completion sequence) task result; failed tasks also throw; does not auto-cancel the rest |
| `await_timeout(task, ms)` / `with_timeout(task, ms)` | waits with a deadline; timing out cancels the target task chain and throws `"await timeout"` |
| `async_pending()` | returns the number of currently scheduled unfinished tasks |
| `spawn f(args)` | creates a scheduled fiber task from a function value and argument array and returns a handle; wait with `await` / `join` |
| `join(task)` / `pthread_join(handle)` | waits for a fiber or pthread and returns its result; `await` also accepts pthread handles |

Key semantics:

- Fibers created by async calls run FIFO from the scheduler queue until an
  explicit `await`/`yield`/timer/fd suspension point yields the CPU. Single-
  threaded, non-preemptive: a CPU-bound `async` loop still blocks the event loop;
  for multi-core CPU parallelism use real `pthread` or child processes.
- An uncaught `throw` or runtime error inside a task is stored on the task;
  `await`/`await_all`/`await_any`/`await_timeout` rethrow when they observe it.
  Errors never observed by any waiter are reported as `uncaught throw` when the
  event-loop drain finishes (including automatic drain before program exit).
- After top-level execution ends, remaining async/spawn tasks are drained
  automatically; explicit `run_event_loop([timeout])` only controls intermediate
  waiting, not final cleanup semantics.
- Sockets, HTTP (including the curl subprocess fallback), `sleep_ms`, `proc_run`/
  `proc_wait_handle`, `proc_wait`, `fd_read`/`fd_write`, pthread waiting and
  `mutex_lock`/`cond_wait` inside async tasks automatically integrate with the
  event loop; filesystem APIs, DNS resolution and `fork`/`pthread_create`
  initialization itself remain synchronous.
- Static type checking supports `task<T>` and `coroutine<T>` annotations/
  inference: an `async fn` call infers `task<T>`, a `coroutine` / `thread` call
  containing `yield` infers `coroutine<T>`, and `await` unwraps to `T`.

### Child Processes, Pipes and IO

POSIX child-process APIs do not change the single-VM/GC model:

| Call | Behavior |
| --- | --- |
| `proc_spawn(cmd)` | starts a child through `/bin/sh -c cmd`, returns pid; `-1` on failure |
| `proc_wait(pid)` | waits for the child and returns its exit code; signal death returns `128 + signal`; error `-1`; async tasks wait via Linux `pidfd_open` / macOS `EVFILT_PROC` with no polling |
| `proc_try_wait(pid)` | non-blocking check: `nil` while running, exit code when exited, `-1` on error |
| `proc_kill(pid, sig)` | sends a signal to the child; `0` success, `-1` failure |
| `proc_run(program[, args][, opts_or_timeout])` | runs and captures stdout/stderr; returns `{code, stdout, stderr, timed_out}`; kills on timeout; inside async uses multi-fd + pidfd/EVFILT_PROC event state machine without blocking the event loop |
| `proc_start(program[, args][, opts])` | starts a child and returns a handle map `pid/in/out/err/timeout_ms`; supports argument arrays and stdin |
| `proc_wait_handle(handle[, timeout_ms])` | reads remaining stdout/stderr, waits for exit and fills `stdout/stderr/code/timed_out` on the handle; inside async waits on three pipes + child exit event-driven; non-async stays synchronous |
| `proc_kill_handle(handle[, sig])` | cancels/kills an async child process |
| `fd_read(fd[, max])` / `fd_write(fd, data)` / `fd_close(fd)` | pipe read/write/close; `data` supports strings or typed arrays; inside async EAGAIN temporarily sets `O_NONBLOCK` and suspends until fd ready, restoring original flags on normal/error/cancel paths |

The second argument to `proc_run`/`proc_start` can be an argument array (direct
`execv`, otherwise `/bin/sh -c`); the third can be an options object/Map:
`{timeout_ms, cwd, env, stdin, args}`. `env_get/env_set/env_all`,
`getcwd/chdir/getpid/platform` provide environment/cwd operations;
`now_ms/now_us/monotonic_ms/sleep_ms` provide time APIs, all keeping the 4 B value
model and root-stack GC safety.

### Files, Paths, Crypto, URL and HTTP

| API | Behavior |
| --- | --- |
| `read_file(path)` / `write_file(path, data)` / `append_file(path, data)` | read/write/append files; strings or byte/typed arrays supported |
| `file_stat(path)` / `list_dir(path)` / `path_exists(path)` | stat map `{size, mode, mtime, is_dir, is_file, uid}`, sorted directory listing, existence |
| `remove_file` / `rename_file` / `make_dir` / `remove_dir` | filesystem mutations; `0` success, `-1` failure |
| `path_join(...)`, `path_dirname/basename/extname/is_abs/normalize` | POSIX-style path operations |
| `sha256_hex`, `md5_hex`, `base64_encode/decode`, `url_encode/decode`, `random_bytes(n)` | dependency-free crypto/encoding utilities |
| `http_get(url[, timeout_ms])` / `http_post(url[, body][, timeout_ms])` | HTTP/1.1 client returning `{status, headers, body}`; supports chunked/content-length and timeout; inside async, plain-HTTP connect/send/recv and the https curl subprocess fallback wait cooperatively in the event loop |

Standard library modules (`import "std/fs" as FS;` etc.) are mostly thin exports
wrapping these builtins and add no resident VM memory; HTTP/URL/crypto
implementations live directly in `src/os.c`, while `std/kmp` is a pure TinyJIT
O(n+m) KMP package built with `byte_array` + `int_array`.

### Coroutines, Threads and Parallelism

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

| Syntax / call | Behavior |
| --- | --- |
| `coroutine fn f(...) {}` / `coroutine f(...) {}` | declares a cooperative function; calling returns a coroutine handle without running it |
| `yield expr;` or `let x = yield expr;` | suspends the current fiber and returns `expr`; on resume the `yield` expression yields the value passed to `resume/send` |
| `resume(co[, value])` / `send(co, value)` | resumes a coroutine, returning the next yielded value or final return value |
| `coroutine_done(co)` | whether the coroutine has finished |
| `pthread fn f(...) {}` / `pthread f(args)` | declares and starts a **real OS pthread**; calling directly or with the `pthread` prefix returns a pthread handle |
| `thread fn f(...) {}` | stays a cooperative fiber when the body contains `yield`; automatically upgrades to an OS pthread without `yield` |
| `spawn f(args)` | creates a scheduled fiber task from a function value and argument array, returning a handle; wait with `await` / `join` |
| `parallel for (...) ...` / `parallel foreach (...) ...` | accepts parallel loop syntax and marks the function parallel; the current single-VM version executes in deterministic iteration order to keep the shared heap/GC safe, and `yield` inside the body still suspends cooperatively |

Each fiber has its own value stack, exception-handler stack and 64 KiB native C
stack (`ucontext` stack switching); its C stack/context/value stack are released
immediately on completion, retaining only result fields. GC treats the current
fiber, caller chain, ready queue, fibers waiting on tasks/timers/fds,
`wait_targets` targets and all reachable `HJ_FIBER` handle stacks and error values
as roots, reclaiming unreachable fiber resources. When async is unused the
scheduler state is NULL with near-zero resident memory; event-loop tables grow
lazily. Full semantics, memory constraints, JIT fallback scope and pthread
isolation are in [docs/CONCURRENCY.md](docs/CONCURRENCY.md).

### Real pthreads and Synchronization Primitives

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

- `pthread fn` / `pthread f(args)` / `pthread_spawn` / `pthread_create` use POSIX
  `pthread_create` and truly run on multiple CPU cores; each worker has an
  independent `VM`, heap, GC and function metadata copy, so its GC/stack does not
  affect the main VM.
- Arguments, closure captures, arrays, Maps, objects, structs and return values
  are deep-copied at the boundary; ordinary values are not shared across threads.
  Shared state uses global synchronization handles:
  `atomic/atomic_load/store/add/sub/exchange/cas/free`,
  `mutex/mutex_lock/trylock/unlock/free`,
  `cond/cond_wait/signal/broadcast/free` (also `pthread_mutex_*` /
  `pthread_cond_*` aliases).
- `pthread_self()`, `pthread_yield()`, `pthread_sleep_ms(ms)` are available;
  `join` / `await` accept pthread handles.
- Each VM using pthreads lazily creates one shared self-pipe set: a worker sets
  `done` and writes 1 byte on completion; the event loop wakes all waiters and
  immediately `pthread_join`s, with no 1 ms timer polling. The whole VM has only
  **one set of wake fds**, not one per thread.
- `mutex_lock`/`cond_wait` inside async tasks automatically enter cooperative wait
  queues woken by unlock/signal writing the same self-pipe; synchronous contexts
  and non-async workers still use native pthread mutex/cond. Explicit aliases
  `mutex_lock_async`, `cond_wait_async` exist. Cancelling a wait on a pthread does
  not kill the worker; it only cancels the wait, and the worker can still be
  reclaimed by later `join`/`await` or VM exit.
- Each worker uses a 1 MiB native stack by default with a lazily allocated
  isolated heap; VM exit joins unreclaimed threads and frees their resources.
- Limits: workers do not automatically copy module globals/initialized import
  state and do not share ordinary heap objects; cross-thread sharing uses
  atomic/mutex/cond handles or passes required values as arguments. `parallel
  for/foreach` still executes sequentially in a single VM.

### Inline ARM64 Assembly

`asm("instructions", arg0, ...)` is an expression taking up to 4 integer
arguments (converted via `i64(x)`) placed in `x0..x3`; after execution `x0` is
returned as `i64`. At compile time the instruction string is assembled into ARM64
machine code: JIT emits it inline; the interpreter executes the same subset in a
simulator.

Supported straight-line instruction subset:

- `mov xd, xm` / `mov xd, #imm` (64-bit immediates expanded automatically)
- `add` / `sub` register or 12-bit immediate forms
- `mul`, `sdiv`, `udiv`, `and`, `orr`, `eor`
- `lsl` / `lsr` / `asr` immediate or register forms
- `cmp`, `csel`, `cset`, `neg`, `clz`, `rbit`, `nop`

Only registers `x0..x17` are allowed; `x18..x30`, `sp`, `xzr` are forbidden.
Memory access, branches and calls are unsupported to avoid clobbering JIT-reserved
state (`x19=vm`, `x20=regs`, `x21=frame`). Separate instructions with `\n` or `;`;
`//` comments are supported. Example:

```text
let x = asm("mov x0, x0\nlsl x0, x0, #2\nadd x0, x0, x1", 10, 5);
```

## Memory Design

### 1. 32-bit Values and Stack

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

The VM value stack is a `uint32_t` array: initially 32 slots (128 B), growing by
about 4/3. Each function reserves only its own `nregs` 4-byte slots; arguments,
locals and temporaries all live there — no per-frame heap allocation, no separate
value-tag array, no separate frame object. Call depth is just an integer counter.
The base native stack frame of a JIT function is 32 bytes (saving `x19-x21` and
`x30`); additional `x22..x28` (8 B each), raw-fusion scratch (24 B) or f64 loop
shadow slots are appended only when actually used. Cold functions remain 32 B.

### 2. Bytecode and Program Metadata

- Register-based bytecode; register numbers are `u8`, constant/key/function ids
  are `u16`.
- Common arithmetic/comparison instructions are 4 bytes; `MOV`/`NEG`/`NOT`/`JMP`
  3 bytes; `RETNIL` 1 byte.
- The constant pool is globally deduplicated; each constant descriptor is 8 bytes,
  strings and 64-bit numeric literals share a contiguous byte blob (32-bit numeric
  constants fit directly in the descriptor).
- At runtime a `4 B/constant` value-slot array is materialized for the interpreter
  and JIT to read directly.
- Compile-time geometrically growing buffers are `realloc`ed to exact size at the
  end of compilation.
- Function metadata `TjFunc` is 40 bytes; object key table entries are 8 bytes; the
  name blob stores bytes directly.

### 3. Heap: Contiguous Cells, No malloc Header, Grouped Key/Value Alignment

The heap is one contiguous `uint32_t` array. Every object has only one 32-bit
header:

```text
bit 31      : GC mark
bits 30..27 : kind (0 free block, 1 string, 2 array, 3 object,
                    4 i32, 5 u32, 6 i64, 7 u64, 8 f32, 9 f64,
                    10 map, 11 closure, 12 regex, 13 fiber, 14 typed array)
bits 26..0  : count / metadata
```

```text
string: [kind=1,len][raw bytes ...]                    4 B + len, 4 B aligned
array : [kind=2,count][v0][v1] ... [vN-1]              4 B + 4 B * count
object: [kind=3,count][u16 keys packed ...][u32 value ...]
        4 + 4*ceil(count/2) + 4*count B                same total as 4 B + 6 B * count
i32/u32/f32: [kind][32-bit payload]                    2 cells = 8 B
i64/u64/f64: [kind][lo32][hi32]                        3 cells = 12 B
typed array: [kind=14,count][num_kind][raw element bytes ...]
        2 cells + ceil(count * element_size / 4) cells
raw wrapper: [kind=14,count][raw marker + elem_kind][addr lo32][addr hi32]
        fixed 4 cells = 16 B; count is raw_slice length (0 for raw_ptr);
        underlying calloc/FFI memory is outside the heap; GC moves/frees only
        the wrapper, never scans or frees the address
free  : [kind=0,word_count] ...                        exists only in dead-object cells
```

Wide numeric objects need no extra pointer or generic allocator header:
`i32/u32/f32` occupy 8 B, `i64/u64/f64` occupy 12 B; `i8/i16/u8/u16` are inlined
directly in the 4 B value and occupy no heap at all. The header's 27-bit metadata
field also caps the heap at about 512 MiB (`2^27 - 1` cells).

Objects pack `u16` keys contiguously in `ceil(count/2)` cells, followed by a
naturally aligned, contiguous `u32` value array; total cell count is identical to
the old 6-byte interleaved record (`1 + ceil(count/2) + count`), but GC scans
values sequentially and JIT can do aligned loads for common 2-field objects.
Typed arrays place raw numeric data contiguously in a single object's payload
(1/2/4/8 B/element); GC skips the payload using the header element kind without
scanning every element. There is no handle table, no per-object allocator header,
and no empty-slot array.

`raw_ptr<T>` / `raw_slice<T>` reuse the `HJ_TYPED_ARRAY` header (count stores slice
length); the second cell stores `0x200 + elem_kind` or `0x300 + elem_kind` raw
marker, and the next two cells store the 64-bit raw address. Each raw value adds
exactly a 16 B GC-heap wrapper; the underlying buffer size is determined by
`raw_alloc`'s `n * elem_size` and is entirely unaffected by GC heap limits or
mark/compact scanning. GC's `object_word_count` skips raw markers as 4 cells;
`heap_typed_array_view` and JIT typed-array fast paths reject raw markers so raw
addresses are never mistaken for inline payload.

Allocation reuses the free list first, then splits from the bump tail. When
capacity is insufficient it triggers **non-moving mark-sweep**:

1. Mark from constant slots and the entire active value stack
   (`stack[0..sp)`); the mark bit lives directly in the object header with no
   extra bitmap.
2. Linear sweep: clear marks of live objects, coalesce adjacent dead objects into
   `HJ_FREE` blocks and add them to the external free list; tail free space
   rewinds `heap_used`.
3. Live objects **do not move and references are not rewritten**, so there is no
   forwarding table, no `memmove`, and no need to patch references in
   stack/constants/object fields.
4. Only when total free-list space is sufficient but fragmentation prevents
   fitting a request (or there are too many free blocks) does it fall back to
   in-place sliding compaction GC with a forwarding table.

Free list, mark worklist and optional forwarding table buffers are reused across
GCs and reported separately as `GC aux peak`. Large buffers (>=256 KiB) use
anonymous `mmap`; expansion/shrink immediately `munmap`s old pages to keep
allocator caching from inflating peak RSS; small heaps still use ordinary `malloc`.

### 4. JIT VM Memory

- **Cold code is not mapped**: default threshold 64; a small 10-iteration loop
  creates no JIT page under default configuration.
- **Hot-loop OSR**: the interpreter accumulates backedge heat; reaching the
  threshold compiles the current function and enters native code directly at the
  loop header, without re-running the function prefix.
- **Shared code pages**: all compiled functions are first-fit packed into `mmap`
  pages (16 KiB on Apple Silicon), not one page per function; a new page is
  requested only when the current page overflows.
- **Compact generated code**: ARM64 fixed 4-byte instructions; integer fast paths
  are emitted directly, with overflow/string/collection operations falling back to
  C runtime helpers; helper addresses load indirectly via `VM.rt_helpers[]`
  (no absolute-address literal pool), so machine code is position-independent and
  reusable across processes via the shared JIT cache.
- **No retained JIT IR**: translation completes in a temporary `u32` buffer that
  is freed immediately after code is copied into the executable page; at runtime
  only the `jit_code` pointer and size remain.
- **W^X**: macOS uses `MAP_JIT` + `pthread_jit_write_protect_np` to switch between
  writable and executable thread states; other platforms fall back to `mprotect`.
- **Compile once**: each function compiles at most once; code regions are freed
  together when the VM is destroyed.

16 KiB is the hard minimum for an executable anonymous page on Apple Silicon, so
an already-JIT-compiled program maps at least one executable page; TinyJIT
minimizes that cost via lazy cold-code mapping, OSR threshold and inter-function
page sharing. If memory matters more than speed, `--no-jit` disables all code
pages.

### 5. Measured Memory

`bench/layout.tj` creates a 100-integer array, a 30-field object and 10 strings of
20 bytes:

```text
array : 4 + 100 * 4                    = 404 B
object: 4 + 30 * 6                     = 184 B
strings: 10 * (4 + 20)                 = 240 B
heap payload total                     = 828 B
```

Measured (`./tj --stats bench/layout.tj`): heap used **828 B** (207 cells), heap
capacity 964 B, value-stack peak 404 B, JIT mapping **0 B** (no hot code).

One `make bench` run on Apple Silicon (process-level timing varies with machine/
load):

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

JIT mappings are counted in 16 KiB pages; in churn, 120,001 allocations leave only
8 B live with heap capacity 256 B, at the cost of many GCs (still on the order of
10 ms total on this machine). Benchmark numbers vary with machine/system; rerun
with `make bench`.

Compared with a naive dynamic-language layout of 16-byte tagged values + 8-byte
heap slots/fields, the same data differs by about 4-5x in value/field slots alone
(array 404 B vs ~1.6 KB, object 184 B vs ~1 KB above); no specific baseline
implementation is assumed — this is a byte-layout calculation only.

### 6. Programming Language Benchmarks — binarytrees and Other Benchmarks

BinaryTrees is implemented and run under the Programming Language Benchmarks
`bench.yaml` protocol (inputs 15 and 18). Apple M1 Pro local object/GC results:

| Input | TinyJIT interpreter | TinyJIT JIT | JIT speedup | JIT peak RSS | Heap peak | GC count | GC aux peak |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 15 | 0.65 s | 0.20 s | 3.25x | 5.4 MB | 2.87 MB | 81 | 384 B |
| 18 | 6.99 s | 2.16 s | 3.24x | 29.5 MB | 21.79 MB | 115 | 384 B |

Comparison with existing implementations from the benchmark repository on the
same machine:

- Input 15: Bun 0.06 s, Java 0.09 s, Rust 0.16 s, Go 0.16 s, CPython 0.54 s,
  Lua 0.71 s, Ruby 0.73 s, TinyJIT 0.20 s.
- Input 18: Java 0.39 s, Bun 0.55 s, C# 1.13 s, Go 1.65 s, Rust 1.79 s,
  TinyJIT 2.16 s, Zig 2.22 s, Swift 2.51 s, CPython 5.96 s, Ruby 7.15 s,
  Lua 7.93 s.
- Memory: TinyJIT input 18 is 29.5 MB, above only Rust 17.7 MB, below Zig
  33.5 MB, Swift 37.7 MB, Go 43.1 MB, CPython 47.5 MB, .NET 111 MB, Bun 147 MB,
  Deno 373 MB, Node 415 MB, Java 1141 MB.
- vs QuickJS 2026-06-04: TinyJIT input 15 is 0.20 s / 5.4 MB vs QuickJS
  0.69 s / 27.1 MB; input 18 TinyJIT 2.16 s / 29.5 MB vs QuickJS 7.49 s / 230.5 MB
  (~3.45x faster, ~5.0-7.8x less memory).
- vs Bun 1.1 AOT (`bun build --compile --minify`): input 15 0.05 s / 68.0 MB,
  input 18 0.56 s / 144.7 MB; almost no speed gain over running Bun source, and
  the ~52 MB artifact is still a standalone executable embedding Bun/JSC rather
  than statically compiling JS to independent machine code. TinyJIT is ~3.8x
  slower but uses 4.7-11.9x less peak RSS.

Full local comparison tables, the website's 2025-08-01 AMD EPYC data (inputs
15/18) and bottleneck analysis are in [bench/BINARYTREES.md](bench/BINARYTREES.md).
Rerun the TinyJIT part with `make binarytrees`.

On the same machine, using a `raw_ptr`/`raw_slice` arena + this round's raw JIT
specialization, binarytrees reaches input 15 **150 ms / 3.30 MiB** and input 18
**1570 ms / 10.39 MiB**; same-machine comparisons: C++ 180 ms / 3.36 MiB and
1910 ms / 17.45 MiB, Rust 170 ms / 3.62 MiB and 1750 ms / 17.69 MiB, Bun 60 ms /
67.22 MiB and 570 ms / 151.66 MiB, Node 90 ms / 69.77 MiB and 650 ms / 437.31 MiB,
QuickJS 700 ms / 27.09 MiB and 7860 ms / 230.52 MiB. The raw version is ~1.53x /
1.57x faster than the GC-object version with 38% / 57% lower peak RSS; it is
1.20x / 1.22x faster than C++ and 1.13x / 1.12x faster than Rust while using ~40%
less memory at input 18, though 1.67-2.75x slower than optimized-JIT Bun/Node
with 14.6-42.1x less memory.

See [bench/DKVILO_COMPARE.md](bench/DKVILO_COMPARE.md) for the build check,
differences and common-loop microbenchmark against the similarly named low-level
ARM64 JIT assembler library `dkvilo/tinyjit`.

The `http-server` benchmark is implemented with kqueue/epoll + non-blocking
sockets + a language-level concurrent state machine: input 500 is about
0.02 s / 1.8 MB and input 3000 about 0.10-0.13 s / 1.9 MB; local input 3000
comparison: Rust axum/hyper 0.08 s / 79.3 MB, C++ Boost.Beast 0.23 s / 10.2 MB.
Protocol, reference implementations and internals: [bench/HTTP_SERVER.md](bench/HTTP_SERVER.md).

`merkletrees`: input 15 **0.64 s / 7.7 MB**, input 17 **2.92 s / 30.9 MB**
(JIT ~2.0-2.1x over interpreter). Local input 17 comparison: Rust 0.95 s /
27.0 MB, C++ 0.96 s / 30.9 MB, Java 0.34 s / 926.7 MB, Bun 0.35 s / 113.7 MB,
Python 26.64 s / 116.7 MB; full data and bottleneck analysis in
[bench/MERKLETREES.md](bench/MERKLETREES.md).

Self-contained matrix add/multiply benchmark (N=512, flat int32 matrices, 134M
multiply-adds): TinyJIT JIT **1.85 s / 7.9 MB**, interpreter 8.98 s; same-machine
C++ 0.09 s / 5.6 MB, Rust 0.09 s / 5.7 MB, Go 0.14 s / 8.8 MB, Java 0.14 s /
44.4 MB, C# 0.17 s / 43.7 MB, Bun 0.24 s / 38.8 MB, Node 0.27 s / 50.9 MB,
Python 23.39 s / 32.7 MB. Sources, stats and reproduction:
[bench/MATRIX.md](bench/MATRIX.md).

`json-serde`: `sample 5000` **40 ms / 9.4 MB**, `canada 15` **660 ms / 77.6 MB**.
Local `canada 15`: Bun 0.33 s / 202 MB, Rust 0.37 s / 607 MB, Node 0.45 s /
326 MB, Go 0.52 s / 112 MB, Deno 0.98 s / 503 MB, Python 1.25 s / 249 MB,
Ruby 1.48 s / 166 MB; TinyJIT has the lowest peak RSS on both inputs. The
implementation includes compact JSON objects/arrays, ECMAScript-compatible float
serialization, a bounded float-format cache, and large-heap `PROT_NONE` virtual
reservation + page-wise commit (avoiding double peak RSS from growth copies).
Full protocol, comparison and reproduction: [bench/JSON_SERDE.md](bench/JSON_SERDE.md).

`lru`: `100 500000` **0.20 s / 1.69 MB**, `1000 1000000` **0.40 s / 1.72 MB**,
`1000 3000000` **1.17 s / 1.70 MB**. Local 3M input: Rust 0.15 s / 1.72 MB,
C++ 0.31 s / 1.52 MB, Node 1.60 s / 59.5 MB, QuickJS 1.94 s / 2.23 MB, Python
1.96 s / 17.5 MB, Bun 7.39 s / 125 MB. The implementation uses direct-index
arrays + a doubly linked list for O(1) LRU, plus repeatable `--arg` and
multi-argument `arg(i)`; full protocol, stats and reproduction:
[bench/LRU.md](bench/LRU.md).

`knucleotide`: `250000_in` **0.17 s / 6.53 MB**, `2500000_in` **1.69 s / 50.19 MB**.
Local 2.5M input: Rust 0.20 s / 24.4 MB, C++ 0.28 s / 25.4 MB, Bun 0.93 s /
75.0 MB, Node 1.14 s / 167.5 MB, Python 1.37 s / 53.2 MB, QuickJS 2.54 s /
120.3 MB. Uses new `str_count`/`str_replace` general string builtins, with
sorting, percentage formatting and output in TinyJIT; full results:
[bench/KNUCLEOTIDE.md](bench/KNUCLEOTIDE.md).

`kmp` package + shared-cache benchmark: `stdlib/std/kmp.tj` provides O(n+m) KMP
prefix/search/count APIs (`byte_array` + `int_array` avoids per-character heap
allocation). 100 concurrent TinyJIT KMP script jobs share a 4,768 B compiled
artifact through one `--cache-daemon` (miss=1, compiles=1, hit=99), compared with
100 concurrent C/Rust/Go/Python/Bun/Node.js/Lua/LuaJIT CLI processes: TinyJIT
shared cache total CPU 7.91 s, sum RSS 281.3 MB, max RSS 2.86 MB; C total CPU
1.26 s, sum RSS 159.6 MB, max RSS 1.61 MB; TinyJIT vs standalone reduces sum RSS
by ~7.6% and max RSS by ~8.3%. Full protocol, per-language results and
shared-page accounting: [bench/KMP.md](bench/KMP.md).

`kmp500` package benchmark: every language package contains 500 uniquely named
self-contained KMP functions (`kmp_000..kmp_499`); 100 concurrent runtimes each
load the full package and cover all 500 functions; TinyJIT shares one 369 KB
artifact through `--cache-daemon` with 99 cache hits, and each worker JITs only
the 5 functions actually called (`jit_funcs=6/503`). Results: TinyJIT shared
cache+JIT total CPU **4.48 s**, sum RSS **325.1 MB**, client median RSS
**3.16 MB**; vs standalone TinyJIT CPU **-29.7%**, sum RSS **-70.2%**, median RSS
**-70.8%**; vs 100 C CLIs: CPU 5.85x, sum RSS 2.16x. Full protocol, package sizes
and all languages: [bench/KMP500.md](bench/KMP500.md).

`kmp5000` package benchmark: every language package contains 5000 uniquely named
KMP functions (`kmp_000..kmp_4999`); **30 concurrent runtimes** each load the full
package, and exact partition has each runtime execute 166/167 functions in order,
total **5000/5000 functions executed once**; **LuaJIT uses no precompiled
bytecode** (Python `.pyc`/Lua `luac` also uniformly disabled; interpreted
languages load from source at runtime); **C/Rust/Go include compile time and
compiler peak RSS in Total** (C compile 14.545 s / 742.33 MB, Rust 41.507 s /
1281.41 MB, Go 2.716 s / 355.56 MB). Results (Total CPU / Total memory): LuaJIT
2.113 s / 258.28 MB, TinyJIT shared cache+JIT **2.934 s / 372.11 MB**, Lua 5.4
2.982 s / 290.80 MB, Bun 4.969 s / 1473.59 MB, Node.js 5.262 s / 2017.82 MB,
Go 6.921 s / 466.88 MB, TinyJIT standalone 13.611 s / 2520.00 MB, C 14.594 s /
785.55 MB, Python 33.185 s / 9840.03 MB, Rust 41.232 s / 1356.34 MB. TinyJIT
shared cache vs standalone: CPU **-78.4%**, 30-run sum RSS **-85.2%**, client
median RSS **-88.4%**. Full results and analysis: [bench/KMP5000.md](bench/KMP5000.md).

`kmp5000-recompile` (C/Rust/Go, different script+input each time): 30 jobs each
generate distinct worker source and recompile, 8-way parallel compile, then 30
different binaries run concurrently (covering 5000/5000 functions). Results:
C compile 65.602 s wall / 475.769 s CPU / 22,046 MB RSS sum, 30-run 0.145 s CPU /
42.86 MB sum RSS, total CPU 475.914 s / total mem 22,088.91 MB; Rust compile
203.763 s wall / 1,399.831 s CPU / 31,864.53 MB sum RSS, 30-run 0.239 s CPU /
74.09 MB, total CPU 1,400.070 s / total mem 31,938.62 MB; Go compile 27.204 s
wall / 227.195 s CPU / 10,989.66 MB sum RSS, 30-run 0.261 s CPU / 113.17 MB,
total CPU 227.456 s / total mem 11,102.83 MB.
See [bench/KMP5000.md](bench/KMP5000.md) Section 6.

The final consolidated table across all languages merging compile time/memory with
30 concurrent runs (Total wall / Total CPU / Total memory ranking) is in
[bench/KMP5000.md](bench/KMP5000.md) Section 7.

`kmp5000-flow` whole-flow benchmark: each package contains 5000 uniquely named KMP
functions; 30 clients use different input/length/pattern parameters but **all call
the same `kmp_000`** (166/167 calls each, 5000 calls total, full package loaded);
C/Rust/Go build the package library first then run 30 parallel task compile/link +
run pipelines; Python/Lua/LuaJIT/JS load the full source package; TinyJIT shares a
3,511,280 B artifact through the shared cache and enables Scheme C shared JIT
native-code cache + shared STPK stub pack. Latest Phase A/B results: TinyJIT
shared cache **flow wall 0.338 s, CPU_tot 0.955 s, peakMem 97.9 MB, avgConcM
62.8 MB, totMem 123.4 MB, avg/task 4.11 MB**, vs standalone CPU -87.4%, wall
-64.7%, totMem -93.3%; `jit_hits=87, jit_misses=4, jit_puts=4, jit_entries=4,
jit_bytes=50,504` (no eviction). Same-machine LuaJIT reference CPU 1.420 s /
peakMem 138.6 MB / totMem 223.2 MB / wall 0.221 s; this round shared-mode CPU is
already below LuaJIT, memory lower by ~29% / ~45%, wall still affected by cold
compile. Also tested TinyJIT `--raw-kmp`: shared wall 0.308 s, CPU 1.012 s,
peakMem 100.4 MB, totMem 125.5 MB, JIT cache `hits=87/misses=4/bytes=43,208`.
Full results and Scheme C analysis: [bench/KMP5000_FLOW.md](bench/KMP5000_FLOW.md).

A unified summary of all benchmarks (BinaryTrees / NSieve / Mandelbrot /
MerkleTrees / Matrix / JSON SerDe / LRU / K-Nucleotide / HTTP Server / NBody /
KMP family / Startup & Zygote IPC / dkvilo comparison), methodology and the
latest KMP-5000 whole-flow run (including Zig and the C/Zig/Go/Rust
compile-vs-run split) are in [bench/BENCHMARK_SUMMARY_ALL.md](bench/BENCHMARK_SUMMARY_ALL.md);
the latest raw data index is [bench/results/README.md](bench/results/README.md).
For a direct one-by-one comparison of TinyJIT against 9 languages on **CPU and
total memory** (KMP-5000 whole-flow: TinyJIT total CPU #1, total process memory
#1), see [bench/TINYJIT_ADVANTAGE.md](bench/TINYJIT_ADVANTAGE.md) and
[bench/TINYJIT_ADVANTAGE.png](bench/TINYJIT_ADVANTAGE.png); the
C/Zig/Rust/Go **run-only vs compile+run** CPU/memory comparison is
[bench/TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png](bench/TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png)
and [bench/results/tinyjit_advantage_compile_vs_run.md](bench/results/tinyjit_advantage_compile_vs_run.md).
The single-image all-scenarios summary and article are
[bench/BENCHMARK_ALL_SCENARIOS.png](bench/BENCHMARK_ALL_SCENARIOS.png) and
[bench/BENCHMARK_ALL_SCENARIOS.md](bench/BENCHMARK_ALL_SCENARIOS.md)
(generator [bench/benchmark_all_scenarios.py](bench/benchmark_all_scenarios.py)).

## JIT Overview

Bytecode is first generated by a register-based compiler; the JIT is a
handwritten ARM64 assembler/translator:

- Native entry signature: `TjValue fn(VM *vm, TjValue *regs)`; `x19 = vm`,
  `x20 = regs`, `x21 = regs - vm->stack` byte offset.
- Default 29-bit `int` `+ - * / %`, comparisons and branches emit ARM64
  instructions directly; `i8/i16/i32/i64/u8/u16/u32/u64/f32/f64` execute native
  arithmetic, comparisons, negation and `sqrt` via per-opcode lazily generated,
  cross-function shared ARM64 numeric fast-path stubs; same-type path failure or
  mixed-type promotion falls back to runtime helpers such as `tj_rt_binop`.
- 2-field objects (tree nodes, pairs, records) allocate inline in JIT with bump
  allocation; GETPROP/SETPROP for 1-4 field objects inline header/key/shape checks
  and direct aligned access in JIT, falling back to helpers on mismatch.
- Self-recursive calls use a native `BL` fast path; other statically known non-
  closure/default/variadic user functions also establish a 4 B VM callee frame
  and `BLR` to the native entry when the target is already JIT-compiled, falling
  back to `tj_rt_call` when not; identity/constant leaf functions inline directly
  at call sites without a frame; VM frame nil-fill uses paired `STP W` to write
  two slots.
- Eligible simple raw self-recursive functions use **native fast recursive
  entry**: a boundary thunk decodes the wrapper once and pushes one VM root slot;
  the internal entry passes arguments in `w0..w3`, carries decoded base/len/valid
  in `x22/w23/w24`, and points `x20` at a native stack slot array
  (`16 + align16(nregs*4)` B frame, 80 B for binarytrees); recursive self-calls
  no longer establish VM frames; any cold/out-of-bounds/type error enters
  `tj_rt_fast_deopt` to materialize the full VM frame and continue interpreting.
- `GETIDX`/`SETIDX` for ordinary arrays, `u8_array`/`byte_array` and
  `raw_ptr`/`raw_slice` emit inline fast paths; raw supports
  `int/i8/i16/u8/u16/i32/u32/f32` elements (raw marker/kind/non-negative tag-0
  index/non-null address/slice bounds guard + direct load/store; `i32/u32/f32`
  inline 2-cell allocation), while `i64/u64/f64`, negative/wide indices and error
  edges fall back to cold helpers; `len()` reads header count inline for common
  heap containers (`raw_slice` too; `raw_ptr` guard failure falls back to helper
  to preserve the same interpreter error); raw feedback feeds guarded loop
  specialization (hoisting base/len at loop header), function entry decodes raw
  parameters once into `x22/w23/w24`, and `(p + off)[idx]` can fuse to a
  base+scaled-index direct access eliminating temporary wrappers; raw pointer
  arithmetic and equality still use cold helpers; `OP_NOT` and single inline
  constants (int/small-int/bool/nil) emit ARM64 instructions directly.
- Module global `GETGLOBAL/SETGLOBAL`, closure `CLOSURE/GETCAP/SETCAP` and dynamic
  `CALLV/CALLVA` are wired to JIT helpers so closures, default/variadic
  parameters, class methods and module functions can enter JIT; `try/throw` etc.
  still fall back to the interpreter.
- After helper calls, `x20` is reloaded from `vm->stack + x21` because C helpers
  may grow the value stack or trigger GC; GC only changes heap and stack slot
  contents, never the `x21` offset.
- Conditional jumps, returns and OSR entries are patched via a fixup table after
  function code generation completes.
- The OSR stub reuses the same 32-byte prologue and directly `b`s to the loop
  header's native instructions.
- All cold paths are generated in a cold section after the function epilogue/OSR,
  sharing cross-function trampolines via `vm->cold_stubs[]`; hot paths keep only
  fast-path checks and short branches.
- Hot functions get persistent type feedback at 1 B/bytecode-site after warmup;
  JIT uses it to generate guarded loop specialization (array/typed-array/
  raw_ptr/raw_slice kind + bounds hoisted into registers outside the loop); guard
  failure restores interpreter execution on the current VM frame through
  `tj_rt_deopt`.
- Every JIT function first builds SSA IR in `ir.c` (CFG/dominator tree/dominance
  frontier/phi/renaming), then performs block-local linear-scan register
  allocation: prefers caller-saved `w9..w15`; intervals crossing `OP_CALL` with
  >= 8 uses get callee-saved `x25..x28` (saved on demand); active registers spill/
  reload around direct calls; spills reuse existing 4 B VM slots; IR is freed
  immediately after installing code.
- Compiler AST phase performs conservative escape analysis + scalar replacement:
  non-escaping local object fields are rewritten to independent locals, directly
  eliminating heap allocation.
- Heap adds copying young-generation GC (default 32 KiB nursery, compact in place,
  no semispace; one checkpoint per 64 cells replaces a full forwarding table);
  when the old generation is far larger than the nursery it adaptively switches
  to classic bump + full sweep to avoid scanning old space under large heaps.

Complete instruction encoding, translation pipeline, helper ABI and GC invariants:
[docs/DESIGN.md](docs/DESIGN.md). The complete English agent specification is
[docs/AGENT_SPEC.md](docs/AGENT_SPEC.md).

## Tests and Validation

```sh
make test
```

The test suite contains 58 positive programs (byte-for-byte interpreter vs JIT
comparison), 72 error programs, plus import preprocessing/nested relative import,
http-server input 10, merkletrees official input 10, matrix input 32, nbody
official input 1000, lru official input 10 1000, nsieve official input 4 JIT/
interpreter smoke tests, C FFI dynamic library/struct/nested struct tests,
stdin/TJ_PATH/stdlib module tests and local HTTP GET/POST loopback tests;
covering arithmetic/comparison/short-circuit, all integer/float types and
conversions, big-integer multiply overflow, nested scopes, recursion and mutual
recursion, multi-argument/deep-recursive self-calls, arrays/objects/strings,
binarytrees official unit test (input 10), JSON parse/stringify/MD5/float format,
complete math builtins and type preservation, inline ARM64 assembly, child
process API, LRU and multi-argument `arg(i)`, GC stress, free-list fragmentation
and compaction fallback, heap shrink, OSR, hot function entry, wide stack frames
triggering helper in-stack growth, cold-loop zero JIT mapping, and JSON memory
stat invariants; new syntax tests cover `for`/`foreach`/`break`/`continue`,
destructuring/spread/default/variadic, lambda/closure/first-class functions,
`try`/`catch`/`throw`, type annotations/`type`/`struct`/`class`,
`module`/`namespace`/`import`, regex literals and regex builtins,
coroutine/yield, real event-loop async/await (concurrent timer/fd, combinators,
timeout/cancel, error propagation, async method/closure/module, nested event
loops, type annotations, event-driven child-process capture, pthread completion
notification and async mutex/cond wait), thread/spawn/join, parallel
for/foreach, int/uint/float/byte typed arrays, typed-array GC/compaction, type
annotations, struct/class arrays `T[]`, JSON serialization, `raw_ptr<T>`/
`raw_slice<T>` (aliases, pointer arithmetic, null/bounds checks, address
stability under GC pressure, `foreach`/`seq_get`, address round-trip, manual
free, hot JIT functions and direct FFI `ptr` passing; `50_raw_jit_fastpath`
covers int/i8/i16/u8/u16 inline raw index/assign, negative-value/negative-index/
u64 wide-index cold fallback; `51_raw_jit_loop_2cell` covers raw loop
specialization and i32/u32/f32 2-cell inline allocation; `52_raw_fused_ptr_arith`
covers `(p + off)[idx]` fusion and cold scratch fallback; `53_call_conv_leaf`
covers leaf function inlining and cross-call IR registers;
`54_raw_loop_hoist_fallback` covers entry raw-hoist guard failure and deopt;
`55_native_fast_recursive` covers raw_ptr/raw_slice native fast recursion,
1800-level deep recursion, boundary guard failure fallback and in-body deopt;
error case `fast_native_slice_bounds` covers out-of-bounds deopt inside fast
recursive frames; `57_raw_loop_four_roots` covers four-root raw loop
specialization (including spill paths for the 3rd/4th root); `58_typed_loop_i32_
u32_f32` covers i32/u32/f32 typed-array loops and 2-cell numeric allocation;
plus real pthread, atomic/mutex/cond, cross-thread value copy and error
propagation. On `arm64`, `tests/run.sh` also enforces that JIT-required cases
really compile and execute native code. Module cache tests additionally cover
`--compile-artifact`/`--artifact` precompile and corruption rejection,
`--cache-dir` restart disk hits and dependency invalidation, `--cache-verify`
strict path, daemon async compile while answering `STATS`, same-key waiter
coalescing and `WAIT` retries.

During development, UBSan (`-fsanitize=undefined -fno-sanitize-recover=undefined`)
also ran all positive interpreter/JIT cases, plus 550 randomly generated programs
(arithmetic/control flow, collections/strings/GC, big-integer boundaries) with
interpreter/JIT output comparison.

## Repository Layout

```text
tinyjit/
  Makefile
  README.md
  docs/AGENT_SPEC.md  Complete English specification for agents
  docs/DESIGN.md
  docs/PREVIEW_1.md
  src/
    tj.h              public types, 32-bit value encoding, opcodes, Program/Stats
    runtime.h         VM, heap layout, helper/JIT interfaces
    compiler.c        lexer/parser/AST/register bytecode compiler/disassembler
    heap.c            packed heap, mark-sweep/compacting GC, object layout/access
    vm.c              VM lifecycle, interpreter, builtins, helpers, OSR entry
    net.c             non-blocking TCP sockets + kqueue/epoll event-loop builtins
    json.c            JSON parse/stringify, ECMAScript float format, MD5, read_file
    imports.h/.c      import expansion, TJ_PATH and stdlib package resolution
    os.h/.c           process/pipe, env, files, path, time, SHA-256, Base64, URL, HTTP
    ffi.h/.c          extern symbol resolution, ARM64 ABI thunk, C struct layout
    pthread_rt.h/.c   real POSIX pthread workers, VM-isolated copies, atomic/mutex/cond
    asm.c             inline ARM64 assembler and interpreter-mode simulator
    context.h/.c      cooperative fiber ucontext stack switching wrapper
    ir.h / ir.c       transient SSA IR, CFG/phi construction, linear-scan allocation plan
    jit_arm64.c       ARM64 encoder, translator, shared code pages/OSR/cold stubs
    main.c            CLI and memory report
  examples/           hello.tj, fib.tj, FFI and Zygote/agent supervisor examples
  stdlib/std/         fs/os/path/http/url/time/crypto/json/map/net/kmp modules
  tests/              58 positive cases + 72 error cases + imports/ + ffi/ + run.sh
  bench/              microbenchmark, layout, binarytrees, http-server, merkletrees,
                      matrix, nbody, json-serde, lru, knucleotide, nsieve, kmp,
                      kmp500, kmp5000, kmp5000-recompile, kmp5000-flow, all-scenarios
                      summary BENCHMARK_SUMMARY_ALL.md and raw results/
```

## Limitations

- The native JIT is ARM64-only (macOS Apple Silicon verified; Linux arm64 uses the
  `mprotect` fallback). Other architectures automatically use the interpreter.
- The main VM remains single-threaded; each real pthread worker owns an
  independent VM/heap/GC and cannot directly share ordinary language object
  references; cross-thread sharing uses atomic/mutex/cond handles or value copies.
- Default `int` is 29-bit; use `i32/i64/u32/u64` or float types for larger ranges.
  There are still limits of 255 simultaneously active registers per function,
  16-bit jump offsets, and at most 127 object-literal fields (register-window
  bound).
- Arrays are fixed-length; `append` returns a new array. Pure static object
  literal field sets are fixed; class/module objects pre-populate all known
  fields/methods at creation; arbitrary dynamic key add/delete requires
  `map(...)` or object literals with computed properties (compact linear backing
  array, no extra hash table). Temporary arrays from destructuring/spread are
  still ordinary fixed-length objects. Typed arrays are also fixed-length with a
  single allocation and elements limited to their declared numeric type.
- `raw_ptr<T>` / `raw_slice<T>` underlying memory is not GC-managed and needs
  manual `raw_free_memory`; it must not point to GC-heap objects that GC may move;
  `raw_ptr` indexing has no bounds check, and alias free/dangling pointers/wrong
  lengths are caller responsibilities. `raw_slice_from_address` etc. do not verify
  the real allocation size.
- `pthread fn`, `thread fn` without `yield`, and `pthread_spawn`/`pthread_create`
  use real POSIX pthreads and can use multiple cores; `thread fn` with `yield`,
  `coroutine`, `async/await` and `spawn` use single-VM/single-thread cooperative
  fibers + kqueue/epoll event loop — no claim of CPU parallelism and no preemptive
  scheduling (CPU-bound async tasks block other tasks on the same VM). `parallel
  for/foreach` still execute deterministically in order.
- `async/await` timers, tasks, sockets/HTTP, child-process pipe capture and exit,
  pthread completion, async fd waits and async mutex/cond waits are truly event-
  driven; DNS, filesystem APIs, `fork`, pthread/VM initialization copies and
  explicit synchronous-context calls may still block the calling thread.
- `import` / literal `import("...")` expand at compile time (consistent across
  files, stdin and `tj_compile` API); non-literal runtime paths do not trigger
  runtime compilation.
- Each fiber has an independent 64 KiB C stack and on-demand value stack;
  `--stats` / `--json` `fibers` fields count live fibers, native C stacks and
  independent value-stack bytes, included in tracked allocation totals.
- Inline `asm` supports only the straight-line ALU subset on `x0..x17`, with no
  memory access, branches or arbitrary ARM64 instructions; it has real native
  execution semantics only on ARM64 targets.
- C FFI ABI thunks are currently ARM64-only; other hosts error out. `extern fn`
  takes at most 8 parameters, C struct parameters pass by pointer, and C functions
  cannot return structs by value directly.
- JIT prioritizes memory compactness: values remain in 4 B VM slots; SSA IR and
  register allocation are only a transient compile plan freed after code
  installation; code pages are not reclaimed during the VM lifetime.
- Loads like binarytrees ("allocate a node each time + cross helpers on every
  recursion") expose current JIT call overhead; full comparison in
  [bench/BINARYTREES.md](bench/BINARYTREES.md).
- `--stats` reports heap, value stack, program buffers, code pages and VM struct;
  the host C stack only reports the estimated generated 32 B JIT saved-reg frame,
  not libc/recursive helper native stacks.
