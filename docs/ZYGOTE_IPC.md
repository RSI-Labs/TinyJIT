# TinyJIT Zygote IPC Guide

This document explains how to start TinyJIT's Zygote service and submit tasks
over IPC from a resident host process using a Unix domain socket. CLI
`--zygote-call` is suitable for debugging; agent supervisors, task schedulers and
other resident hosts should use the IPC client described here to avoid starting
a new `tj` client process for each task.

## 1. Architecture Recap

```text
              +-------------------------------+
host/agent -->| persistent IPC client process |
              | Unix domain socket            |
              +---------------+---------------+
                              | one connection per task
                              v
              +-------------------------------+
              | prewarmed TinyJIT Zygote parent|
              | VM + Program + constants + mods|
              | loaded FFI / compiled JIT pages|
              +---------------+---------------+
                              | fork() + COW
                              v
              +-------------------------------+
              | short-lived child per task    |
              | read file / run fn / output / exit |
              +-------------------------------+
```

- The parent executes top-level preload once at startup, then single-threadedly
  accepts/reaps.
- Each connection forks one child inheriting VM/heap/modules/constants/JIT code
  pages/FFI libraries.
- A child triggers COW only when writing its own stack/heap/module fields; on
  exit resources are released and no mutable state or memory leak returns to the
  parent.

### Preload and Phase 1/Phase 2 Module Cache

During `--zygote` startup the parent compiles and expands top-level imports; all
raw source bytes, context-independent expanded source, dependency graph and path
resolution results enter the Phase 1 in-process cache (`src/imports.c`, validated
by canonical path + `dev/ino/size/mtime_ns/ctime_ns`). After preload these cache
pages stay read-only and each forked task child shares them through COW without
re-reading or re-expanding common modules; `--json` `module_cache.entries/
raw_misses` confirms preload populated the cache.

With a Phase 2 cache daemon, add `--cache-socket` to the Zygote server:

```sh
./tj --cache-daemon /tmp/tinyjit-cache.sock &
./tj --cache-socket /tmp/tinyjit-cache.sock --zygote /tmp/tinyjit.sock app.tj
```

The parent fetches a validated `ModuleArtifact` from the daemon and opens
bytecode/constants/name tables via shared read-only mmap; forked children keep
sharing those mmap pages, while resident VM heap and JIT code pages use the
normal Zygote COW mechanism. `--cache-socket` also enables Scheme C shared JIT
native-code cache: compiled function machine code keyed by program hash + type
feedback signature is written to the daemon and reused by other processes.
See [docs/MODULE_CACHE.md](MODULE_CACHE.md).

## 2. Starting the Server

Direct listen (recommended):

```sh
./tj --zygote /tmp/tinyjit.sock examples/zygote_app.tj
```

Alias:

```sh
./tj --zygote-socket /tmp/tinyjit.sock examples/zygote_app.tj
```

Startup prints to stderr:

```text
tinyjit: zygote ready on /tmp/tinyjit.sock (pid 12345)
```

Optional flags:

```sh
# JIT/interpreter configuration inherited by children
./tj --no-jit --zygote /tmp/tinyjit.sock examples/zygote_app.tj
./tj --jit-threshold 4 --zygote /tmp/tinyjit.sock examples/zygote_app.tj

# Preload uses arg()/str_arg()
./tj --arg 7 --zygote /tmp/tinyjit.sock examples/zygote_app.tj

# Inspect parent JIT state/stats after preload
./tj --dump-jit --zygote /tmp/tinyjit.sock examples/zygote_app.tj
./tj --stats --zygote /tmp/tinyjit.sock examples/zygote_app.tj
```

### Top-level Code Is Preload; Tasks Are Named Functions

Top-level `app.tj` code runs **once** in the parent to initialize common modules,
globals and optional JIT warmup. Zygote tasks are invoked by function name:

```text
// examples/zygote_app.tj
module Counter {
  let value = 0;
  fn add(n) {
    value = value + n;
    return value;
  }
}
fn add_task(n) {
  return Counter.add(n);
}
fn greet_task(name) {
  print("hello", name);
  return len(name);
}
```

