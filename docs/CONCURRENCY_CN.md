# TinyJIT 并发模型

## 结论先行

TinyJIT 的主 VM 是**紧凑堆、移动 GC、单线程访问**，同时提供三层并发能力：

- **真正的 async/await 事件循环**：`async fn` 调用创建 task 并排入 ready queue；
  单线程调度器用 kqueue（macOS）/epoll（Linux）同时等待 task 完成、timer deadline 和
  fd 可读/可写；支持组合器、取消级联、超时、错误传播、死锁检测和自动 drain。
- **协作式 fiber**：`coroutine` / `yield` / 含 `yield` 的 `thread` 与 `spawn` 共用
  `ucontext` fiber 运行时，返回 4 B `HJ_FIBER` 句柄；coroutine 只在
  `resume/send/await` 时执行，async/spawn 任务进入事件循环自动调度。
- **真正的 OS pthread**：`pthread fn`、`pthread f(args)`、`pthread_spawn` /
  `pthread_create` 使用 POSIX 线程，每 VM 的 worker pool 复用空闲线程；每个 worker
  拥有独立 VM/堆/GC；参数和结果深拷贝，共享状态通过全局 atomic/mutex/cond 句柄传递。

async/await 仍是**单 VM、单 OS 线程、非抢占式**的：CPU 密集任务会阻塞同一事件循环中的
其他任务；要利用多核可使用 `pthread`、子进程或 `parallel for` / `parallel foreach`。
parallel 循环对并行安全循环体通过每 VM 的 pthread worker pool 提交隔离 worker-VM 任务；
共享可变状态必须使用 atomic 句柄或 raw 非 GC 内存。

`raw_ptr<T>` / `raw_slice<T>`（别名 `raw_memory_ptr<T>` / `raw_memory_slice<T>`）
提供不受 GC 管理的裸内存视图：同一 VM 内多个 fiber/task 共享地址空间，但 GC 不会
保活或释放底层内存；pthread 深拷贝时只复制裸地址值而非底层内存，跨线程/跨 fiber 的
同步与生命周期必须由调用者显式管理。详见 `docs/LANGUAGE.md` 8.3。

## 语法与调用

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

let c = gen(3);           // 只创建 fiber，不执行函数体
print(resume(c));         // 执行到第一个 yield，返回 0
print(send(c, 5));        // 恢复并把 5 作为 yield 表达式的值，返回 10
print(coroutine_done(c)); // 结束前 false，结束后 true
```

| 写法 | 语义 |
| --- | --- |
| `coroutine fn f(...) {}` / `coroutine f(...) {}` | 声明 coroutine |
| `yield expr;` / `let x = yield expr;` | 挂起当前 fiber；恢复时表达式值为传入值 |
| `resume(co[, value])` | 从上次挂起点恢复，返回下一个 yield 值或最终 return 值 |
| `send(co, value)` | 等价于 `resume(co, value)` |
| `coroutine_done(co)` | fiber 是否已经结束 |

### Async / await

```text
async fn leaf(x) { return x * x; }
async fn mid(x) { return await leaf(x) + await leaf(x + 1); }

let task = mid(3);
print(await task);   // 25
print(await 9);      // 普通值原样返回 9

