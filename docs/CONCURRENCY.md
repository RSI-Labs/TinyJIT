# TinyJIT Concurrency Model

## Summary First

The TinyJIT main VM is a **packed-heap, moving-GC, single-threaded** runtime that
also provides three levels of concurrency:

- **Real `async/await` event loop**: calling an `async fn` creates a task and
  pushes it onto the ready queue. A single-threaded scheduler uses kqueue (macOS) /
  epoll (Linux) to wait simultaneously for task completion, timer deadlines and
  fd readability/writability. It supports combinators, cascading cancellation,
  timeouts, error propagation, deadlock detection and automatic drain.
- **Cooperative fibers**: `coroutine`, `yield`, `thread` containing `yield`, and
  `spawn` share a `ucontext` fiber runtime returning a 4 B `HJ_FIBER` handle.
  Coroutines execute only on `resume`/`send`/`await`; async/spawn tasks enter the
  event loop and are scheduled automatically.
- **Real OS pthreads**: `pthread fn`, `pthread f(args)`, `pthread_spawn` and
  `pthread_create` use POSIX `pthread_create`. Each worker owns an independent
  VM, heap and GC; arguments and results are deep-copied; shared state is passed
  through global atomic/mutex/cond handles.

`async/await` remains **single-VM, single-OS-thread and non-preemptive**:
CPU-bound tasks block other tasks in the same event loop. Use `pthread`, child
processes, or `parallel for` / `parallel foreach` for multi-core work. Parallel
loops dispatch isolated worker-VM jobs through the per-VM pthread worker pool
when the body is parallel-safe; mutable shared state must use atomic handles or
raw non-GC memory.

`raw_ptr<T>` / `raw_slice<T>` (aliases `raw_memory_ptr<T>` /
`raw_memory_slice<T>`) provide raw memory views not managed by GC. Fibers/tasks in
one VM share an address space, but GC neither keeps raw memory alive nor frees
it. Pthread deep copies copy only the bare address value, not underlying memory;
callers explicitly manage synchronization and lifetime across threads/fibers.
See `docs/LANGUAGE.md` Section 8.3 (or `docs/AGENT_SPEC.md`).

## Syntax and Calls

### Coroutine / yield

```text
coroutine fn gen(n) {
  let i = 0;
  while (i < n) {
    let received = yield i * 10;
    if (received != nil) { print("got", received); }
    i = i + 1;
  }
  return -1;
}

let c = gen(3);           // only creates a fiber, does not run the body
print(resume(c));         // run to the first yield, returns 0
print(send(c, 5));        // resume with 5 as yield value, returns 10
print(coroutine_done(c)); // false before finish, true after finish
```

| Form | Semantics |
| --- | --- |
| `coroutine fn f(...) {}` / `coroutine f(...) {}` | declare a coroutine |
| `yield expr;` / `let x = yield expr;` | suspend the current fiber; on resume the expression yields the sent value |
| `resume(co[, value])` | resume from the last yield, returning the next yielded value or final return value |
| `send(co, value)` | equivalent to `resume(co, value)` |
| `coroutine_done(co)` | whether the fiber has finished |

### Async / await

```text
async fn leaf(x) { return x * x; }
async fn mid(x) { return await leaf(x) + await leaf(x + 1); }

let task = mid(3);
print(await task);   // 25
print(await 9);      // ordinary values pass through as 9

let a = leaf(2);
let b = leaf(3);
print(await_all([a, b]));   // [4, 9]
```

Calling an `async fn` creates a task, copies arguments/closure environment and
pushes the task onto the ready queue. Its body starts when the event loop
schedules it and runs until `await` / `yield` / `sleep_async` / an fd wait yields
the CPU. The call itself does not execute the body synchronously. After top-level
code ends, remaining async/spawn tasks are drained automatically, so `await` is
not the only way to start tasks.