Top-level code only defines modules/functions and does not run tasks; requests
then call `add_task` or `greet_task`. Each child gets a COW copy of parent module
state, so two `add_task --arg 5` calls each start from initial `value=0` without
cross-task pollution.

Preload must leave no active background resources:

- No active `pthread` workers after preload;
- No long-lived network/async event loops (ready/wait tasks, fd watches) or
  active fibers/child handles (`tj_vm_async_after_fork` drops inherited scheduler
  state);
- Read-only data needed globally can be initialized during preload; task writes
  never propagate back to parent.

### Raw Memory (`raw_ptr<T>` / `raw_slice<T>`) in Zygote

`raw_alloc<T>` underlying zeroed host memory (`calloc`/large anonymous `mmap`) and the GC-heap 4-cell raw wrapper are
ordinary pages in a process address space:

- Buffers created in preload via `raw_alloc`/`raw_slice_from_address` are
  inherited by `fork()`; parent/child page tables point to the same physical
  pages. Reads share pages; any write triggers COW and creates a private copy, not
  visible to the other side.
- Stored 64-bit addresses are valid only in the **current process** address
  space. Never treat raw addresses as cross-process shared memory,
  `mmap(MAP_SHARED)` or IPC handles; COW pages are not mutually observable shared
  memory, and task return values cannot safely carry bare addresses into child-
  private memory back to host/parent.
- Read-only raw buffers kept in preload are best treated as read-only by all
  tasks; tasks needing mutation should `raw_alloc` their own copy in the child
  (reclaimed at exit or explicitly freed). Do not rely on raw-address state across
  tasks; child modifications/frees affect only its COW copy.
- Raw wrappers are inherited with the VM heap; `raw_free_memory` in a child frees
  the image copy in the child address space, not the parent buffer. Alias/double-
  free/dangling rules match single-process semantics; `pthread_vm_after_fork`
  cleans inherited concurrency state without tracking/freeing raw memory.
- Preload parent must remain quiescent (no active pthread/async/fiber); raw memory
  creates no threads, but custom FFI/native code running background work on raw
  buffers must stop before fork.

## 3. Debug First with the CLI

```sh
./tj --zygote-call /tmp/tinyjit.sock add_task --arg 5
# 5

./tj --zygote-call /tmp/tinyjit.sock greet_task --str-arg tiny
# hello tiny
# 4
```

Argument rules:

- All `--arg N` become integer positional arguments to the target function and
  also populate `arg(0..)`.
- Optional `--str-arg S` is appended as final string argument and populates
  `str_arg()`.
- Task `print()` is captured; client outputs captured stdout first.
- If return value is non-`nil`, client then prints the formatted return value.
- Task throw/runtime error returns non-zero client exit code and writes error
  text to stderr.

Note: each `tj --zygote-call` still starts a new `tj` client process. For
low-latency IPC use a persistent client below.

### 3.1 Fast CLI Client: `tinyjit-ipc-cli`

`tj --zygote-call` launches the full `tj` executable (compiler/VM code mapping
and initialization), so it is not ideal as a high-frequency agent shell hot path.
The repository provides a standalone ultra-thin binary `tinyjit-ipc-cli`: links
only libc/libSystem, contains no compiler, VM, heap, JIT, FFI or network stack;
on startup it only parses arguments, sends one Unix socket request and forwards
output.

Build:

```sh
make                 # builds both tj and tinyjit-ipc-cli
make ipc-cli         # builds only tinyjit-ipc-cli
```

Usage (fully compatible with Zygote protocol v1; output/error/exit conventions
match `tj --zygote-call`):

```sh
tinyjit-ipc-cli SOCKET FUNCTION [--arg N]... [--str-arg S]
tinyjit-ipc-cli --socket SOCKET FUNCTION [options]
TINYJIT_SOCKET=SOCKET tinyjit-ipc-cli FUNCTION [options]
```

Examples:

