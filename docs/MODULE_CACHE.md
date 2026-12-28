# TinyJIT Module Cache (Phase 1 / Phase 2 / Scheme C)

`preview_1` adds two cache levels for compile-time `import`, aiming to reduce
repeated file reads, import expansion, path resolution and repeated compilation
of bytecode/constant tables/function metadata without changing language
semantics, adding dependencies or adding runtime heap objects. Scheme C also
shares ARM64 JIT machine code compiled by the first client with later clients via
shared memory. The implementation keeps memory tiny:

* Phase 1 is an **in-process / Zygote-parent** stat-validated source and expanded
  result cache;
* Phase 2 is a standalone `--cache-daemon` maintaining serializable
  `ModuleArtifact`s (immutable `Program` blobs) in memory and passing shared file
  descriptors via Unix domain socket + `SCM_RIGHTS`; clients validate and
  `mmap(PROT_READ, MAP_SHARED)` read them;
* Scheme C maintains a second-level **shared JIT native-code cache** in the same
  daemon keyed by `(arch, compiler_version, ABI signature, program hash,
  feedback signature, fid, osr_bc)`, caching position-independent ARM64 machine
  code, relocation tables and deopt/GC metadata; clients validate and map as
  read-only executable pages (or equivalent fallback), skipping duplicate JIT
  compilation and main-function code allocation.

Code locations:

* `src/imports.c` / `src/imports.h`: Phase 1 cache, dependency graph, expansion
  APIs;
* `src/module_cache.c` / `src/module_cache.h`: `ModuleArtifact` serialization,
  daemon, `TjJitCodeBlob` serialization/validation, daemon, client IPC, shared fd
  and metrics;
* `src/jit_arm64.c`: PIC helper table (`VM.rt_helpers[]`), JIT relocation
  records, shared JIT cache hit installation/fallback and cache writes;
* `src/compiler.c`: `tj_compile_ex_deps()` passes dependency graph to artifact
  serialization; `tj_program_free()` recognizes artifact-backed `Program`
  (`artifact_map`), frees heap metadata and `munmap`s;
* `src/main.c`: CLI options and JSON `module_cache` statistics;
* `tests/test_module_cache.c` and `tests/run.sh`: cache unit/integration tests.

## 1. CLI and JSON

```sh
# Start resident artifact cache daemon (foreground; Ctrl-C/SIGTERM exits and cleans socket)
./tj --cache-daemon /tmp/tinyjit-cache.sock
./tj --cache-daemon /tmp/tinyjit-cache.sock --cache-max-bytes 33554432

# Client fetches/validates mmap artifact from daemon and shares JIT native code;
# falls back to local compile if daemon unavailable or validation fails
./tj --cache-socket /tmp/tinyjit-cache.sock app.tj
./tj --cache-socket /tmp/tinyjit-cache.sock --json app.tj

# Query daemon metrics (one line JSON to stdout)
./tj --cache-stats /tmp/tinyjit-cache.sock

# Disable Phase 1 in-process source/expanded cache and limit cache bytes
./tj --no-module-cache app.tj
./tj --cache-max-bytes 16777216 app.tj
```

Option semantics:

| Option | Meaning |
| --- | --- |
| `--cache-daemon SOCKET` | start Phase 2 artifact cache daemon; default artifact LRU limit 64 MiB |
| `--cache-socket SOCKET` | fetch artifact from daemon and mmap, also enable Scheme C JIT native-code cache; auto fallback to local compile on connection/validation failure |
| `--cache-stats SOCKET` | print daemon version, module artifact and JIT blob hit/miss/compile/invalidation/eviction/byte/entry counts as JSON |
| `--cache-max-bytes N` | in daemon mode limit module artifact LRU and JIT blob LRU separately; in client mode limit Phase 1 source cache bytes (daemon default each LRU 64 MiB, Phase 1 default 16 MiB) |
| `--cache-dir DIR` | daemon persistent cache dir; module artifacts `<key-hash>.tjma` and JIT native blobs `<key-hash>.tjmb`, 0600, temp file + atomic rename; after restart artifacts validate by hash + dependency stat and JIT blobs validate by key + blob hash/layout |
| `--jit-warmup` | precompile all eligible functions before entry; together with `--cache-socket --cache-dir` this warms `.tjmb` blobs and makes later runs hit persistent shared native code before execution |
| `--cache-compile-jobs N` | max concurrent daemon compile child processes (default 1, range 1-16; default 1 keeps peak memory lowest) |
| `--cache-verify` | client forces full artifact FNV-1a hash recomputation; default trusts same-user 0600 socket daemon, checking only header/ranges/deps stat |
| `--compile-artifact OUT` | expand imports and compile source into a precompiled artifact file |
| `--artifact FILE` | directly mmap and execute precompiled artifact (still validates magic/version/header/hash/ranges) |
| `--no-module-cache` | disable Phase 1 source/expanded/path cache (Phase 2 artifact cache still independent) |