| Call | Semantics |
| --- | --- |
| `async fn f(...) {}` / `async f(...)` | declare an async function; body is scheduled by the event loop; `async fn(...) { ... }` works as lambda, class method and module member |
| `await expr` | wait for a task and return its result; ordinary values pass through; inside async, waiting on a pthread handle waits for the per-VM self-pipe completion notification (no timer polling); task errors are rethrown here |
| `sleep_async(ms)` / `async_sleep(ms)` | current task waits for a timer deadline; `sleep_ms(ms)` inside async takes the same path |
| `run_event_loop([timeout_ms])` / `async_run([timeout_ms])` | drain the event loop, returning the number of tasks completed in this call; timeout returns early leaving tasks pending; callable inside async to drive other tasks |
| `task_done(task)` / `async_done(task)` | whether the task is complete (including failed/cancelled) |
| `task_cancel(task)` / `async_cancel(task)` | cancel a task and cascade-cancel its child tasks and current await target; waiting tasks become complete immediately, running tasks stop at the next checkpoint |
| `await_all(tasks)` / `async_all(tasks)` | wait for a task array and return result array; a failed task throws; does not auto-cancel remaining tasks |
| `await_any(tasks)` / `await_race(tasks)` / `async_race(tasks)` | return the first completed (by completion sequence) task result; failed tasks throw; does not auto-cancel the rest |
| `await_timeout(task, ms)` / `with_timeout(task, ms)` | deadline wait; timeout cancels the target task chain and throws `"await timeout"` |
| `async_pending()` | number of currently scheduled, unfinished tasks |

Error and cancellation semantics:

- An uncaught `throw` in a task keeps the original value; a runtime error keeps
  its formatted error text. `await` observing a failed task rethrows it, catchable
  with `try/catch`; `error_observed` prevents the same error from being reported
  again as an "unobserved error" during final drain.
- A failed task with no observer reports `uncaught throw` when the event-loop
  drain ends (including automatic drain before program exit).
- Cancelling a waiting task immediately sets it to DONE/cancelled, wakes waiters
  and frees its C stack/context/value stack. Cancelling a running task only sets a
  flag; it throws `"task cancelled"` at the current task's next
  `await`/`yield`/`sleep`/fd-wait checkpoint or on self-cancel.
- `await_all` / `await_any` do not auto-cancel sibling tasks on failure or first
  completion; use explicit `task_cancel` or `await_timeout`.

Combinator / event-loop example:

```text
async fn work(ms, v) {
  sleep_async(ms);
  return v;
}

let t0 = monotonic_ms();
let a = work(120, "a");
let b = work(120, "b");
let both = await_all([a, b]);       // both timers run concurrently, ~120ms total
print(both);                        // [a, b]

async fn hang() { await sleep_async(5000); return 1; }
try {
  await_timeout(hang(), 20);
} catch (e) {
  print(e);                         // await timeout
}
print(async_pending());             // 0: timeout cancelled the target chain
```

If waiting tasks exist but no ready task, timer, or wakeable fd can make
progress, the event loop reports
`async deadlock: no ready task, timer, or fd can make progress` instead of
hanging forever.

### Thread / spawn / join

```text
thread fn task(name, v) {
  print("start", name);
  yield v;
  print("end", name);
  return v * 2;
}

let a = task("a", 1);
let b = task("b", 2);
print(resume(a));    // start a, 1
print(resume(b));    // start b, 2
print(resume(a));    // end a, 2

let s = spawn task("s", 5);  // scheduled fiber, driven by event loop/await/join
print(join(s));              // start s / end s / 10
```

`thread fn` / `thread f(args)` containing `yield` share the coroutine fiber
runtime; `thread fn` without `yield` automatically runs as a real pthread.
`spawn f(args)` accepts any non-builtin function value, creates a scheduled fiber
and returns a task handle; `join(task)` is equivalent to `await task` for fibers
and also waits for real pthread handles.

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
  return n;
}