```sh
./tinyjit-ipc-cli /tmp/tinyjit.sock add_task --arg 5
TINYJIT_SOCKET=/tmp/tinyjit.sock ./tinyjit-ipc-cli greet_task --str-arg tiny
./tinyjit-ipc-cli -s /tmp/tinyjit.sock echo_task --arg 2 --str-arg hello
```

Conventions:

- `--socket`/`-s` takes precedence over positional socket; with only `FUNCTION`,
  socket is resolved from `--socket`, `TINYJIT_SOCKET`, then `TJ_SOCKET`;
- Up to 64 `--arg N`, same range as `tj --zygote-call` (29-bit `int`);
- `--str-arg S` accepts arbitrary non-NUL bytes up to 16 MiB;
- On success stdout first prints captured task `print`, then non-`nil` return
  value (auto newline); task runtime errors go to stderr with exit code 1;
  local/protocol/connection errors exit code 2;
- Startup optimizations: `-Os`, omitted unwind/frame-pointer, `-Wl,-dead_strip`
  (macOS) or `-Wl,--gc-sections -Wl,--strip-all` (Linux), stack small buffers, no
  stdio buffering, single `writev` request, direct `write`/`writev` output;
  current macOS arm64 binary is about **34 KB**.

`tinyjit-ipc-cli` avoids loading the full `tj` executable per shell call; if an
agent can keep a resident connection it should use direct IPC.

## 4. Recommended: Persistent IPC Client

Reference clients:

```text
examples/zygote_client.py
examples/agent_supervisor.py
```

`ZygoteClient` class and CLI entry:

```sh
python3 examples/zygote_client.py /tmp/tinyjit.sock add_task --arg 5
python3 examples/zygote_client.py /tmp/tinyjit.sock greet_task --str-arg tiny
```

Reuse one client object in a persistent Python supervisor:

```python
import sys
sys.path.insert(0, "examples")
from zygote_client import ZygoteClient

client = ZygoteClient("/tmp/tinyjit.sock")

status, stdout, result, error = client.call("add_task", int_args=[5])
if status != 0:
    raise RuntimeError(error.decode())
print("result:", result.decode())

status, stdout, result, error = client.call("greet_task", str_arg="tiny")
print(stdout.decode(), end="")
```

Key points:

- **Keep the host process resident**; do not re-exec `tj --zygote-call` per task.
- Each `call()` creates one Unix socket connection; protocol defines **one
  connection carries one request/response**, and the server closes it after the
  task.
- Connection setup/teardown is cheap; a resident IPC connection avoids repeated
  process startup.
- Multiple host threads/coroutines can concurrently open connections; the server
  forks one independent child per connection for concurrent execution.

## 5. Binary IPC Protocol Specification

Enough to implement a client in C/Rust/Go/Node/Java in any language.

### 5.1 Transport

- Socket type: `AF_UNIX` + `SOCK_STREAM` (Unix domain socket);
- Server sets socket file permission `0600`;
- One connection handles one task request; connection closes after response;
- Byte order: all `u32`/`i32` fields are **little-endian**;
- Fields are packed with no alignment padding.

### 5.2 Request Frame