let a = leaf(2);
let b = leaf(3);
print(await_all([a, b]));   // [4, 9]
```

调用 `async fn` 会创建 task、复制实参/闭包环境并把 task 放入 ready queue；函数体在事件
循环调度到它时开始运行，直到遇到 `await` / `yield` / `sleep_async` / fd wait 才让出。
调用本身不会同步执行函数体。顶层代码结束后会自动 drain 剩余 async/spawn 任务，因此
`await` 不是启动任务的唯一方式。

| 调用 | 语义 |
| --- | --- |
| `async fn f(...) {}` / `async f(...)` | 声明 async 函数；函数体在事件循环中调度执行；`async fn(...) { ... }` 可作为 lambda，也可作为 class method/module 成员 |
| `await expr` | 等待 task 完成并返回结果；普通值原样返回；async task 内等待 pthread 句柄时等待 per-VM self-pipe 完成通知（无定时轮询）；任务错误在此处重新抛出 |
| `sleep_async(ms)` / `async_sleep(ms)` | 当前任务等待 timer deadline；async 内 `sleep_ms(ms)` 走同一路径 |
| `run_event_loop([timeout_ms])` / `async_run([timeout_ms])` | 排空事件循环，返回本次完成的任务数；timeout 到点先返回并保留未完成任务；可在 async 内调用以驱动其他任务 |
| `task_done(task)` / `async_done(task)` | 查询任务是否完成（含失败/取消） |
| `task_cancel(task)` / `async_cancel(task)` | 取消任务并级联取消它创建的子任务及当前 await 目标；等待中的任务立即完成，运行中的任务在下一检查点终止 |
| `await_all(tasks)` / `async_all(tasks)` | 等待任务数组并返回结果数组；任务失败会抛出；不会自动取消其余任务 |
| `await_any(tasks)` / `await_race(tasks)` / `async_race(tasks)` | 返回最先完成（按完成序号）的任务结果；失败任务会抛出；不会自动取消其余任务 |
| `await_timeout(task, ms)` / `with_timeout(task, ms)` | 带 deadline 等待；超时取消目标任务链并抛出 `"await timeout"` |
| `async_pending()` | 返回当前已调度且未结束的任务数 |

错误和取消语义：

- 任务内未捕获的 `throw` 保存原始值；运行时错误保存格式化错误文本。`await` 观察到失败
  任务时重新抛出，可用 `try/catch` 捕获；`error_observed` 防止同一错误在最终 drain 时
  被当作“未观察错误”再次报告。
- 没有任何等待者观察的失败任务会在事件循环 drain 结束（含程序退出前自动 drain）时报
  `uncaught throw`。
- 取消等待中的任务会立刻置为 DONE/cancelled、唤醒其等待者并释放 C 栈/上下文/值栈；
  取消运行中的任务只设置标记，在当前任务下一次 `await`/`yield`/`sleep`/fd wait 检查点
  或自取消时抛出 `"task cancelled"`。
- `await_all` / `await_any` 在失败或先完成时不会自动取消兄弟任务；需要显式
  `task_cancel` 或使用 `await_timeout`。

组合器/事件循环例子：

```text
async fn work(ms, v) {
  sleep_async(ms);
  return v;
}

let t0 = monotonic_ms();
let a = work(120, "a");
let b = work(120, "b");
let both = await_all([a, b]);       // 两个 timer 并发，总耗时约 120ms
print(both);                        // [a, b]

async fn hang() { await sleep_async(5000); return 1; }
try {
  await_timeout(hang(), 20);
} catch (e) {
  print(e);                         // await timeout
}
print(async_pending());             // 0：超时已取消目标链
```

如果存在等待任务但没有任何 ready task、timer 或可唤醒 fd，事件循环报
`async deadlock: no ready task, timer, or fd can make progress`，而不是永久挂起。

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

let s = spawn task("s", 5);  // 已调度 fiber，由事件循环/await/join 推进
print(join(s));              // start s / end s / 10
```

带 `yield` 的 `thread fn` / `thread f(args)` 与 coroutine 共用 fiber 运行时；无 `yield`
的 `thread fn` 自动作为真实 pthread 执行。`spawn f(args)` 接受任意非 builtin 函数值，
创建已调度 fiber 并返回任务句柄；`join(task)` 对 fiber 等价于 `await task`，也会等待
真实 pthread handle。

### 真实 pthread 与同步原语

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