let a = worker(200000, counter);              // calling pthread fn starts an OS thread
let b = pthread worker(200000, counter);      // or use the pthread prefix
let c = pthread_spawn(worker, [1000, counter]); // arbitrary function value + args array/args
print(pthread_join(a), join(b), join(c), atomic_load(counter));
```

- Each VM lazily maintains a **pthread worker pool**: spawned jobs are assigned to
  an idle pooled thread when available, otherwise a new 1 MiB-stack worker is
  created. A job still creates an independent `VM`, heap, GC, value stack and
  function metadata clone; it shares the Program's read-only bytecode/constant
  bytes/name table. Workers can independently run JIT code.
- Arguments, closure captures, arrays, Maps, objects and structs are deep-copied
  when creating a thread and when joining the return value (up to 64 levels);
  ordinary heap objects are not shared. Cross-thread array modification should use
  return values or a synchronization design.
- For `raw_ptr<T>` / `raw_slice<T>` arguments/returns, pthread deep copy copies
  only the **4-cell wrapper and bare address value**, not the underlying
  `calloc`/FFI memory. It can therefore represent explicitly shared non-GC
  memory, but read/write synchronization, bounds, dangling pointers and free
  timing are entirely the caller's responsibility (use atomic/mutex/manual
  protocols). Never convert an ordinary GC-heap object address into a raw pointer
  passed to a worker: both GCs move and reclaim objects independently.
- Global synchronization primitives live in a process-level registry; handles
  are 29-bit ints passable across workers:
  - `atomic(initial)` / `atomic_load/store/add/sub/exchange/cas/free`
  - `mutex()` / `mutex_lock/trylock/unlock/free`
  - `cond()` / `cond_wait/signal/broadcast/free`
  - compatibility aliases: `pthread_create`, `pthread_mutex_init/lock/trylock/unlock/destroy`,
    `pthread_cond_init/wait/signal/broadcast/destroy`, `pthread_sleep_ms`
- Uncaught worker errors are stored on the thread record and rethrown by parent
  `join`/`await` as `pthread failed: ...`; parent VM destruction joins and cleans
  up unreclaimed threads.
- Each VM using pthreads **lazily creates one shared self-pipe set**
  (`PthreadVmState.wake_r/wake_w`). On completion a worker atomically writes
  `done=true` then writes 1 byte; the event loop waits on the read end, wakes all
  waiters at once when readable, then immediately `pthread_join`s. The VM has
  only one wake-fd set, not growing with thread count, and no 1 ms polling.
- In async tasks, `await`/`join` on pthread handles, `mutex_lock`/
  `mutex_lock_async`, and `cond_wait`/`cond_wait_async` suspend the fiber waiting
  for unlock/signal/worker-completion self-pipe notifications without blocking
  other async tasks in the same VM. Synchronous contexts still use native
  `pthread_join`/`pthread_mutex_lock`/`pthread_cond_wait`.
- Cancelling a pthread wait only clears that entry's `claimed` flag and cancels
  the wait; it does not kill the worker. The entry remains in the thread table
  and can be joined/awaited later or reclaimed at VM exit.
- Async `mutex_lock` uses trylock + wait-queue retries; `mutex_unlock` writes
  notifications to all async waiters' VM wake pipes; `cond_wait` registers a
  waiter then releases the mutex; `cond_signal` pops one async waiter and marks
  `signaled`; `cond_broadcast` wakes async and OS waiters together.

### Parallel for / parallel foreach

```text
let sum = 0;
parallel for (let i = 0; i < 6; i = i + 1) {
  sum = sum + i;
}
parallel foreach (let x in [1, 2, 3]) {
  print(x);
}
```

Current semantics:

1. Fully parses `parallel for`, `parallel foreach`, `parallel for (let x in arr)`
   and the parenthesis-free `parallel foreach x in arr`.
2. `break`/`continue`/loop block scope follow ordinary loops.
3. For a **parallel-safe** body (no `break`/`continue`/`return`/`yield`/`await`,
   no `print` or mutating builtin calls, no mutation of outer ordinary
   variables/arrays/objects; reads of captured values, local computations,
   atomic handles, user-function calls and writes through outer `raw_ptr`/
   `raw_slice` bindings are allowed), the compiler outlines the body into a
   closure, creates a fixed result-handle array, submits one closure job per
   iteration through the pthread worker pool, then joins all handles. Atomic
   handles and raw addresses remain shared across worker VMs; ordinary heap
   values are copied per worker, so use atomic state or raw memory for results.
4. Loops that mutate outer ordinary variables, print, break/continue, or use
   unsupported constructs keep the deterministic sequential in-fiber fallback.
5. The function still records a parallel hint in `reserved`.

Real parallelism uses the reusable isolated-VM `pthread` worker pool (or POSIX
child processes). Sharing one packed heap/moving GC would require a
stop-the-world/locking protocol that conflicts with the current memory-first
design.

## Runtime Implementation

### Scheduler and Event Loop

Async state in `VM` is lazily allocated:

- `async_ready`: ring ready queue (`uint32_t` fiber index), initially NULL,
  grows 8->16... on enqueue;
- `async_driver`: fiber currently driving the event loop (main fiber or a task
  calling `run_event_loop`/`await`);
- `async_backend`: kqueue (macOS) / epoll (Linux) fd, created only on the first
  fd wait;
- `async_fd_events` / `async_fd_cap`: fd->read/write interest bitmap, doubling
  with max fd;
- `async_event_buf` / `async_event_cap`: 64-entry event buffer, allocated on the
  first fd poll;
- `async_proc_pids` / `async_proc_count` / `async_proc_cap`: pids currently
  watched by macOS kqueue `EVFILT_PROC`, grown on demand;
- `async_seq`: task completion sequence number, used by `await_any` to choose the
  first completed task and to count completions.

`TjFiber` extended fields:

- State: `READY` / `RUNNING` / `SUSPENDED` / `WAIT_TASK` / `WAIT_TIMER` /
  `WAIT_FD` / `DONE` / `DEAD`.
- Scheduling: `is_async`, `scheduled`, `async_queued`, `finish_seq`,
  `parent_index`.
- Waiting: `wait_targets/wait_ntargets/wait_cap` (one or more tasks), single-fd
  fast path `wait_fd/wait_events`, lazily allocated multi-fd list
  `wait_evlist/wait_nevents/wait_evcap` (with `revents`),
  `wait_pid/wait_pid_ready` (macOS `EVFILT_PROC`), `wait_has_deadline`,
  `wait_deadline_ns`, `wait_timed_out`.
- Errors/cancellation: `failed`, `cancelled`, `cancel_requested`,
  `error_observed`, `has_error_value`, `has_uncaught_value`, `error_value`,
  `uncaught_value`, `error[192]`.
- Independent exception jump `jmp_buf err_jmp` and `caller/index/parent_index`.
- `cleanup_fn/cleanup_data`: one-shot resource cleanup callback invoked on
  exception, cancel or fiber release/reclaim (closes async capture/pidfd fds,
  terminates child processes, frees ByteBuf, releases pthread claims or
  mutex/cond waiter list nodes).

Core loop of `tj_vm_async_drive()`:

1. `vm_async_notify_waiters()` scans `WAIT_TASK` tasks: if any target is
   DONE/DEAD or a deadline expires, move to READY and rebuild task waiting;
   scans `WAIT_TIMER`/`WAIT_FD`: move to READY on deadline expiry.
2. Drain the ready queue in FIFO order; after a task completes or suspends,
   continue the loop; tasks suspended on timer/fd/task leave the ready queue.
3. With no ready task, compute the nearest deadline and call the fd backend:
   - If `WAIT_FD` tasks exist: block in `kevent`/`epoll_wait` with timeout, up to
     64 events per round; single-fd and multi-fd waits are merged by fd interest
     bits; macOS also handles `EVFILT_PROC NOTE_EXIT` (Linux child exit joins the
     same multi-fd wait via `pidfd_open` as an ordinary readable fd);
   - Only timer/task deadlines: `nanosleep` until the nearest deadline;
   - No active waiting tasks: exit;
   - Active tasks exist but no ready/timer/fd can make progress: report
     `async deadlock`.
4. `run_event_loop(timeout)` supplies an outer overall deadline; `await_timeout`
   adds a deadline to the target task wait; lower-level fd wait timeouts serve
   operations such as HTTP, setting `wait_timed_out` on timeout.

`tj_vm_run` / `tj_vm_call_closure_rooted` / `tj_vm_call_named` automatically call
`tj_vm_async_drain(vm, false, 0)` after the main body finishes, advancing
remaining async/spawn tasks to completion; then `vm_async_report_unhandled`
reports failed tasks never observed. During Zygote fork,
`tj_vm_async_after_fork` closes inherited kqueue/epoll fds and clears scheduler
queues/tables, matching the requirement that the zygote parent be quiescent.

### Async-aware IO

The following calls suspend the current fiber automatically in an async task
context (`tj_vm_async_context(vm)`) and resume when the fd is ready, rather than
blocking the whole VM thread:

- `sock_accept` / `sock_read` / `sock_write` / `tcp_connect` (`src/net.c`);
- plain HTTP/1.1 `http_get` / `http_post` connect/send/recv and the https system
  `curl` child-process fallback capture, with overall timeout support
  (`src/os.c`);
- `sleep_ms` inside async and explicit `sleep_async`;
- `fd_read` / `fd_write` inside async: temporarily set `O_NONBLOCK`, register
  read/write waiting on EAGAIN, and restore original fd flags from fiber records
  on normal return, exception or cancellation;
- `proc_wait(pid)` inside async: Linux `pidfd_open()` / macOS
  `EVFILT_PROC NOTE_EXIT` directly wait for child exit, with no timer polling;
- `proc_run` / `proc_wait_handle` inside async: multi-fd + child-exit event state
  machine handles stdin/stdout/stderr concurrently; cancellation closes pipes,
  kills and reaps the child;
- `await`/`join` on pthread handles and `mutex_lock`/`cond_wait` inside async:
  per-VM self-pipe completion/wakeup notification.

Still synchronous/blocking boundaries (explicitly kept in the minimal runtime):

- filesystem APIs `read_file` / `write_file` / `file_stat` / `list_dir`, etc.;
- DNS `getaddrinfo`;
- `fork`/`exec`, `pthread_create`, worker VM clone and argument deep copy creation
  stages themselves;
- `proc_run`/`proc_wait_handle`/`pthread_join`/`mutex_lock`/`cond_wait` outside
  async contexts (traditional blocking semantics preserved);
- blocking file/network calls outside async and joining unreclaimed workers at VM
  exit.

### Async Child Process Capture

`AsyncCapture` is a host-heap state machine existing only during async
`proc_run`/`proc_wait_handle`/`https curl`; it records pid, three non-blocking
pipes, remaining input, read stdout/stderr, timeout start and `pidfd` (Linux).
Each loop:

1. Try non-blocking stdin writes and read stdout/stderr until EAGAIN/EOF.
2. Reap exit status with `waitpid(pid, WNOHANG)`.
3. Use `tj_vm_async_wait_events()` to wait simultaneously for writable stdin,
   readable stdout/stderr and child exit (Linux `pidfd` as readable fd; macOS
   passes `pid` to register `EVFILT_PROC`).
4. On timeout `SIGKILL` the child, close stdin, keep waiting for exit and drain
   remaining stdout/stderr; final code is 137 and `timed_out=true`.

`tj_vm_async_wait_events()` copies caller `TjAsyncEvent[]` into the fiber's
lazily allocated `wait_evlist` (capacity reused for max demand), writes fd
`revents` back before returning and clears waiting state. macOS pid watches merge
registration/unregistration of `EVFILT_PROC` through `async_proc_pids`. Task
cancellation calls `cleanup_fn` to close all fds, kill and blocking-`waitpid`
reap the child after SIGKILL, and free unfinished ByteBuf/input/capture state to
avoid fd, memory and zombie leaks. `proc_wait(pid)` uses the same
pidfd/EVFILT_PROC mechanism; only when no pidfd is available (old Linux kernels)
does it fall back to 5 ms cooperative timer checks.

`proc_start` stdin writes inside async use `write_all_fd_async()`, which waits
for POLLOUT through multi-fd waits with cancellation cleanup; non-async paths use
`write_all_fd`.

### Pthread Completion Notification and Async Sync Primitives

`PthreadVmState` lazily creates one non-blocking self-pipe pair (`wake_r`,
`wake_w`) on first use of pthreads, shared by all workers:

- On completion, `pthread_entry_main` does
  `__atomic_store(&e->done, true, release)` then writes 1 byte to `e->wake_w`
  (ignored if the pipe is full because readable bytes already exist).
- Async `pthread_try_join_value` marks the entry `claimed`, registers a cleanup
  hook, then waits for `wake_r` readability. One event-loop
  `vm_async_wake_fd` marks all fibers waiting on `wake_r` READY; waiters then
  drain the pipe, ensuring no waiter swallows another waiter's wake byte.
- After `done`, the waiter clears `claimed`, unlinks the entry, `pthread_join`s
  and deep-copies the result. If cancelled while waiting, the cleanup hook only
  clears `claimed`; the entry stays in `PthreadVmState.head`, the worker keeps
  running, and a later `join`/`await` or `pthread_vm_destroy` reclaims it.

Async `mutex_lock`/`cond_wait`:

- `SyncEntry` adds an `async_waiters` list protected by global `g_sync_lock`.
  Each waiter stores only `wake_w`, `signaled`, `linked` and owner entry pointer,
  allocated on demand;
- In async context, `mutex_lock` first trylocks; on failure it links a waiter and
  waits on its VM `wake_r`. `mutex_unlock` unlocks then writes wake bytes to all
  async waiters' VMs; woken waiters retry trylock; `mutex_lock_async` is an
  explicit alias of the same builtin;
- `cond_wait` registers a cond waiter, releases the mutex, waits for
  `signaled`/`wake_r`; `cond_signal` pops one async waiter (calls
  `pthread_cond_signal` if none), `cond_broadcast` pops all async waiters and
  also calls `pthread_cond_broadcast` for OS waiters; after wake it reacquires
  through the same async-aware mutex lock, then user code unlocks;
- Cancelling a waiting mutex waiter unlinks it; cancelling `cond_wait` leaves the
  mutex already released and does not reacquire it; `mutex_free`/`cond_free`
  refuse destruction while async waiters remain to prevent UAF.

`pthread_vm_destroy` first joins/cleans all entries then closes wake pipes;
after fork, `pthread_vm_after_fork` closes inherited wake fds and frees
`PthreadVmState`.

### Fiber Object, Switching and Memory Cost

`TjFiber` stores `ucontext_t` (`src/context.c`), a native C stack, a 4 B
independent value stack, call depth, exception handler stack, start fid/env/argc,
`result/yielded/sent`, state/caller chain and the async fields above.
`vm_switch_to()` saves/restores VM `stack/sp/cur_fn/depth/jit_depth/
exc_handlers/exc_depth/thrown_value/err_jmp/force_direct_call`, so interpreter
frames and JIT native frames can resume after suspension.

Memory cost:

- Each active/suspended fiber has a fixed **64 KiB native C stack**
  (`TJ_FIBER_CSTACK_BYTES`); completed fibers return their stack to a bounded
  per-VM pool (up to 4 stacks) for reuse, and excess stacks are freed. This is
  the cost of stackful fiber suspend/resume at arbitrary depth and the main
  memory source for many concurrent async tasks;
- Value stack starts with at least 32 4 B slots (128 B), grows ~1.33x on demand;
- `HJ_FIBER` handle is fixed 2 cells (header + fiber index) = 8 B in the packed
  heap;
- `TjFiber` C struct, optional exception-handler array and `wait_targets` are
  host-heap allocations;
- `wait_evlist` is allocated only for multi-fd waits (single-fd socket/timer fast
  path allocates nothing); each active `AsyncCapture` state machine and its
  stdout/stderr/input buffers are temporary host-heap allocations freed on end;
- pthread/async sync uses one per-VM pair of wake fds (created only on first
  use), with no per-waiter threads or per-thread notification fds; waiter list
  nodes exist only while waiting;
- On task completion, C stack, `ucontext`, value stack and exception arrays are
  freed immediately, keeping only result/error metadata for handles; after GC
  reclaims an unreachable `TjFiber`, slots are cleared and `parent_index` links
  from other fibers are cleaned;
- With async unused, ready ring/backend/fd table/event buffer are all NULL, with
  almost zero extra resident memory;
- `--stats` / `--json` `fibers` fields count live fibers, native C stacks and
  independent value-stack bytes, included in tracked allocation totals.

### GC and Exceptions

- `gc_mark_roots()` marks the current fiber, all fibers in the ready queue, all
  fibers in `WAIT_TASK/WAIT_TIMER/WAIT_FD`, `wait_targets` targets, the caller
  chain, and fibers reachable through `HJ_FIBER` handles in the heap;
- `gc_mark_fiber()` marks independent value stack, `start_env`, `result`,
  `yielded`, `sent`, `thrown_value`, `error_value`, `uncaught_value` and caller;
- Both young-gen minor GC and full compaction relocate the above fields and all
  active fiber value-stack slots;
- `raw_ptr<T>` / `raw_slice<T>` wrappers also live in the GC heap and relocate/
  update references normally, but GC does not scan their 64-bit address fields;
  `raw_alloc` underlying memory is outside the GC heap and is not freed by fiber
  GC. When multiple fibers share one VM address space, freeing via
  `raw_free_memory` in one fiber and then accessing the bare address in another
  is a dangling access; manually managed memory that must survive across
  `await`/`yield` needs caller-coordinated lifetime, not GC keep-alive;
- Each fiber has an independent `jmp_buf err_jmp` and exception-handler stack;
  `throw` uses the current fiber's stack; uncaught throws are caught by
  `fiber_entry` and stored as task failure instead of terminating the VM;
- Runtime errors inside async tasks are likewise caught by `fiber_entry` as task
  errors; `await` can rethrow their text as a catchable exception;
- Main fiber shares `exc_handlers` with the VM; cleanup frees only non-main
  fiber's own handler array, preventing double free.

### Nested Async Semantics

`fiber_entry` uses a one-shot direct-call flag only for the **entry function
itself**, cleared immediately after consumption. Therefore calling other async
functions inside an async/coroutine/thread body normally creates and schedules
child tasks rather than running the child synchronously on the parent fiber
stack. Recursive async calls, closure-captured async lambdas, async methods and
module async functions all follow this rule.

### JIT Boundary

`async` / `coroutine` / `yield`-containing `thread` functions set
`F_COROUTINE | F_JIT_DISABLED` and execute in the interpreter; closures, default
parameters, variadics, module globals, exceptions etc. disable JIT or fall back
to the interpreter per existing rules. Ordinary functions called inside a fiber
can still be JIT-compiled/executed: switching fibers only replaces VM state such
as `vm->stack`/`sp`, JIT values remain 4 B slots, and the `stack` pointer is
reloaded after GC relocation. The JIT direct-call path explicitly excludes
`F_COROUTINE` targets, falling back to `tj_rt_call` to create tasks correctly.

## Child Processes and Pipes

| Call | Behavior |
| --- | --- |
| `proc_spawn(cmd)` | starts `/bin/sh -c cmd`, returns pid; `-1` on failure |
| `proc_wait(pid)` | waits and returns exit code (signal termination is `128+signal`); async tasks wait via Linux `pidfd_open` / macOS `EVFILT_PROC`, falling back to cooperative timer polling only on old kernels |
| `proc_try_wait(pid)` | non-blocking check: `nil` while running, exit code when exited |
| `proc_kill(pid, sig)` | sends signal; `0` success, `-1` failure |
| `proc_start` / `proc_wait_handle` | `proc_start` returns a handle map (large stdin writes are async inside async); `proc_wait_handle` uses multi-fd + exit-event state machine in async, stays synchronous capture outside async |
| `fd_read` / `fd_write` / `fd_close` | generic fd IO; async tasks support fd-readiness waits and restore flags |

Boundaries: POSIX only; users are responsible for shell escaping; unreaped
processes need `proc_wait/proc_try_wait` or handle reclamation to avoid zombies;
cancelling an async capture task sends SIGKILL and reaps the child, while
cancelling an ordinary `proc_wait(pid)` only stops waiting and does not kill the
child.

## Known Limitations

- No preemptive scheduling: a fiber yields CPU only at explicit suspension points
  (`yield`/`await`/`resume`/timer/fd wait). A CPU-bound infinite loop does not
  switch to other fibers and cannot exploit multiple cores.
- Each fiber's C stack is fixed at 64 KiB; very deep recursion can exhaust it;
  no auto-growing/guard-page stacks. Many simultaneously suspended async tasks
  use 64 KiB native stack each.
- `await_all` / `await_any` do not auto-cancel remaining tasks;
  `await_timeout`/`task_cancel` cascade-cancel target chains and child tasks.
- Awaiting a coroutine containing `yield` auto-resumes it and ignores
  intermediate yielded values; use `coroutine` + `resume/send` for step-by-step
  values.
- An `async fn` returning another task handle does not auto-flatten via Promise
  assimilation; explicitly `return await other()` or await the result again.
- DNS, filesystem APIs, `fork`/`exec`, pthread/worker VM creation and deep copy,
  and blocking APIs outside async still block the calling thread.
- Cancelling `cond_wait` in async leaves the mutex already released and does not
  reacquire it; cancelling a pthread wait only stops waiting, not the running OS
  worker.
- Async `mutex_lock`/`cond_wait`/pthread/child-process waits rely on external
  threads/processes writing wakeup events; without unlock/signal/exit they will
  not be detected as deadlock by `async deadlock`.
- No standalone `setTimeout` callback or external fd event-loop registration API
  (only `sleep_async` and existing socket/fd waits).
- Real pthreads use isolated VM/heaps, not a shared heap; ordinary variables,
  closure environments, module globals/import state are not automatically shared
  across threads; workers get needed state via arguments or sync handles.
- Raw memory is not GC-managed; sharing across threads/fibers has no borrow
  checking or auto-free; `raw_ptr` indexing has no bounds check, `raw_slice`
  checks only declared length; double free/dangling pointers/wrong length are
  caller responsibilities.
- `parallel for/foreach` run truly in parallel on the worker pool for safe bodies
  and fall back to deterministic sequential order otherwise; `thread` containing
  `yield` remains a cooperative fiber and cannot use multiple cores.
- GC reclaims unreachable fiber resources; a finished fiber still referenced by
  a handle keeps only result/error metadata (C stack and value stack were freed
  on completion).