| Offset/order | Type | Meaning |
| --- | --- | --- |
| 1 | `u32` | magic = `0x544A5A59` |
| 2 | `u32` | version = `1` |
| 3 | `u32` | `fn_len`, function name UTF-8 byte length, `1..1024` |
| 4 | `u8[fn_len]` | target function name (no padding) |
| 5 | `u32` | `n_int_args`, integer arg count, `0..64` |
| 6 | `i32[n_int_args]` | integer arguments (two's complement, little-endian) |
| 7 | `u32` | `has_str_arg`, `0` or `1` |
| 8 | `u32` | if `has_str_arg=1`, string byte length (`0..16 MiB`) |
| 9 | `u8[str_len]` | if `has_str_arg=1`, raw string bytes (may contain NUL) |

Argument mapping:

- `n_int_args` integers pass to target function in order;
- if `has_str_arg=1`, string passes as final function argument (may contain NUL);
- integers also write `arg(0..)` (first 16), string also writes `str_arg()`;
- function name must exist in the server Program compiled at startup (e.g.
  `add_task`);
- server does not dynamically compile/run new task source.

### 5.3 Response Frame

Response header is 7 `u32` = 28 bytes:

| Order | Type | Meaning |
| --- | --- | --- |
| 1 | `u32` | magic = `0x544A5A59` |
| 2 | `u32` | version = `1` |
| 3 | `u32` | `status`: `0` success, `1` VM/task error, `2` server internal/oversize error |
| 4 | `u32` | `has_result`: `0` or `1` |
| 5 | `u32` | `result_len` |
| 6 | `u32` | `stdout_len` |
| 7 | `u32` | `stderr_len` |

Followed by contiguous raw bytes:

```text
u8[result_len]   # if has_result=1, task return value formatted like print
u8[stdout_len]   # captured task print() stdout bytes
u8[stderr_len]   # error message bytes (empty on success)
```

Constraint: `result_len + stdout_len + stderr_len <= 64 MiB`.

### 5.4 Status and Error Conventions

- `status == 0`: task completed normally;
- `status == 1`: function missing, wrong arity, `throw`, runtime error, etc.;
  `stderr` contains VM error message;
- `status == 2`: server internal error or response size limit exceeded;
- client seeing EOF before full 28-byte header/payload should treat it as
  protocol error;
- client MUST validate magic/version and length limits before allocating buffers.

### 5.5 Python Protocol Snippet

Core logic from `examples/zygote_client.py`:

```python
import socket, struct

MAGIC = 0x544A5A59
VERSION = 1

def recv_exact(s, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = s.recv(n - len(buf))
        if not chunk:
            raise RuntimeError("connection closed")
        buf += chunk
    return bytes(buf)

def call(socket_path, function_name, int_args=(), str_arg=None):
    fn = function_name.encode()
    req = bytearray(struct.pack("<3I", MAGIC, VERSION, len(fn)))
    req += fn
    req += struct.pack("<I", len(int_args))
    for v in int_args:
        req += struct.pack("<i", v)
    if str_arg is None:
        req += struct.pack("<I", 0)
    else:
        raw = str_arg.encode()
        req += struct.pack("<2I", 1, len(raw)) + raw

    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(socket_path)
    s.sendall(req)
    hdr = recv_exact(s, 28)
    magic, version, status, has_res, rlen, olen, elen = struct.unpack("<7I", hdr)
    if magic != MAGIC or version != VERSION:
        raise RuntimeError("bad response")
    payload = recv_exact(s, rlen + olen + elen)
    s.close()
    result = payload[:rlen]
    stdout = payload[rlen:rlen + olen]
    stderr = payload[rlen + olen:]
    return status, stdout, result if has_res else None, stderr
```

### 5.6 Implementation Checklist for Other Languages

1. `socket(AF_UNIX, SOCK_STREAM)` connect to server socket path;
2. Write little-endian request frame per table;
3. Loop `recv` until 28-byte response header is full;
4. Parse lengths and receive `result_len + stdout_len + stderr_len` bytes;
5. Handle success/failure by `status` and close connection;
6. Reuse the call logic in a resident host (creating/closing one connection per
   call is fine).

## 6. Timeouts, Cancellation and Limits

Current implementation:

- Server `fork()`s one child per connection; child runs task until completion or
  process exit;
- Server parent non-blockingly reaps exited children;
- Currently **no built-in `--zygote-timeout` flag**; if a task may loop forever,
  host should kill the child process/group (response returns no child PID;
  adding timeout/PID fields to protocol/CLI is possible);
- Closing client connection does not automatically kill a running server task
  child;
- Server accepts one connection at a time and forks immediately; children run
  concurrently;
- Parent refuses to overwrite non-socket paths, and cleans up stale socket files
  at the same path on startup.

## 7. Security and Isolation Boundaries

- Zygote is **process-level isolation** (COW memory, independent heap/stack/
  exit), not a security sandbox;
- Socket permission `0600` restricts to same-user local access; do not expose to
  untrusted users;
- Child closes inherited fds except task socket and redirects standard fds to
  `/dev/null`; task `print` is captured via VM output stream, not polluting parent
  stdout;
- Tasks still inherit parent cwd, env, uid/gid and filesystem permissions; for
  untrusted code add OS user isolation, containers or rlimit/seccomp;
- Preloaded parent must be quiescent (no active pthread/network/async task/fiber/
  child), otherwise forked child behavior is unreliable.

## 8. Performance Guidance

**Hosts should stay resident and use the IPC protocol directly** against the
Zygote server; shell-only agents use `tinyjit-ipc-cli`; `tj --zygote-call` is
only for manual/script debugging.

## 9. Quick Validation Flow

```sh
# Terminal 1: start prewarmed parent
./tj --zygote /tmp/tinyjit.sock examples/zygote_app.tj

# Terminal 2: debug call or resident Python client
./tj --zygote-call /tmp/tinyjit.sock add_task --arg 5
./tinyjit-ipc-cli /tmp/tinyjit.sock add_task --arg 5
TINYJIT_SOCKET=/tmp/tinyjit.sock ./tinyjit-ipc-cli add_task --arg 5
python3 examples/zygote_client.py /tmp/tinyjit.sock add_task --arg 5
python3 examples/zygote_client.py /tmp/tinyjit.sock greet_task --str-arg tiny
```

Verify isolation:

```sh
./tj --zygote-call /tmp/tinyjit.sock add_task --arg 5   # 5
./tj --zygote-call /tmp/tinyjit.sock add_task --arg 7   # 7, not 12
```

After stopping the server, socket file is cleaned up; SIGTERM/SIGINT also exit
cleanly.

## 10. How an AI Agent Supervisor Starts and Uses IPC

If the AI agent is a Python/Node/Go/Java supervisor, manage TinyJIT Zygote as a
**resident child process**, not re-executing `tj` per task:

```text
agent startup:
    spawn ./tj --zygote <socket> app.tj
    wait for socket
    create persistent ZygoteClient

agent runtime (per task):
    client.call("task_fn", int_args=[...], str_arg="...")
    read captured stdout / result / error

agent exit/error:
    terminate zygote child; wait; kill if necessary
    clean temp socket directory
```

Reference implementation `examples/agent_supervisor.py`:

```sh
python3 examples/agent_supervisor.py
```

```python
from examples.agent_supervisor import TinyJitZygoteSupervisor

with TinyJitZygoteSupervisor("examples/zygote_app.tj") as zygote:
    out, result = zygote.call("add_task", int_args=[5])
    print(out.decode(), result.decode())

    out, result = zygote.call("greet_task", str_arg="agent")
    print(out.decode(), result.decode())
```

`TinyJitZygoteSupervisor`:

1. Creates a `0700` temp dir and socket path;
2. Starts `./tj --zygote SOCKET app.tj` as resident parent;
3. Polls socket file readiness and checks parent hasn't exited early;
4. Reuses one `ZygoteClient` for arbitrary tasks;
5. On exit `terminate -> wait -> kill` cleans parent and socket dir.

In production, systemd/launchd/supervisor can manage `tj --zygote` with a fixed
socket path, so agent restarts do not affect the Zygote service.

### Important: Does Task Source Need Dynamic Compilation?

The Zygote service Program is fixed when `app.tj` starts; task functions MUST be
predefined in `app.tj`. Suitable AI agent design:

- Provide generic controlled functions in `app.tj`, e.g.
  `run_task(spec_json)`, file operations, JSON parsing, HTTP requests, FFI
  wrappers;
- Each task passes only arguments over IPC; child executes corresponding function
  and returns result.

If the agent needs to run **brand-new arbitrary `.tj` source** every time, current
Zygote mode does not support compiling that source on the server; options:

1. Ordinary cold start `./tj task.tj` (compile per task, suitable for strong
   isolation); or
2. Fixed `app.tj` embeds a task interpreter/limited operation set driven by
   arguments; or
3. Later extend a mode compiling task source inside a child process.

Also, current server has no built-in task timeout/cancel; untrusted or potentially
infinite agent tasks should be managed by an outer worker/sandbox, reclaiming
the Zygote worker process on timeout or using OS-level rlimit/container limits.