let a = worker(200000, counter);              // 直接调用 pthread fn 即启动 OS 线程
let b = pthread worker(200000, counter);      // 或使用 pthread 前缀
let c = pthread_spawn(worker, [1000, counter]); // 任意函数值 + 参数数组/直接参数
print(pthread_join(a), join(b), join(c), atomic_load(counter));
```

- 每个 VM 懒维护一个 **pthread worker pool**：新任务优先交给空闲池线程，否则创建
  新的 1 MiB 栈 worker。每个任务仍创建独立 `VM`、堆、GC、值栈和函数元数据克隆，
  共享 Program 的只读字节码/常量字节/名称表；worker 可独立运行 JIT。
- 参数/闭包捕获值/数组/Map/对象/struct 在创建线程和 join 返回值时深拷贝（最多 64 层）；
  普通堆对象不共享。跨线程修改数组应通过返回值或同步设计。
- `raw_ptr<T>` / `raw_slice<T>` 参数/返回值在 pthread 深拷贝时只复制 **4-cell wrapper
  和裸地址值**，不复制底层 `calloc`/FFI 内存；因此它可用于显式共享非 GC 内存，但
  读写同步、越界/悬空/释放时机完全由调用者负责（配合 atomic/mutex/手动协议）。不要把
  普通 GC 堆对象地址转成 raw 指针传给 worker，因为两边 GC 独立移动和回收对象。
- 全局同步原语由进程级注册表管理，句柄是 29-bit int，可跨 worker 传递：
  - `atomic(initial)` / `atomic_load/store/add/sub/exchange/cas/free`
  - `mutex()` / `mutex_lock/trylock/unlock/free`
  - `cond()` / `cond_wait/signal/broadcast/free`
  - 兼容别名：`pthread_create`、`pthread_mutex_init/lock/trylock/unlock/destroy`、
    `pthread_cond_init/wait/signal/broadcast/destroy`、`pthread_sleep_ms`
- worker 内未捕获错误保存在线程记录中，父线程 `join`/`await` 时以 `pthread failed: ...`
  重新抛出；父 VM 销毁时 join 并清理尚未回收的线程。
- 每个使用 pthread 的 VM **懒创建一组共享 self-pipe**（`PthreadVmState.wake_r/
  wake_w`），worker 完成时先原子写 `done=true` 再写 1 字节；事件循环等 read 端，
  可读时一次性唤醒所有等待者，之后立即 `pthread_join`。整个 VM 只有一组 wake fd，
  不随线程数增长，也没有 1 ms 轮询。
- async 任务中 `await`/`join` pthread 句柄、`mutex_lock`/`mutex_lock_async`、
  `cond_wait`/`cond_wait_async` 均挂起 fiber，等待 unlock/signal/worker 完成写入的
  self-pipe 通知，不阻塞同 VM 的其他 async 任务。同步上下文仍使用原生
  `pthread_join`/`pthread_mutex_lock`/`pthread_cond_wait`。
- pthread 等待被任务取消时只清除该 entry 的 `claimed` 标记并解除等待，不会杀死
  worker；entry 保留在线程表里，之后可再次 `join`/`await`，或在 VM 退出时统一回收。
- async `mutex_lock` 采用 trylock + 等待队列重试，`mutex_unlock` 向所有 async waiter
  的 VM wake pipe 写通知；`cond_wait` 在注册 waiter 后释放 mutex，signal 从 async
  waiter 队列弹出并标记 `signaled`，broadcast 同时唤醒 async 与 OS waiter。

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

当前语义：

1. 完整解析 `parallel for`、`parallel foreach`、`parallel for (let x in arr)` 和无括号
   `parallel foreach x in arr`；
2. `break`/`continue`/循环块作用域与普通循环一致；
3. 对**并行安全**循环体（无 `break`/`continue`/`return`/`yield`/`await`，无 `print`
   或修改性 builtin 调用，不修改外层普通变量/数组/对象；允许读取捕获值、局部计算、
   atomic 句柄、用户函数调用，以及对外层 `raw_ptr`/`raw_slice` 绑定的写入），编译器
   将循环体抽取为闭包，分配固定长度 handle 数组，每次迭代通过 pthread worker pool
   提交一个 worker-VM 任务，最后 join 全部 handle。atomic 句柄和 raw 地址保持共享，
   普通堆值按 worker 拷贝，因此跨线程结果应使用 atomic 或 raw memory；
4. 修改外层普通变量、含 print/break/continue 或不支持构造的循环保持确定性顺序回退；
5. 函数元数据 `reserved` 中仍记录 parallel hint。

真正并行使用可复用独立 VM 的 `pthread` worker pool（或 POSIX 子进程）；共享同一个
紧凑堆/移动 GC 需要 stop-the-world/锁协议，不符合当前内存优先设计。

## 运行时实现

### 调度器与事件循环

`VM` 中新增的异步状态全部懒分配：

- `async_ready`：环形 ready queue（`uint32_t` fiber index），初始 NULL，入队时按需 8→16...
  增长；
- `async_driver`：当前正在驱动事件循环的 fiber（主 fiber 或调用
  `run_event_loop`/`await` 的任务）；
- `async_backend`：kqueue（macOS）/epoll（Linux）fd，首次出现 fd 等待时才创建；
- `async_fd_events` / `async_fd_cap`：fd→读/写关注位图，按最大 fd 倍增；
- `async_event_buf` / `async_event_cap`：64 项事件缓冲，首次 fd poll 时分配；
- `async_proc_pids` / `async_proc_count` / `async_proc_cap`：macOS kqueue
  `EVFILT_PROC` 当前关注的 pid 列表，按需增长；
- `async_seq`：任务完成序号，用于 `await_any` 选择最先完成的任务和统计完成数。

`TjFiber` 扩展字段：

- 状态：`READY` / `RUNNING` / `SUSPENDED` / `WAIT_TASK` / `WAIT_TIMER` /
  `WAIT_FD` / `DONE` / `DEAD`；
- 调度：`is_async`、`scheduled`、`async_queued`、`finish_seq`、`parent_index`；
- 等待：`wait_targets/wait_ntargets/wait_cap`（等待一个或多个任务）、单 fd 快路径
  `wait_fd/wait_events`、懒分配多 fd 列表 `wait_evlist/wait_nevents/wait_evcap`
  （含 `revents`）、`wait_pid/wait_pid_ready`（macOS `EVFILT_PROC`）、
  `wait_has_deadline`、`wait_deadline_ns`、`wait_timed_out`；
- 错误/取消：`failed`、`cancelled`、`cancel_requested`、`error_observed`、
  `has_error_value`、`has_uncaught_value`、`error_value`、`uncaught_value`、`error[192]`；
- 独立异常跳转 `jmp_buf err_jmp` 与 `caller/index/parent_index`；
- `cleanup_fn/cleanup_data`：异常、取消、fiber 释放/回收时执行一次的资源清理回调
  （用于关闭异步 capture/pidfd 的 fd、结束子进程、释放 ByteBuf、解除 pthread
  claim 或 mutex/cond waiter 链表节点）。

`tj_vm_async_drive()` 的核心循环：

1. `vm_async_notify_waiters()` 扫描 `WAIT_TASK` 任务：任一目标 DONE/DEAD 或 deadline
   到期则转 READY 并重建任务等待；扫描 `WAIT_TIMER`/`WAIT_FD`：deadline 到期转 READY；
2. 清空 ready queue：按 FIFO 恢复任务，任务完成或挂起后继续循环；挂起在 timer/fd/task
   上的任务离开 ready queue；
3. 没有 ready task 时计算最近 deadline 并调用 fd 后端：
   - 存在 `WAIT_FD` 任务：`kevent`/`epoll_wait` 带 timeout 阻塞，最多 64 事件/轮；
     单 fd 与多 fd 等待统一按 fd 关注位合并唤醒，macOS 同时处理
     `EVFILT_PROC NOTE_EXIT`（Linux 子进程退出通过 `pidfd_open` 作为普通可读 fd
     加入同一多 fd 等待）；
   - 只有 timer/task deadline：`nanosleep` 到最近 deadline；
   - 无 active 等待任务：退出；
   - 有 active 任务但无 ready/timer/fd 可推进：报 `async deadlock`。
4. `run_event_loop(timeout)` 传入外层总体 deadline；`await_timeout` 给目标任务等待加上
   deadline；底层 fd wait 的 timeout 用于 HTTP 等操作，超时设置 `wait_timed_out`。

`tj_vm_run` / `tj_vm_call_closure_rooted` / `tj_vm_call_named` 在主体执行完后自动调用
`tj_vm_async_drain(vm, false, 0)`，把剩余 async/spawn 任务推进至完成；之后
`vm_async_report_unhandled` 报告从未被观察的失败任务。Zygote fork 时
`tj_vm_async_after_fork` 关闭继承的 kqueue/epoll fd 并清空调度器队列/表，符合 zygote
父进程必须 quiescent 的要求。

### Async-aware IO

以下调用在 async 任务上下文（`tj_vm_async_context(vm)`）中会自动挂起当前 fiber，并在
fd 就绪时恢复，而不是阻塞整个 VM 线程：

- `sock_accept` / `sock_read` / `sock_write` / `tcp_connect`（`src/net.c`）；
- 明文 HTTP/1.1 `http_get` / `http_post` 的 connect/send/recv，以及 https 系统
  `curl` 子进程回退的捕获，并支持总超时（`src/os.c`）；
- async 内 `sleep_ms` 以及显式 `sleep_async`；
- async 内 `fd_read` / `fd_write`：临时设置 `O_NONBLOCK`，EAGAIN 时注册读/写等待，
  正常返回、异常或取消路径都会按 fiber 记录的 flags 恢复原 fd 状态。
- async 内 `proc_wait(pid)`：Linux `pidfd_open()` / macOS `EVFILT_PROC NOTE_EXIT`
  直接等待 child 退出，无定时轮询；
- async 内 `proc_run` / `proc_wait_handle`：多 fd + 进程退出事件状态机同时处理
  stdin/stdout/stderr，取消时关闭 pipe、杀并回收 child；
- async 内 `await`/`join` pthread 句柄与 `mutex_lock`/`cond_wait`：通过 per-VM
  self-pipe 完成/唤醒通知。

仍为同步/阻塞的边界（在当前最小运行时中明确保留）：

- `read_file` / `write_file` / `file_stat` / `list_dir` 等文件系统 API；
- DNS `getaddrinfo`；
- `fork`/`exec`、`pthread_create`、worker VM clone 与参数深拷贝等创建阶段本身；
- 非 async 上下文中的 `proc_run`/`proc_wait_handle`/`pthread_join`/
  `mutex_lock`/`cond_wait`（保留传统阻塞语义）；
- 非 async 上下文中的文件/网络阻塞调用和 VM 退出时对未回收 worker 的 join。

### 异步子进程捕获

`AsyncCapture` 是仅在 async `proc_run`/`proc_wait_handle`/`https curl` 期间存在的
宿主堆状态机，记录 pid、三个非阻塞 pipe、剩余输入、已读 stdout/stderr、timeout
起点和 `pidfd`（Linux）。每轮循环：

1. 尝试非阻塞写 stdin、循环读 stdout/stderr 直到 EAGAIN/EOF；
2. `waitpid(pid, WNOHANG)` 收割退出状态；
3. 用 `tj_vm_async_wait_events()` 同时等待可写 stdin、可读 stdout/stderr 以及子进程
   退出（Linux `pidfd` 作为可读 fd；macOS 传 `pid` 注册 `EVFILT_PROC`）；
4. 超时后 `SIGKILL` child，关闭 stdin，继续等待退出并排空剩余 stdout/stderr，最终
   code 为 137、`timed_out=true`。

`tj_vm_async_wait_events()` 把调用者的 `TjAsyncEvent[]` 复制到 fiber 的懒分配
`wait_evlist`（容量按最大需求复用），返回前把 fd 的 `revents` 写回并清零等待状态；
macOS 的 pid watch 通过 `async_proc_pids` 表合并注册/注销 `EVFILT_PROC`。取消任务时
`cleanup_fn` 关闭所有 fd、kill 并以阻塞 `waitpid(SIGKILL 后)` 回收 child，释放未完成的
ByteBuf/input/capture 状态，避免 fd、内存和 zombie 泄漏。`proc_wait(pid)` 使用同一套
pidfd/EVFILT_PROC 机制；若无可用 pidfd（旧 Linux 内核）才退回 5 ms 合作式 timer 检查。

`proc_start` 的 stdin 写入在 async 内使用 `write_all_fd_async()`，同样通过多 fd 等待
POLLOUT 并带取消清理；非 async 路径保持 `write_all_fd`。

### pthread 完成通知与 async 同步原语

`PthreadVmState` 在首次使用 pthread 时懒创建一组非阻塞 self-pipe
（`wake_r`, `wake_w`），所有 worker 共享：

- `pthread_entry_main` 完成时先 `__atomic_store(&e->done, true, release)`，再写入
  1 字节到 `e->wake_w`（pipe 满则忽略，因为已有可读字节）；
- async `pthread_try_join_value` 将 entry 标记 `claimed`，注册 cleanup hook，然后
  等待 `wake_r` 可读；事件循环一次 `vm_async_wake_fd` 会标记所有等待 `wake_r` 的
  fiber 为 READY，随后等待者才 drain pipe，保证不会误吞其他等待者的唤醒字节；
- 等待者在 `done` 后清除 claimed、从链表移除 entry、`pthread_join` 并深拷贝结果；
  若等待被取消，cleanup hook 仅清除 `claimed`，entry 留在 `PthreadVmState.head`，
  worker 继续运行，后续 `join`/`await` 或 `pthread_vm_destroy` 会回收它。

异步 `mutex_lock`/`cond_wait`：

- `SyncEntry` 增加受全局 `g_sync_lock` 保护的 `async_waiters` 链表。每个 waiter
  仅保存 `wake_w`、`signaled`、`linked` 和 owner entry 指针，按需 malloc；
- `mutex_lock` 在 async 上下文先 trylock，失败后挂入 waiter 链表并等待所属 VM
  `wake_r`；`mutex_unlock` 解锁后向所有 async waiter 的 VM 写唤醒字节，waiter 醒来
  重新 trylock；`mutex_lock_async` 是同一 builtin 的显式别名；
- `cond_wait` 注册 cond waiter 后释放 mutex，等待 `signaled`/`wake_r`；`cond_signal`
  弹出一个 async waiter（无 async waiter 时调用 `pthread_cond_signal`），
  `cond_broadcast` 弹出全部 async waiter 并同时调用 `pthread_cond_broadcast` 唤醒
  OS waiter；wake 后调用同一 async-aware mutex lock 重新获取、随后由用户代码 unlock；
- 取消等待中的 mutex waiter 会从链表摘除；取消 cond_wait 时 mutex 已释放且不会自动
  重新持有；若仍有 async waiter，`mutex_free`/`cond_free` 报错拒绝销毁以防止 UAF。

`pthread_vm_destroy` 先 join 清理所有 entry，再关闭 wake pipe；fork 后
`pthread_vm_after_fork` 关闭继承的 wake fd 并释放 `PthreadVmState`。

### Fiber 对象、切换与内存成本

`TjFiber` 保存 `ucontext_t`（`src/context.c`）、原生 C 栈、4 B 独立值栈、调用深度、
异常 handler 栈、start fid/env/argc、`result/yielded/sent`、状态/调用者链和上述异步字段。
`vm_switch_to()` 保存/恢复 VM 的 `stack/sp/cur_fn/depth/jit_depth/exc_handlers/
exc_depth/thrown_value/err_jmp/force_direct_call`，因此解释器递归帧和 JIT native 帧都能
在挂起后恢复。

内存成本：

- 每个活跃/挂起 fiber 固定 **64 KiB 原生 C 栈**（`TJ_FIBER_CSTACK_BYTES`）；
  完成时 C 栈进入每 VM 有界复用池（最多 4 个栈）供后续 fiber 复用，溢出则释放；
  这是 stackful fiber 支持任意深度挂起/恢复的成本，也是大量并发 async 任务的主要内存
  来源；
- 值栈初始至少 32 个 4 B 槽（128 B），按约 1.33 倍按需增长；
- `HJ_FIBER` 句柄固定 2 cell（header + fiber index）= 8 B，存在紧凑堆；
- `TjFiber` C 结构、可选异常 handler 数组、`wait_targets` 是宿主堆分配；
- 多 fd 等待才分配 `wait_evlist`（单 fd 的 socket/timer 快路径不分配）；每个活跃
  `AsyncCapture` 状态机及其 stdout/stderr/input 缓冲是临时宿主堆分配，结束时释放；
- pthread/async sync 使用 per-VM 一组 2 个 wake fd（仅首次使用时创建），不创建
  per-waiter 线程或 per-thread 通知 fd；waiter 链表节点只在等待期间存在；
- 任务完成返回时立即释放 C 栈、`ucontext`、值栈和异常数组，仅保留结果、错误状态等
  元数据供句柄查询；GC 回收不可达 `TjFiber` 后清空槽位并清理其他 fiber 指向它的
  `parent_index`；
- 未使用 async 时 ready ring/backend/fd 表/事件缓冲全部为 NULL，几乎没有常驻额外内存；
- `--stats` / `--json` 的 `fibers` 字段统计存活 fiber 数、原生 C 栈和独立值栈字节数并
  计入 tracked allocation 总计。

### GC 与异常

- `gc_mark_roots()` 标记当前 fiber、ready queue 中的所有 fiber、所有处于
  `WAIT_TASK/WAIT_TIMER/WAIT_FD` 的 fiber、`wait_targets` 目标、caller 链以及堆中可达
  `HJ_FIBER` 句柄对应的 fiber；
- `gc_mark_fiber()` 标记独立值栈、`start_env`、`result`、`yielded`、`sent`、
  `thrown_value`、`error_value`、`uncaught_value` 及 caller；
- 年轻代 minor GC 和 full compaction 都会搬迁上述字段与所有活跃 fiber 的值栈槽；
- `raw_ptr<T>` / `raw_slice<T>` wrapper 也在 GC 堆中并被正常搬迁/更新引用，但 GC
  不扫描其 64-bit 地址字段；`raw_alloc` 分配的底层内存在 GC 堆外，不随 fiber GC
  释放。多个 fiber 共享同一 VM 地址空间时，一个 fiber 调用 `raw_free_memory` 后另一个
  fiber 再访问同一裸地址就是悬空访问；需要跨 `await`/`yield` 存活的手动内存应由
  调用者协调生命周期，不能依赖 GC 保活；
- 每个 fiber 有独立 `jmp_buf err_jmp` 和异常 handler 栈；`throw` 使用当前 fiber 的 handler
  栈，未捕获时由 `fiber_entry` 捕获并保存为任务失败，而不是终止整个 VM；
- 运行时错误在 async task 内同样被 `fiber_entry` 捕获成任务错误；`await` 可将其文本作为
  可捕获异常重新抛出；
- 主 fiber 与 VM 共享 `exc_handlers`，清理时只释放非 main fiber 自己的 handler 数组，
  避免 double free。

### 嵌套 async 语义

`fiber_entry` 只对“入口函数本身”使用一次性 direct-call 标记，消费后立即清零。因此
async/coroutine/thread 函数体内调用其他 async 函数会正常创建并调度子任务，而不是把
子函数同步跑在父 fiber 栈上。递归 async 调用、闭包捕获的 async lambda、async method
和 module 内 async 函数都遵循这一规则。

### JIT 边界

`async` / `coroutine` / 含 `yield` 的 `thread` 函数设置 `F_COROUTINE | F_JIT_DISABLED`，
在解释器中执行；闭包、默认参数、可变参数、模块全局、异常等按既有规则禁用 JIT 或翻译
失败回退解释器。普通函数在 fiber 内仍可由 JIT 编译执行：切换 fiber 只替换
`vm->stack`/`sp` 等 VM 状态，JIT 值仍是 4 B 槽，GC 搬迁后的 `stack` 指针重新装载。
JIT 直接调用路径显式排除 `F_COROUTINE` 目标，回退 `tj_rt_call` 以正确创建任务。

## Child process 与管道

| 调用 | 行为 |
| --- | --- |
| `proc_spawn(cmd)` | `/bin/sh -c cmd` 启动子进程，返回 pid；失败 `-1` |
| `proc_wait(pid)` | 等待并返回退出码（信号终止为 `128+signal`）；async task 内用 Linux `pidfd_open` / macOS `EVFILT_PROC` 等待退出，旧内核才退回合作式 timer 轮询 |
| `proc_try_wait(pid)` | 非阻塞检查：运行中 `nil`，退出返回退出码 |
| `proc_kill(pid, sig)` | 发送信号，成功 `0`，失败 `-1` |
| `proc_start` / `proc_wait_handle` | `proc_start` 返回 handle map（stdin 大输入在 async 内也异步写入）；`proc_wait_handle` 在 async 内用多 fd + 退出事件状态机，非 async 保持同步捕获 |
| `fd_read` / `fd_write` / `fd_close` | 通用 fd IO；async task 内支持 fd 就绪等待并恢复 flags |

边界：仅 POSIX；shell 命令由使用者负责转义；未捕获的进程需 `proc_wait/proc_try_wait`
或 handle 回收以防 zombie；async 捕获任务取消会 SIGKILL 并回收 child，普通
`proc_wait(pid)` 取消只停止等待、不主动杀子进程。

## 已知限制

- 无抢占式调度：一个 fiber 只有在 `yield`/`await`/`resume`/timer/fd wait 等显式挂起点
  才让出 CPU；CPU 死循环不会自动切到其他 fiber，也不利用多核；
- 每个 fiber 的 C 栈固定 64 KiB，极深递归可能耗尽栈；没有自动增长/guard page 栈；
  大量同时挂起的 async 任务会按 64 KiB/任务占用原生栈内存；
- `await_all` / `await_any` 不自动取消其余任务；`await_timeout`/`task_cancel` 会级联取消
  目标链与子任务；
- 用 `await` 等待内部包含 `yield` 的 coroutine 时会自动继续恢复并忽略中间 yield 值；
  需要逐步 send 值时使用 `coroutine` + `resume/send`；
- `async fn` 返回另一个 task 句柄时不会自动 Promise-assimilation 展平；需要显式
  `return await other()` 或对结果再次 `await`；
- DNS、文件系统 API、`fork`/`exec`、pthread/worker VM 创建与深拷贝，以及非 async
  上下文中的阻塞 API 仍会阻塞调用线程；
- async 任务取消 `cond_wait` 时 mutex 已被释放且不会自动重新持有；取消等待中的
  pthread 只解除等待，不会杀死正在运行的 OS worker；
- async `mutex_lock`/`cond_wait`/pthread/子进程等待依赖外部线程或子进程写入唤醒
  事件，因此没有 unlock/signal/退出时不会被 `async deadlock` 检测为死锁；
- 没有独立 `setTimeout` 回调或外部 fd 事件循环注册 API（仅有 `sleep_async` 和现有
  socket/fd 等待）；
- 真实 pthread 使用隔离 VM/堆而非共享堆；普通变量、闭包环境、模块全局/import 状态不会
  跨线程自动共享，worker 需通过参数或同步句柄获取所需状态；
- raw memory 不受 GC 管理，跨线程/跨 fiber 共享时没有借用检查或自动释放；`raw_ptr`
  索引无 bounds check，`raw_slice` 只检查声明长度，重复释放/悬空指针/错误长度由调用者
  负责；
- `parallel for/foreach` 对安全循环体在 worker pool 上真正并行，否则回退确定性顺序；
  含 `yield` 的 `thread` 仍是协作式 fiber，不能利用多核；
- GC 回收不可达 fiber 的资源；已结束但仍被句柄引用的 fiber 只保留结果/错误元数据
  （C 栈和值栈已在完成返回时释放）。