`--json` memory report adds:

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

With JIT enabled, `--json`'s `jit` object adds (other fields unchanged):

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

`--cache-stats` output:

```json
{"version":1,"hits":1,"misses":1,"compiles":1,"invalidations":0,
 "evictions":0,"bytes":1496,"entries":1,"max_bytes":67108864,
 "jit_hits":5,"jit_misses":5,"jit_puts":5,"jit_evictions":0,
 "jit_bytes":10808,"jit_entries":5,"jit_max_bytes":67108864}
```

Zygote `--zygote` preload also passes through Phase 1 cache: after parent
compiles top-level program and expands common modules, raw source, expanded
source, path resolution and `Program` stay in parent address space; forked
children share read-only pages through COW without re-reading/re-expanding.
`--cache-socket` can combine with `--zygote` so the parent fetches the daemon's
shared mmap artifact first; child functions compiled on demand also read shared
JIT blobs from the same daemon.

## 2. Phase 1: In-Process Stat-Validated Cache

### 2.1 Cache Key and Data

Each file cache entry uses this fingerprint key:

```text
canonical_path, dev, ino, size,
mtime_sec, mtime_nsec, ctime_sec, ctime_nsec
```

* When available, path is canonicalized with `realpath`, so relative/absolute
  paths to the same file hit the same entry;
* Before every read, `stat` and validate all fields; any change is a miss;
* Each entry stores on demand:
  * **raw source**: original bytes + content FNV-1a 64-bit hash;
  * **expanded source** (when context-independent): prefix + expanded body +
    transitive dependency list `TjImportDeps`;
  * **path resolution**: LRU table `(current_path, resolution env, import
    relative path) -> resolved path` (max 512 entries).

Expansion/path resolution also depend on runtime environment (relative package
dir, `stdlib` fallback, `TJ_PATH`). Expanded/path cache additionally carries
context `cwd + "\n" + TJ_PATH` so one daemon handling requests with different
cwd/`TJ_PATH` never reuses stale expansion results.

### 2.2 Import Expansion and Dependency Graph

`tj_expand_imports_ex(src, len, current_path, out_len, deps_out, err, errcap)`
during preprocessing `import`:

1. For each file, check raw cache first; on hit, copy/construct expansion input
   without another `read(2)`;
2. If file expansion does not depend on dynamic import numbering (`ctx.dyn_id`
   unchanged), check/write expanded cache so repeated imports do not recursively
   re-expand;
3. Check path resolution cache before resolving relative path/bare package name;
4. Record each dependency's canonical path, stat fingerprint and content FNV-1a
   hash, finally sort by path and compute `graph_hash` (FNV-1a over all
   dependencies), writing into `deps_out` and artifact header.

Public API (`imports.h`):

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

Phase 1 raw/expanded/path caches are thread-safe (pthread mutex); global LRU
eviction by bytes, evicting least recently used entries beyond `max_bytes`,
counting `evictions`.

## 3. Phase 2: ModuleArtifact and Shared mmap

### 3.1 Serializable `ModuleArtifact`

Address-independent, immutable-after-compile parts of `Program` are packed into
one read-only blob:

```text
TjArtifactHeader (216 B, versioned)
  code            bytecode
  consts          constant descriptors (nconsts * 8 B)
  strings         string bytes + wide numeric literals
  names           name table
  keys            property key table (nkeys * 8 B)
  asm_words       inline asm instructions (asm_len * 4 B)
  asm_snips       asm snippet table (nasm * 8 B)
  funcs           function metadata (nfuncs * 24 B read-only fixed records)
  externs         FFI extern function records (nexterns * 32 B)
  ffi_structs     FFI struct table (nffi_structs * 16 B)
  ffi_fields      FFI field table (nffi_fields * 16 B)
  dep_records     dependency records (dep_count * 72 B)
  dep_paths       dependency canonical paths (NUL-terminated concatenated strings)
```

Key constraints:

* magic = `0x414D4A54` (`TJMA`), version = `TJ_ARTIFACT_VERSION` (currently 4);
  header size/total size/each section offset and length all in header;
* All sections 8-byte aligned; all ranges checked for bounds, alignment and NUL
  at open;
* header `hash64` is FNV-1a 64-bit hash of entire blob (skipping the `hash64`
  field's own 8 bytes); header `graph_hash` is dependency graph fingerprint;
* header `jit_program_hash` precomputed at compile/serialization covering
  immutable Program fields required by Scheme C key; client reuses directly after
  opening artifact without rescanning bytecode/consts/strings/names/funcs;
* each dependency record is 72 bytes: `dev, ino, size, mtime_sec, mtime_nsec,
  ctime_sec, ctime_nsec, content_hash, path_off, path_len`;
* `funcs` uses 24 B read-only records `code_off/code_len/name_off/name_len/arity/
  min_arity/variadic/nregs/flags/reserved/reserved2`; `TjFunc` removed runtime
  fields `hot/jit_code/jit_size`, `Program.funcs` points directly at mmap read-only
  view; all mutable runtime state lives in per-VM sparse side table:
  `func_rt_map[nfuncs]` only 4 B/function (pool byte offset, 0 = unallocated),
  only actually hot/compiled functions allocate `TjFuncRuntime` pool entries
  (`jit_code/jit_size/osr_off/hot/flags`); feedback uses
  `func_feedback_map[nfuncs]` (4 B/function) + sparse buffer array. Serialization
  clears runtime `F_COMPILED/F_COMPILING` bits, keeping only static function
  attributes;
* `TjExtern`/`TjFfiStruct`/`TjFfiField` serialize explicit fields; at open
  `ffi_structs[].fields` restored to heap arrays (`externs`/`ffi_structs` are
  writable heap copies; `code/consts/strings/names/keys/asm_words/asm_snips/funcs`
  directly point to read-only mmap views); shared pages are mapped `PROT_READ` and
  never written at runtime.

`TjArtifactHeader` writes host-endian structs directly; artifact is only for
**same machine, same ABI/endianness, same `TJ_ARTIFACT_VERSION`** daemon/client;
changing struct layout must bump `TJ_ARTIFACT_VERSION`.

Open API:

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

Failed `tj_module_artifact_open()` validation does not take ownership of `map`;
on success `Program.artifact_map` records mapping size, `tj_program_free()`
performs `munmap`.

Client fetch path uses `tj_module_artifact_validate()` once for header/range/FNV
hash validation, then `deps_fresh_validated()` and `open_validated()` reuse the
same validated header without rescanning the blob. Default `--cache-socket` for
same-user 0600 local daemon takes fast path: parse/validate header and section
ranges, verify header hash matches response hash, verify all dependency stats,
but do not rescan all bytes; `--cache-verify` restores full byte hash validation.
`--artifact` files, disk cache loads and public `tj_module_artifact_open()` always
perform full hash validation.

### 3.2 Shared fd / mmap

After successful compile the daemon writes the blob to a shared fd:

* **Linux**: prefer `memfd_create("tj-module-artifact", MFD_CLOEXEC)` via
  `SYS_memfd_create`, compatible with x86_64 and arm64;
* **macOS / other POSIX**: `mkstemp` in `$TMPDIR` (fallback `/tmp`) then
  immediately `unlink`, keeping an anonymous inode;
* uniform `ftruncate` + `pwrite`, then `lseek(fd, 0)`.

Daemon keeps fd for LRU entry; response copies fd to client via Unix socket
`SCM_RIGHTS`. Client checks size via `fstat`, then
`mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0)` and closes fd immediately;
kernel shares pages between daemon/client and same-fd mappings, read as read-only
pages (no copy of Program strings/constants). Client then independently validates:

1. total artifact size matches daemon response;
2. `tj_module_artifact_hash(map, size)` (strict mode) matches response hash;
3. artifact header validation (magic/version/header_size/total_size/hash/alignment/
   range);
4. all dependency files re-`stat`, `dev/ino/size/mtime/ctime` exactly match
   dependency records;
5. failure retries GET once; still failing returns error and CLI falls back to
   local read/compile.

### 3.3 Daemon Protocol

Unix domain socket, protocol version `TJ_CACHE_PROTO_VERSION = 1`:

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
  u32 payload_len        STATS: 128 B; GET/JIT_GET: 0
  u32 err_len
  [fd via SCM_RIGHTS when GET status=0]
```

Request string limits: path <= 1 MiB, cwd <= 64 KiB, tj_path <= 1 MiB, sum <=
4 MiB; strings MUST be NUL-terminated with no embedded NUL. `GET` path MUST be
absolute (client normalizes relative path against supplied cwd). Daemon sets 5 s
`SO_RCVTIMEO/SO_SNDTIMEO` per accepted client. Daemon is single-threaded `poll`
multiplexer: listens on listen fd and all active client fds simultaneously, each
ready connection handles one request at a time and keeps connection for
persistent clients; never blocks other clients because first holds connection
open. Request header/path parsing uses daemon-reused `CacheRequestArena`, avoiding
3 malloc/free per IPC request.

`JIT_GET` uses path field as canonical cache key (ASCII, max 255 bytes); hit
returns `status=0`, blob length/hash and shared fd; miss returns `status=2` (not
error). Concurrent misses use singleflight: first request registers pending key
and gets `MISS`; other same-key requests receive `WAIT` until first client
`JIT_PUT` (client retries every 1 ms, timeout then local compile); pending cleared
immediately on first PUT/hit; fixed 256-slot pending table (~4 KiB), auto 1 s
expiry for crashed client/rejected admission.

`JIT_PUT` sends after normal 24 B request header + path string:

```text
u32 blob_len (little-endian)
u8 blob[blob_len]   # full TjJitCodeBlob + code + relocations
```

Blob max 16 MiB. Daemon validates blob self-consistency, hash, section/relocation
bounds, reconstructs canonical key from header and compares with request path
(preventing valid blob written under wrong key), then writes anonymous shared fd
and retains per LRU limit.

For `GET`, cache key is `path + "\n" + cwd + "\n" + tj_path`. On miss/invalidation:

* Check `--cache-dir` disk artifact first (filename from key+`TJ_ARTIFACT_VERSION`
  hash): `open + mmap`, validate full artifact hash, version and all dependency
  stats; on hit open fd, insert into memory LRU and respond directly (no compile
  child, no compile CPU);
* On disk miss, fork a short-lived compile child: inside child `chdir(cwd)`, set
  `TJ_PATH`, run `tj_compile_ex_deps()` + artifact serialization; child disables
  Phase 1 source/expanded cache (one-shot compile needn't keep duplicate source)
  and calls allocator pressure relief; peak memory of large package parse/type
  check/serialize stays out of daemon parent;
* Child writes artifact blob to shared fd and sends back to parent via
  `SCM_RIGHTS`; parent waits asynchronously on result fd in `poll`, not blocking
  `STATS`/JIT requests; on result arrive parse artifact deps, insert into LRU and
  send same shared fd to all waiters;
* If request key already has compile job, later client fds join as waiters
  (singleflight, no duplicate compile); if different key and
  `active_compiles >= --cache-compile-jobs`, daemon immediately returns
  `status=4 (WAIT)`, client retries every 1 ms (default max 5000);
* On success with `--cache-dir`, child atomically writes artifact to disk before
  response (temp file + rename, 0600; after dependency change next load
  validation fails, unlinks and recompiles);
* If `size <= max_bytes`, insert into memory LRU (evict oldest if needed,
  counting `evictions`);
* Compile timeout (60 s) kills child and returns error to waiters, keeping daemon
  recoverable.

`STATS` returns 128 bytes (16 little-endian `u64`):

```text
version, hits, misses, compiles, invalidations,
evictions, bytes, entries, max_bytes,
jit_hits, jit_misses, jit_puts, jit_evictions,
jit_bytes, jit_entries, jit_max_bytes
```

Metric semantics:

* `hits`: GET hits;
* `misses`: GET misses (including deleted invalid entries recompiled);
* `compiles`: successful artifact generations;
* `invalidations`: hit entries judged invalid and deleted because dependency stat
  changed;
* `evictions`: LRU entries evicted for exceeding `max_bytes`;
* `bytes` / `entries`: currently resident artifact total bytes/entries;
* `jit_hits` / `jit_misses`: `JIT_GET` hits/misses; singleflight `WAIT` retries
  not counted as misses, final hit counted in `jit_hits`;
* `jit_puts`: accepted `JIT_PUT` count;
* `jit_evictions`: JIT blob LRU evictions exceeding `jit_max_bytes`;
* `jit_bytes` / `jit_entries`: currently resident JIT blob bytes/entries;
* `jit_max_bytes`: independent JIT blob LRU limit (default same as
  `--cache-max-bytes`).

Dependency changes cascade-invalidate: root artifact dependency list includes all
transitive import files; changing any nested dependency causes daemon to detect
that file's stat change and delete the entire root artifact entry, recompiling on
next GET; client-side `tj_module_artifact_deps_fresh()` also rechecks all
dependencies, preventing use of stale artifacts.

### 3.4 Security and Permissions

* After binding, daemon `chmod(socket, 0600)`, only current user can connect;
* Existing path unlinked only if `S_ISSOCK`; regular files/directories refused to
  prevent accidental deletion;
* On daemon exit (SIGINT/SIGTERM or normal return) unlink socket;
* Protocol validates magic/version/length/embedded NUL; artifact header, hash and
  dependency stats rechecked client side;
* Default memfd/anonymous temp artifact not persisted; macOS temp file unlinked
  immediately after creation, inode reclaimed by kernel after daemon exits; with
  `--cache-dir`, artifacts (`.tjma`) and JIT blobs (`.tjmb`) are atomically
  written to the user-specified cache dir (0600 files, full hash/key/layout
  validation on load);
* Do not place daemon socket in a shared directory writable by other users (0600
  protects socket file itself; parent directory permissions must be controlled by
  host).

## 4. Scheme C: Shared JIT Native Code

### 4.1 Cache Key and Invalidation

JIT blob key is a full struct `TjJitCacheKey`, serialized into daemon canonical
ASCII key:

```text
version:arch:compiler_version:fid:osr_bc:bytecode_len:
static_func_flags:abi_sig:program_hash:feedback_hash
```

Where:

* `arch` currently `TJ_JIT_ARCH_ARM64`;
* `compiler_version` is JIT emitter/codegen version;
* `abi_sig` is FNV-1a 64-bit hash of `sizeof(VM)`, all JIT-used `VM`/`TjFunc`/
  `TjFuncRuntime`/`Program` field offsets (including `VM.func_rt`,
  `TjFuncRuntime.jit_code/osr_off`), `TjValue` size, helper slot count and
  deopt/GC-root ABI version;
* `program_hash` covers immutable `Program`: bytecode, constant descriptors,
  strings/names table, keys, inline asm, static function metadata (excluding
  `reserved2` and runtime `F_COMPILED/F_COMPILING/F_JIT_DISABLED` bits), entry/
  `scalarized_objects`, extern/FFI structs etc.; computed uniformly by
  `tj_program_jit_hash()`; artifact serializer precomputes and writes into header
  so client first JIT no longer scans full Program;
* `feedback_hash` covers that function's `code_len` bytes of persistent type
  feedback (and whether feedback table exists); changed feedback yields new key,
  never wrongly reusing old specialization;
* `fid` and `osr_bc` distinguish functions and OSR vs non-OSR entries;
  `static_func_flags` includes loop/closure/variadic/coroutine static function
  attributes.

Guards are encoded in machine code itself; runtime type mismatch still falls back
to interpreter via existing `tj_rt_deopt` / `tj_rt_fast_deopt`; feedback signature
in key guarantees reused machine code matches compile-time feedback. Source
changes altering bytecode/constants/function metadata change `program_hash`;
compiler/VM layout changes change `compiler_version`/`abi_sig`; old entries simply
become unreachable LRU garbage, no explicit invalidation request needed.

### 4.2 Blob Format and Relocation / Deopt / GC-Root Info

Single-function JIT blob is read-only, address-independent binary:

```text
TjJitCodeBlob (128 B, little-endian fields)
  code          aligned 8, native ARM64 instructions
  relocations   aligned 8, nrelocs * 16 B TjJitReloc
```

Header fields:

```text
magic = 0x4A495442 ("JITB")
version / header_size / flags / arch / compiler_version / fid / osr_bc
code_len / code_size / code_off / osr_off
nregs / frame_bytes / save_mask / hoist_kind / hoist_param
deopt_abi / gc_root_abi
reloc_count / reloc_off / total_size / reserved(key flags)
abi_sig / program_hash / feedback_hash / blob_hash
```

`blob_hash` is FNV-1a 64-bit hash skipping its own 8 bytes. On open validates
magic/version/arch/compiler, all section alignment/bounds, metadata ranges, OSR
entry range, all key fields, relocation kind/offset/helper slot ranges and total
hash.

Relocation record 16 bytes: `offset, kind, helper, reserved`. Supported kinds:

| Kind | Meaning | Client action on hit |
| --- | --- | --- |
| `TJ_JIT_RELOC_HELPER_TABLE` | code at `offset` loads helper address from `VM.rt_helpers[helper]` | validate `helper < 23` and current VM table initialized; address supplied by each process's own `VM` |
| `TJ_JIT_RELOC_COLD_STUB` | code loads shared cold trampoline from `VM.cold_stubs[helper]` | installed by shared `STPK` stub pack (fallback rebuild on demand if absent) |
| `TJ_JIT_RELOC_NUMERIC_STUB` | code loads numeric fast-path stub from `VM.numeric_stubs[op]` | installed by shared `STPK` |
| `TJ_JIT_RELOC_NUMERIC_NEG/SQRT` | load unary numeric stub | installed by shared `STPK` |

### 4.2.1 Shared Stub Pack (`STPK`)

First client packs 19 cold trampolines, all numeric binop stubs and neg/sqrt
stubs into `STPK` (magic `STPK`), stores as special `JITB` blob: key uses
`fid=UINT32_MAX, osr_bc=-1, code_len=0, program_hash=0, feedback_hash=0`, still
bound to `arch/compiler_version/abi_sig`. Daemon publishes via shared fd like
ordinary JIT blob; client maps, validates STPK header/offset/length ranges,
`mprotect(PROT_READ|PROT_EXEC)` and points
`VM.cold_stubs[]/numeric_stubs[]/numeric_neg_stub/numeric_sqrt_stub` at shared
mapping. Multiple clients therefore no longer generate local stub pages or
repeatedly rebuild stubs per relocation; `jit.shared_bytes` includes STPK
mapping.

### 4.3 Position-Independent Code (PIC) and ASLR

All cached machine code contains no absolute host addresses:

* Runtime helper addresses load indirectly via
  `LDR X16, [X19, #offsetof(VM,rt_helpers)+slot*8]` from current process's
  `VM.rt_helpers[]` (numeric stub's VM in `x0`); no absolute addresses in literal
  pools;
* Cold/numeric stubs load via `VM.cold_stubs[]` / `VM.numeric_stubs[]` relative
  to `VM*` offsets; cross-function direct calls read `func_rt` pool's `jit_code`
  through current VM sparse `func_rt_map[callee]` offset (`Program.funcs` stays
  read-only); self-recursion/internal fast entry uses intra-function relative
  `BL/B`;
* `TjFunc`/`Program`/VM field offsets are part of ABI bound by `abi_sig`;
  different ASLR addresses and different process heap/stack/VM pointers reuse same
  machine code directly;
* Header retains `nregs`, `frame_bytes`, `save_mask`, `hoist_kind/param`,
  `osr_off`, `deopt_abi`, `gc_root_abi` and relocation dependencies; on hit
  validates and restores OSR entry and deopt/GC-root required state.

### 4.4 Client Hit and Mapping

Flow:

1. When a function reaches JIT threshold, build key from current
   `Program`/feedback and send `JIT_GET`;
2. Miss: compile locally as usual; if `--cache-socket` enabled, serialize
   generated machine code + relocs + metadata into `JITB` blob and `JIT_PUT` to
   daemon;
3. Hit: client receives shared fd, first `mmap(PROT_READ, MAP_SHARED)`, validates
   size, blob hash, all header/key fields and relocations; then tries
   `mprotect(PROT_READ|PROT_EXEC)` to make shared executable page (neither
   Linux/macOS uses RWX; macOS returns EPERM on direct
   `mmap(PROT_READ|PROT_EXEC, MAP_SHARED)`, so read-only map then mprotect after
   validation is used); on success attach mapping to `VM.jit_shared_maps`, record
   `jit_shared_bytes`, main function runtime side table `TjFuncRuntime.jit_code`
   points at `code_off` inside mapping;
4. If platform rejects file-backed executable mapping, copy from read-only shared
   mapping into local `JitChunk` then execute (still skips ARM64 codegen/JIT CPU,
   only loses cross-process page sharing); hit logic and output semantics
   unchanged;
5. On hit validate helper/stub slots referenced by relocations; if shared STPK
   installed reuse directly, else generate VM-local stubs on demand; then restore
   runtime side table `jit_code/jit_size/osr_off/flags` and execute;
6. Any connection/validation/mapping error records `jit_cache_broken` once and
   falls back to local compile, never affecting correctness.

Thus in multi-client scenarios even cold/numeric stubs reuse via shared STPK; main
function and stub native code reuse shared RX pages, avoiding per-process JIT
codegen CPU and code arena allocation.

### 4.5 Statistics Definitions

* `jit.code_bytes`: total native function code + stub code currently used by this
  VM (including logical size of cached shared main-function code);
* `jit.arena_used_bytes` / `jit.mapped_bytes`: local `JitChunk` used/mapped bytes
  in this process; on hit main function does not enter local arena, only
  on-demand rebuilt stubs;
* `jit.shared_bytes`: total `MAP_SHARED` JIT blob bytes (including header/relocs
  and `STPK` stub pack mapped back after first publish);
* `jit.cache_hits/misses/puts`: current VM JIT cache hit/miss/successful put
  counts;
* daemon `jit_hits/misses/puts/evictions/bytes/entries/max_bytes` are global
  counts.

`totals.tracked_allocation_bytes` includes both private and shared JIT mappings in
current process virtual tracked amount; for multi-process RSS/PSS comparison,
shared pages follow OS PSS/first-touch semantics rather than summing per process.

## 5. Limitations and Boundaries

* `ModuleArtifact` itself contains no JIT machine code, VM heap objects, global
  variable values or runtime module objects; JIT code is in separate Scheme C
  `JITB` blob cache;
* Artifact-backed `Program`'s `externs/ffi_structs` need small writable heap
  copies; `code/consts/strings/names/keys/asm/funcs/dependency paths` all use
  shared mmap read-only views; runtime JIT metadata only in per-VM
  `TjFuncRuntime` side table; Program `capacity` reports actual view size;
* Dependency fingerprint tracks **resolved source files**, not directory
  listings, `TJ_PATH` search dirs or FFI shared library binaries; adding a
  higher-priority package file does not invalidate old path resolution entries
  (path cache re-resolves when file unreadable); expanded cache across
  `TJ_PATH`/cwd isolated by environment context;
* Phase 1 raw cache validates by stat fingerprint (no content re-read/hash),
  matching "timestamp unchanged -> reuse cache"; Phase 2 blob hash covers content
  integrity when needed;
* Daemon is single-threaded `poll` event loop, async compile doesn't block STATS/
  JIT requests; default `--cache-compile-jobs 1` keeps peak memory lowest, raising
  concurrency linearly increases compile child peak RSS per host memory budget;
* Default fast client validation trusts same-user 0600 socket daemon (validates
  header/ranges/deps hash without rescanning all payload bytes); `--cache-verify`
  forces end-to-end byte integrity; disk cache load and `--artifact`/public open
  always full validation;
* `--cache-dir` persists both `ModuleArtifact` (`.tjma`) and Scheme C JIT native
  blobs (`.tjmb`); JIT `JIT_GET` falls back to a validated persistent `.tjmb` file
  fd on memory miss, and `JIT_PUT` atomically writes `.tjmb` on admission. Files
  are named by key hash (0600) and old files from prior versions are not
  auto-cleaned in the same dir;
* `--artifact` runs serialized bytecode without stat-checking original dependency
  source files by default (for distribution/precompile); use daemon/
  `--cache-socket` for source dependency validation;
* Artifact version/magic/layout changes require bumping `TJ_ARTIFACT_VERSION`; no
  cross-architecture/endianness compatibility guarantee;
* JIT blobs only for same architecture/compiler version/ABI ARM64 process; `JITB`
  header little-endian layout not cross-architecture/endian compatible;
* Currently cached per function (`fid` + `osr_bc`); different feedback signatures
  yield different entries; cold/numeric stubs packed as single `STPK` special
  blob; if platform rejects shared executable mapping, auto fallback to local map;
* macOS uses `mmap(PROT_READ)+mprotect(PROT_READ|PROT_EXEC)` for shared executable
  pages; if platform policy rejects, auto degrade to local read-only blob copy
  execution; with `--cache-dir`, JIT blobs are also persisted as `.tjmb` (0600,
  atomic rename) and reloaded/validated after daemon restarts;
* Shared executable pages require daemon and clients same user and ABI; daemon
  socket still belongs in protected directory.

## 6. Tests and Validation

Unit tests `tests/test_module_cache.c` cover:

* Phase 1 raw read hit/stat-change invalidation, dynamic import expansion hit,
  path resolution hit, nested dependency modification changing `graph_hash`,
  `TJ_PATH` context isolation, LRU eviction;
* `ModuleArtifact` serialization/open field-by-field comparison, read-only mmap
  ownership, bad version/hash rejection, dependency change `deps_fresh` false,
  compact 24 B `TjFunc` layout;
* Child process starts cache daemon, client resolves relative path from supplied
  cwd, second fetch hit, modified nested dependency daemon cascading invalidation
  recompiles and counts.
* `JITB` blob build/validate/header fields/code bytes/hash consistency, bad key/
  magic/code tamper/out-of-bounds relocation rejection;
* Daemon JIT_GET/JIT_PUT: miss->put->hit, shared fd mmap byte comparison, corrupt
  blob rejection, independent JIT LRU eviction and `jit_*` metrics.

Integration tests (`tests/run.sh`) additionally cover:

* `--no-module-cache` / `--json` `module_cache` metric fields;
* Daemon socket `0600`, version/initial metrics, miss->hit metrics,
  `--cache-socket` fallback local compile;
* Artifact-backed JIT (`18_jit_numeric_all`), ASM (`21_asm`), FFI (`ffi.tj`)
  execute correctly; second run on same daemon hits JIT code cache
  (`shared_bytes > 0`, `cache_hits > 0`, local `arena_used_bytes` drops) with
  byte-identical output;
* First run publishes shared `STPK` stub pack and maps it back; second run reuses
  shared function blob and stub pack; local `arena_used_bytes` drops to 0,
  shared bytes increase;
* A persistent JIT connection remains open while a second connection can still
  query `STATS` concurrently; concurrent `JIT_GET` for the same uncacheable key
  returns `MISS` on the first request and `WAIT` on the second (singleflight);
* `jit_cache_work.tj` under the cache daemon misses/puts on the first run and hits
  the shared mapping on the second, covering loop OSR/numeric add/float call paths;
  daemon `jit_hits/jit_misses/jit_puts/jit_bytes` metrics are asserted;
* root → lib → nested helper dependency cascading invalidation and `TJ_PATH`
  switching without cross-contaminating caches;
* LRU eviction of two artifacts and re-miss/recompile metrics;
* After Zygote parent preloading, `module_cache.entries/raw_misses` are nonzero and
  child tasks execute normally.
* Phase A/B additions: `--compile-artifact`/`--artifact` execution and corruption
  rejection, `--cache-dir` restart disk hit (`compiles=0/misses=0`) and dependency
  change invalidation, `--cache-verify` strict validation, `STATS` not blocking
  during asynchronous compilation (<0.5 s), same-key waiter merging and
  `WAIT`/retry under `--cache-compile-jobs 1`;

Run instructions:

```sh
make clean && make -j4
make test

# UBSan full validation
make clean && make -j4 \
  CFLAGS='-std=c11 -O1 -g -Wall -Wextra -Werror -pthread -fsanitize=undefined -fno-sanitize-recover=undefined' \
  LDFLAGS='-fsanitize=undefined'
make tests/test_module_cache \
  CFLAGS='-std=c11 -O1 -g -Wall -Wextra -Werror -pthread -fsanitize=undefined -fno-sanitize-recover=undefined' \
  LDFLAGS='-fsanitize=undefined'
./tests/run.sh
```
