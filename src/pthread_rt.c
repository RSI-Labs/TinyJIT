#define _POSIX_C_SOURCE 200809L

#include "pthread_rt.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------------- */
/* Output lock and small value helpers                                       */
/* ------------------------------------------------------------------------- */

static pthread_mutex_t g_io_lock = PTHREAD_MUTEX_INITIALIZER;

void tj_io_lock(void) {
  (void)pthread_mutex_lock(&g_io_lock);
}

void tj_io_unlock(void) {
  (void)pthread_mutex_unlock(&g_io_lock);
}

static int64_t pt_value_i64(VM *vm, TjValue v, const char *what) {
  switch (tj_tag(v)) {
    case TJ_TAG_INT:
      return tj_as_int(v);
    case TJ_TAG_SMALL_INT:
      return tj_small_as_int(v);
    case TJ_TAG_HEAP: {
      int kind = heap_kind_of(vm, v);
      uint32_t cell = tj_heap_cell(v);
      uint32_t lo = vm->heap[cell + 1u];
      if (kind == HJ_I32) {
        int32_t x = 0;
        memcpy(&x, &lo, sizeof(x));
        return x;
      }
      if (kind == HJ_U32) {
        return (int64_t)(uint32_t)lo;
      }
      if (kind == HJ_I64 || kind == HJ_U64) {
        uint64_t bits = (uint64_t)lo | ((uint64_t)vm->heap[cell + 2u] << 32);
        if (kind == HJ_I64) {
          int64_t x = 0;
          memcpy(&x, &bits, sizeof(x));
          return x;
        }
        return (int64_t)bits;
      }
      break;
    }
    default:
      break;
  }
  vm_fail(vm, "%s expects an integer", what);
}

static TjValue pt_make_i64(VM *vm, int64_t x) {
  if (x >= TJ_INT_MIN && x <= TJ_INT_MAX) {
    return tj_make_int((int32_t)x);
  }
  return heap_make_i64(vm, x);
}

/* ------------------------------------------------------------------------- */
/* Deep-copy values between isolated VMs                                     */
/* ------------------------------------------------------------------------- */

static TjValue copy_value(VM *dst, VM *src, TjValue v, int depth) {
  if (!tj_is_heap(v)) {
    return v;
  }
  if (depth > 64) {
    vm_fail(dst, "pthread value graph is too deep or cyclic");
  }
  int kind = heap_kind_of(src, v);
  switch (kind) {
    case HJ_I32:
    case HJ_U32:
    case HJ_I64:
    case HJ_U64:
    case HJ_F32:
    case HJ_F64: {
      uint32_t cell = tj_heap_cell(v);
      uint32_t lo = src->heap[cell + 1u];
      uint32_t hi = (kind == HJ_I64 || kind == HJ_U64 || kind == HJ_F64)
                        ? src->heap[cell + 2u]
                        : 0u;
      uint64_t bits = (uint64_t)lo | ((uint64_t)hi << 32);
      return heap_make_number_raw(dst, (uint32_t)kind, bits);
    }
    case HJ_STRING: {
      const uint8_t *bytes = NULL;
      uint32_t len = 0;
      heap_string_view(src, v, &bytes, &len);
      return heap_make_string(dst, bytes, len);
    }
    case HJ_ARRAY: {
      uint32_t count = heap_array_len(src, v);
      TjValue *items = heap_array_data(src, v);
      uint32_t save = dst->sp;
      vm_ensure_stack(dst, save + count);
      for (uint32_t i = 0; i < count; i++) {
        dst->stack[save + i] = TJ_NIL;
      }
      dst->sp = save + count;
      for (uint32_t i = 0; i < count; i++) {
        dst->stack[save + i] = copy_value(dst, src, items[i], depth + 1);
      }
      TjValue arr = heap_make_array_from_stack(dst, save, count);
      dst->sp = save;
      return arr;
    }
    case HJ_TYPED_ARRAY: {
      TjNumKind rk = NUM_NONE;
      uintptr_t raddr = 0;
      uint32_t rlen = 0;
      if (heap_raw_slice_view(src, v, &rk, &raddr, &rlen)) {
        return heap_make_raw_slice(dst, rk, raddr, rlen);
      }
      if (heap_raw_ptr_view(src, v, &rk, &raddr)) {
        return heap_make_raw_ptr(dst, rk, raddr);
      }
      TjNumKind ek = NUM_NONE;
      uint32_t count = 0;
      uint8_t *sdata = NULL;
      if (!heap_typed_array_view(src, v, &ek, &count, &sdata)) {
        vm_fail(dst, "internal error: invalid typed array in pthread copy");
      }
      TjValue arr = heap_make_typed_array(dst, ek, count);
      uint8_t *ddata = NULL;
      uint32_t dcount = 0;
      heap_typed_array_view(dst, arr, NULL, &dcount, &ddata);
      uint32_t es = hj_typed_elem_size((uint32_t)ek);
      if (count && dcount == count && es) {
        memcpy(ddata, sdata, (size_t)count * es);
      }
      return arr;
    }
    case HJ_OBJECT: {
      uint32_t count = heap_object_len(src, v);
      TjValue *vals = heap_object_values(src, v, NULL);
      uint32_t save = dst->sp;
      vm_ensure_stack(dst, save + count * 2u);
      for (uint32_t i = 0; i < count * 2u; i++) {
        dst->stack[save + i] = TJ_NIL;
      }
      dst->sp = save + count * 2u;
      for (uint32_t i = 0; i < count; i++) {
        uint32_t kid = heap_object_key_at(src, v, i);
        dst->stack[save + i * 2u] = tj_make_int((int32_t)kid);
        dst->stack[save + i * 2u + 1u] =
            copy_value(dst, src, vals[i], depth + 1);
      }
      TjValue obj = heap_make_object_from_stack(dst, save, count);
      dst->sp = save;
      return obj;
    }
    case HJ_MAP: {
      uint32_t pairs = 0;
      TjValue *data = NULL;
      heap_map_view(src, v, &pairs, &data);
      uint32_t save = dst->sp;
      vm_ensure_stack(dst, save + pairs * 2u);
      for (uint32_t i = 0; i < pairs * 2u; i++) {
        dst->stack[save + i] = TJ_NIL;
      }
      dst->sp = save + pairs * 2u;
      for (uint32_t i = 0; i < pairs; i++) {
        dst->stack[save + i * 2u] =
            copy_value(dst, src, data[i * 2u], depth + 1);
        dst->stack[save + i * 2u + 1u] =
            copy_value(dst, src, data[i * 2u + 1u], depth + 1);
      }
      TjValue map = heap_make_map_from_stack(dst, save, pairs);
      dst->sp = save;
      return map;
    }
    case HJ_CLOSURE: {
      uint32_t fid = 0;
      uint32_t env_count = 0;
      TjValue *env = NULL;
      heap_closure_view(src, v, &fid, &env_count, &env);
      uint32_t save = dst->sp;
      vm_ensure_stack(dst, save + env_count);
      for (uint32_t i = 0; i < env_count; i++) {
        dst->stack[save + i] = TJ_NIL;
      }
      dst->sp = save + env_count;
      for (uint32_t i = 0; i < env_count; i++) {
        dst->stack[save + i] =
            copy_value(dst, src, env[i], depth + 1);
      }
      TjValue cl = heap_make_closure_from_stack(dst, fid, save, env_count);
      dst->sp = save;
      return cl;
    }
    case HJ_CSTRUCT: {
      uint32_t sid = 0;
      uint32_t *sdata = heap_cstruct_data(src, v, &sid);
      TjValue out = heap_make_cstruct(dst, sid);
      uint32_t dsid = 0;
      uint32_t *ddata = heap_cstruct_data(dst, out, &dsid);
      uint32_t sz = dst->prog->ffi_structs[sid].size;
      if (sdata && ddata && sz) {
        memcpy(ddata, sdata, sz);
      }
      return out;
    }
    case HJ_REGEX: {
      const uint8_t *pat = NULL;
      uint32_t len = 0;
      uint32_t flags = 0;
      heap_regex_view(src, v, &pat, &len, &flags);
      return heap_make_regex(dst, pat, len, flags);
    }
    case HJ_FIBER:
      vm_fail(dst, "cannot pass a coroutine handle to a pthread");
      break;
    default:
      vm_fail(dst, "cannot copy value into pthread worker");
  }
  return TJ_NIL;
}

/* ------------------------------------------------------------------------- */
/* Worker program/VM construction and lifetime                               */
/* ------------------------------------------------------------------------- */

static Program *clone_worker_program(const Program *src) {
  Program *p = malloc(sizeof(*p));
  if (!p) {
    return NULL;
  }
  *p = *src;
  p->func_cap = src->nfuncs;
  if (src->nfuncs) {
    p->funcs = malloc((size_t)src->nfuncs * sizeof(TjFunc));
    if (!p->funcs) {
      free(p);
      return NULL;
    }
    memcpy(p->funcs, src->funcs, (size_t)src->nfuncs * sizeof(TjFunc));
  } else {
    p->funcs = NULL;
  }
  return p;
}

static void free_worker_program(Program *p) {
  if (!p) {
    return;
  }
  free(p->funcs);
  free(p);
}

typedef struct PthreadWorker PthreadWorker;
typedef struct PthreadVmState PthreadVmState;

typedef struct PthreadEntry {
  uint32_t id;
  pthread_t thread;
  PthreadWorker *worker;
  VM *worker_vm;
  Program *worker_prog;
  uint32_t argc;
  int wake_w;
  bool failed;
  bool done;
  bool claimed;
  char error[256];
  TjValue result;
  struct PthreadEntry *next;
} PthreadEntry;

struct PthreadVmState {
  PthreadEntry *head;
  int wake_r;
  int wake_w;
  PthreadWorker *workers;
  pthread_mutex_t pool_mu;
  pthread_cond_t pool_cv;
  pthread_cond_t done_cv;
  bool pool_stopping;
  bool pool_initialized;
};

struct PthreadWorker {
  pthread_t thread;
  PthreadVmState *ps;
  PthreadEntry *job;
  struct PthreadWorker *next;
};

static pthread_mutex_t g_thread_id_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_next_thread_id = 1u;
#define PTHREAD_HANDLE_BASE 0x02000000

static PthreadVmState *pthread_state(VM *vm, bool create) {
  PthreadVmState *st = (PthreadVmState *)vm->pthread_state;
  if (!st && create) {
    st = calloc(1, sizeof(*st));
    if (!st) {
      vm_fail(vm, "out of memory creating pthread state");
    }
    pthread_mutex_init(&st->pool_mu, NULL);
    pthread_cond_init(&st->pool_cv, NULL);
    pthread_cond_init(&st->done_cv, NULL);
    st->pool_initialized = true;
    st->wake_r = -1;
    st->wake_w = -1;
    vm->pthread_state = st;
  }
  return st;
}

static void pt_set_nonblock(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
}

static void pthread_ensure_wake(PthreadVmState *ps) {
  if (!ps || ps->wake_r >= 0) {
    return;
  }
  int fds[2] = {-1, -1};
  if (pipe(fds) == 0) {
    pt_set_nonblock(fds[0]);
    pt_set_nonblock(fds[1]);
    ps->wake_r = fds[0];
    ps->wake_w = fds[1];
  }
}

static void pthread_signal_wake_fd(int wake_w) {
  if (wake_w < 0) {
    return;
  }
  uint8_t byte = 1u;
  ssize_t n = write(wake_w, &byte, 1u);
  (void)n;
}

static void pthread_drain_wake(VM *vm) {
  PthreadVmState *ps = pthread_state(vm, false);
  if (!ps || ps->wake_r < 0) {
    return;
  }
  uint8_t buf[256];
  for (;;) {
    ssize_t n = read(ps->wake_r, buf, sizeof(buf));
    if (n > 0) {
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
}

static void destroy_worker(PthreadEntry *e) {
  if (e->worker_vm) {
    tj_vm_free(e->worker_vm);
    e->worker_vm = NULL;
  }
  if (e->worker_prog) {
    free_worker_program(e->worker_prog);
    e->worker_prog = NULL;
  }
}

static void pthread_run_job(PthreadEntry *e) {
  TjValue result = TJ_NIL;
  if (tj_vm_call_closure_rooted(e->worker_vm, 0, 1, e->argc, &result)) {
    e->failed = false;
    e->result = result;
  } else {
    e->failed = true;
    snprintf(e->error, sizeof(e->error), "%s", tj_vm_error(e->worker_vm));
  }
}

static void *pthread_worker_main(void *arg) {
  PthreadWorker *w = (PthreadWorker *)arg;
  PthreadVmState *ps = w->ps;
  for (;;) {
    pthread_mutex_lock(&ps->pool_mu);
    while (!w->job && !ps->pool_stopping) {
      pthread_cond_wait(&ps->pool_cv, &ps->pool_mu);
    }
    if (!w->job) {
      pthread_mutex_unlock(&ps->pool_mu);
      break;
    }
    PthreadEntry *e = w->job;
    int wake_w = e->wake_w;
    pthread_mutex_unlock(&ps->pool_mu);
    pthread_run_job(e);
    /*
     * Publish completion under the pool lock, then clear the slot.  The
     * entry is never touched after the release store, so async waiters may
     * reclaim it immediately once done becomes true.
     */
    pthread_mutex_lock(&ps->pool_mu);
    __atomic_store_n(&e->done, true, __ATOMIC_RELEASE);
    w->job = NULL;
    pthread_cond_broadcast(&ps->done_cv);
    pthread_mutex_unlock(&ps->pool_mu);
    pthread_signal_wake_fd(wake_w);
  }
  return NULL;
}

static int pthread_dispatch_job(PthreadVmState *ps, PthreadEntry *e) {
  if (!ps->pool_initialized) {
    return EINVAL;
  }
  pthread_mutex_lock(&ps->pool_mu);
  PthreadWorker *idle = NULL;
  for (PthreadWorker *w = ps->workers; w; w = w->next) {
    if (!w->job) {
      idle = w;
      break;
    }
  }
  if (idle) {
    idle->job = e;
    e->worker = idle;
    pthread_cond_broadcast(&ps->pool_cv);
    pthread_mutex_unlock(&ps->pool_mu);
    return 0;
  }
  PthreadWorker *nw = calloc(1, sizeof(*nw));
  if (!nw) {
    pthread_mutex_unlock(&ps->pool_mu);
    return ENOMEM;
  }
  nw->ps = ps;
  nw->job = e;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  (void)pthread_attr_setstacksize(&attr, 1024u * 1024u);
  int rc = pthread_create(&nw->thread, &attr, pthread_worker_main, nw);
  pthread_attr_destroy(&attr);
  if (rc != 0) {
    free(nw);
    pthread_mutex_unlock(&ps->pool_mu);
    return rc;
  }
  nw->next = ps->workers;
  ps->workers = nw;
  e->worker = nw;
  pthread_cond_broadcast(&ps->pool_cv);
  pthread_mutex_unlock(&ps->pool_mu);
  return 0;
}

static void pthread_wait_entry_done(PthreadVmState *ps, PthreadEntry *e) {
  if (!ps || !ps->pool_initialized || !e || !e->worker) {
    return;
  }
  pthread_mutex_lock(&ps->pool_mu);
  while (e->worker->job == e) {
    pthread_cond_wait(&ps->done_cv, &ps->pool_mu);
  }
  pthread_mutex_unlock(&ps->pool_mu);
}

static TjValue spawn_internal(VM *parent, uint32_t fid_hint,
                              TjValue parent_closure,
                              const TjValue *src_args, uint32_t argc) {
  if (fid_hint >= TJ_BUILTIN_BASE || fid_hint >= parent->prog->nfuncs) {
    vm_fail(parent, "pthread target is not a user function");
  }
  TjFunc *target = &parent->prog->funcs[fid_hint];
  if (argc < target->min_arity ||
      (!target->variadic && argc > target->arity)) {
    vm_fail(parent, "pthread function expects %u..%u arguments, got %u",
            target->min_arity,
            target->variadic ? 255u : (uint32_t)target->arity, argc);
  }
  Program *wprog = clone_worker_program(parent->prog);
  if (!wprog) {
    vm_fail(parent, "out of memory cloning program for pthread");
  }
  TjConfig wcfg = parent->cfg;
  wcfg.nargs = 0;
  wcfg.has_str_arg = false;
  wcfg.str_arg = NULL;
  VM *wvm = tj_vm_new(wprog, wcfg, parent->out);
  if (!wvm) {
    free_worker_program(wprog);
    vm_fail(parent, "out of memory creating pthread worker VM");
  }
  const uint32_t total = 1u + argc;
  vm_ensure_stack(wvm, total);
  for (uint32_t i = 0; i < total; i++) {
    wvm->stack[i] = TJ_NIL;
  }
  wvm->sp = total;

  if (setjmp(wvm->err_jmp) != 0) {
    char err[256];
    snprintf(err, sizeof(err), "%s", wvm->error);
    wvm->running = false;
    tj_vm_free(wvm);
    free_worker_program(wprog);
    vm_fail(parent, "pthread setup failed: %s", err);
  }
  wvm->failed = false;
  wvm->error[0] = '\0';
  wvm->running = true;
  if (parent_closure != TJ_NIL && tj_is_heap(parent_closure) &&
      heap_kind_of(parent, parent_closure) == HJ_CLOSURE) {
    wvm->stack[0] = copy_value(wvm, parent, parent_closure, 0);
  } else {
    wvm->stack[0] = heap_make_closure_from_stack(wvm, fid_hint, 0, 0);
  }
  for (uint32_t i = 0; i < argc; i++) {
    wvm->stack[1u + i] = copy_value(wvm, parent, src_args[i], 0);
  }
  wvm->running = false;

  PthreadEntry *e = calloc(1, sizeof(*e));
  if (!e) {
    tj_vm_free(wvm);
    free_worker_program(wprog);
    vm_fail(parent, "out of memory allocating pthread handle");
  }
  e->worker_vm = wvm;
  e->worker_prog = wprog;
  e->argc = argc;
  e->wake_w = -1;
  e->result = TJ_NIL;

  pthread_mutex_lock(&g_thread_id_lock);
  if (g_next_thread_id >
      (uint32_t)(TJ_INT_MAX - PTHREAD_HANDLE_BASE)) {
    pthread_mutex_unlock(&g_thread_id_lock);
    destroy_worker(e);
    free(e);
    vm_fail(parent, "too many pthread handles");
  }
  e->id = g_next_thread_id++;
  pthread_mutex_unlock(&g_thread_id_lock);

  PthreadVmState *ps = pthread_state(parent, true);
  pthread_ensure_wake(ps);
  e->wake_w = ps->wake_w;
  e->next = ps->head;
  ps->head = e;

  int rc = pthread_dispatch_job(ps, e);
  if (rc != 0) {
    ps->head = e->next;
    destroy_worker(e);
    free(e);
    vm_fail(parent, "pthread_create failed: %s", strerror(rc));
  }
  return tj_make_int(PTHREAD_HANDLE_BASE + (int32_t)e->id);
}

TjValue pthread_spawn_call(VM *vm, uint32_t fid, TjValue closure_env,
                           uint32_t arg_base, uint32_t argc) {
  return spawn_internal(vm, fid, closure_env, vm->stack + arg_base, argc);
}

static TjValue builtin_pthread_spawn(VM *vm, uint32_t arg_base,
                                     uint32_t argc) {
  TjValue fn = vm->stack[arg_base];
  uint32_t fid = 0;
  uint32_t env_count = 0;
  TjValue *env = NULL;
  if (!heap_closure_view(vm, fn, &fid, &env_count, &env)) {
    vm_fail(vm, "pthread_spawn expects a function value");
  }
  (void)env_count;
  (void)env;
  if (fid >= TJ_BUILTIN_BASE) {
    vm_fail(vm, "cannot pthread_spawn a builtin function");
  }
  const TjValue *args = NULL;
  uint32_t nargs = 0;
  if (argc == 1u) {
    args = NULL;
  } else if (argc == 2u && tj_is_heap(vm->stack[arg_base + 1u]) &&
             heap_kind_of(vm, vm->stack[arg_base + 1u]) == HJ_ARRAY) {
    TjValue arr = vm->stack[arg_base + 1u];
    nargs = heap_array_len(vm, arr);
    args = heap_array_data(vm, arr);
  } else {
    nargs = argc - 1u;
    args = vm->stack + arg_base + 1u;
  }
  return spawn_internal(vm, fid, fn, args, nargs);
}

static PthreadEntry *find_entry(VM *vm, TjValue handle) {
  if (!tj_is_int(handle)) {
    return NULL;
  }
  int32_t id = tj_as_int(handle);
  if (id <= PTHREAD_HANDLE_BASE) {
    return NULL;
  }
  uint32_t thread_id = (uint32_t)(id - PTHREAD_HANDLE_BASE);
  PthreadVmState *ps = pthread_state(vm, false);
  if (!ps) {
    return NULL;
  }
  for (PthreadEntry *e = ps->head; e; e = e->next) {
    if (e->id == thread_id) {
      return e;
    }
  }
  return NULL;
}

static void unlink_entry(VM *vm, PthreadEntry *e) {
  PthreadVmState *ps = pthread_state(vm, false);
  if (!ps || !e) {
    return;
  }
  PthreadEntry **pp = &ps->head;
  while (*pp && *pp != e) {
    pp = &(*pp)->next;
  }
  if (*pp == e) {
    *pp = e->next;
  }
}

static void pthread_claim_cleanup(VM *vm, void *data) {
  (void)vm;
  PthreadEntry *e = (PthreadEntry *)data;
  if (e) {
    e->claimed = false;
  }
}

static bool pthread_finish_join(VM *vm, PthreadEntry *e, TjValue *out) {
  PthreadVmState *ps = pthread_state(vm, false);
  pthread_wait_entry_done(ps, e);
  if (e->failed) {
    char errmsg[256];
    snprintf(errmsg, sizeof(errmsg), "%s", e->error);
    destroy_worker(e);
    free(e);
    vm_fail(vm, "pthread failed: %s", errmsg);
  }
  TjValue result = copy_value(vm, e->worker_vm, e->result, 0);
  destroy_worker(e);
  free(e);
  *out = result;
  return true;
}

bool pthread_try_join_value(VM *vm, TjValue handle, TjValue *out) {
  PthreadEntry *e = find_entry(vm, handle);
  if (!e) {
    return false;
  }
  if (!tj_vm_async_context(vm)) {
    unlink_entry(vm, e);
    return pthread_finish_join(vm, e, out);
  }
  if (e->claimed) {
    vm_fail(vm, "pthread handle is already being awaited");
  }
  e->claimed = true;
  tj_vm_async_set_cleanup(vm, pthread_claim_cleanup, e);
  PthreadVmState *ps = pthread_state(vm, false);
  if (!ps || ps->wake_r < 0) {
    pthread_ensure_wake(pthread_state(vm, true));
    ps = pthread_state(vm, false);
  }
  while (!__atomic_load_n(&e->done, __ATOMIC_ACQUIRE)) {
    if (ps && ps->wake_r >= 0) {
      tj_vm_async_wait_fd(vm, ps->wake_r, 1u);
      pthread_drain_wake(vm);
    } else {
      if (!tj_vm_async_sleep_task(vm, 1u)) {
        break;
      }
    }
  }
  tj_vm_async_set_cleanup(vm, NULL, NULL);
  unlink_entry(vm, e);
  return pthread_finish_join(vm, e, out);
}

static TjValue builtin_pthread_join(VM *vm, uint32_t arg_base) {
  TjValue out = TJ_NIL;
  if (!pthread_try_join_value(vm, vm->stack[arg_base], &out)) {
    vm_fail(vm, "pthread_join expects a valid pthread handle");
  }
  return out;
}

void pthread_vm_destroy(VM *vm) {
  if (!vm) {
    return;
  }
  PthreadVmState *ps = (PthreadVmState *)vm->pthread_state;
  if (!ps) {
    return;
  }
  if (ps->pool_initialized) {
    pthread_mutex_lock(&ps->pool_mu);
    ps->pool_stopping = true;
    pthread_cond_broadcast(&ps->pool_cv);
    pthread_mutex_unlock(&ps->pool_mu);
    PthreadWorker *w = ps->workers;
    while (w) {
      PthreadWorker *next = w->next;
      (void)pthread_join(w->thread, NULL);
      free(w);
      w = next;
    }
    ps->workers = NULL;
  }
  PthreadEntry *e = ps->head;
  while (e) {
    PthreadEntry *next = e->next;
    destroy_worker(e);
    free(e);
    e = next;
  }
  if (ps->wake_r >= 0) {
    close(ps->wake_r);
  }
  if (ps->wake_w >= 0) {
    close(ps->wake_w);
  }
  if (ps->pool_initialized) {
    pthread_mutex_destroy(&ps->pool_mu);
    pthread_cond_destroy(&ps->pool_cv);
    pthread_cond_destroy(&ps->done_cv);
  }
  free(ps);
  vm->pthread_state = NULL;
}

/* ------------------------------------------------------------------------- */
/* Shared synchronization primitives                                         */
/* ------------------------------------------------------------------------- */

enum {
  SYNC_MUTEX = 1,
  SYNC_COND = 2,
  SYNC_ATOMIC = 3
};

typedef struct SyncEntry SyncEntry;
typedef struct AsyncSyncWaiter AsyncSyncWaiter;
struct AsyncSyncWaiter {
  AsyncSyncWaiter *next;
  int wake_w;
  bool signaled;
  bool linked;
  SyncEntry *entry;
  int kind;
};

struct SyncEntry {
  int type;
  bool alive;
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  int64_t atomic_value;
  AsyncSyncWaiter *async_waiters;
};

static pthread_mutex_t g_sync_lock = PTHREAD_MUTEX_INITIALIZER;
static SyncEntry **g_sync = NULL;
static uint32_t g_sync_count = 0;
static uint32_t g_sync_cap = 0;

static int32_t sync_register(SyncEntry *e) {
  pthread_mutex_lock(&g_sync_lock);
  if (g_sync_count == g_sync_cap) {
    uint32_t nc = g_sync_cap ? g_sync_cap * 2u : 16u;
    SyncEntry **ns = realloc(g_sync, (size_t)nc * sizeof(SyncEntry *));
    if (!ns) {
      pthread_mutex_unlock(&g_sync_lock);
      return -1;
    }
    g_sync = ns;
    g_sync_cap = nc;
  }
  uint32_t idx = g_sync_count++;
  g_sync[idx] = e;
  pthread_mutex_unlock(&g_sync_lock);
  if (idx >= (uint32_t)TJ_INT_MAX) {
    return -1;
  }
  return (int32_t)idx + 1;
}

static SyncEntry *sync_lookup(VM *vm, TjValue handle, int want_type,
                              uint32_t *id_out) {
  if (!tj_is_int(handle)) {
    vm_fail(vm, "expected a pthread sync handle");
  }
  int32_t id = tj_as_int(handle);
  if (id <= 0) {
    vm_fail(vm, "invalid pthread sync handle");
  }
  pthread_mutex_lock(&g_sync_lock);
  SyncEntry *e = NULL;
  if ((uint32_t)id <= g_sync_count) {
    e = g_sync[(uint32_t)id - 1u];
  }
  if (!e || !e->alive || e->type != want_type) {
    pthread_mutex_unlock(&g_sync_lock);
    vm_fail(vm, "invalid or destroyed pthread sync handle");
  }
  pthread_mutex_unlock(&g_sync_lock);
  if (id_out) {
    *id_out = (uint32_t)id;
  }
  return e;
}

static void async_waiter_unlink(AsyncSyncWaiter *w) {
  if (!w || !w->linked) {
    return;
  }
  pthread_mutex_lock(&g_sync_lock);
  if (w->linked && w->entry) {
    AsyncSyncWaiter **pp = &w->entry->async_waiters;
    while (*pp && *pp != w) {
      pp = &(*pp)->next;
    }
    if (*pp == w) {
      *pp = w->next;
    }
    w->linked = false;
  }
  pthread_mutex_unlock(&g_sync_lock);
}

static void async_waiter_cleanup(VM *vm, void *data) {
  (void)vm;
  AsyncSyncWaiter *w = (AsyncSyncWaiter *)data;
  if (!w) {
    return;
  }
  async_waiter_unlink(w);
  free(w);
}

static void async_waiter_finish(VM *vm, AsyncSyncWaiter *w) {
  tj_vm_async_set_cleanup(vm, NULL, NULL);
  async_waiter_unlink(w);
  free(w);
}

static bool async_sync_wake_fds(VM *vm, int *wake_r, int *wake_w) {
  PthreadVmState *ps = pthread_state(vm, true);
  pthread_ensure_wake(ps);
  if (wake_r) {
    *wake_r = ps->wake_r;
  }
  if (wake_w) {
    *wake_w = ps->wake_w;
  }
  return ps->wake_r >= 0 && ps->wake_w >= 0;
}

static void sync_release_handle(VM *vm, TjValue handle, int want_type) {
  uint32_t id = 0;
  SyncEntry *e = sync_lookup(vm, handle, want_type, &id);
  pthread_mutex_lock(&g_sync_lock);
  if (e->async_waiters) {
    pthread_mutex_unlock(&g_sync_lock);
    vm_fail(vm, "cannot free pthread sync handle while async waiters exist");
  }
  if (e->alive) {
    e->alive = false;
    g_sync[id - 1u] = NULL;
  }
  pthread_mutex_unlock(&g_sync_lock);
  if (want_type == SYNC_MUTEX) {
    (void)pthread_mutex_destroy(&e->mutex);
  } else if (want_type == SYNC_COND) {
    (void)pthread_cond_destroy(&e->cond);
  }
  free(e);
}

static TjValue builtin_mutex_new(VM *vm) {
  SyncEntry *e = calloc(1, sizeof(*e));
  if (!e) {
    vm_fail(vm, "out of memory creating mutex");
  }
  e->type = SYNC_MUTEX;
  e->alive = true;
  int rc = pthread_mutex_init(&e->mutex, NULL);
  if (rc != 0) {
    free(e);
    vm_fail(vm, "pthread_mutex_init failed: %s", strerror(rc));
  }
  int32_t id = sync_register(e);
  if (id < 0) {
    pthread_mutex_destroy(&e->mutex);
    free(e);
    vm_fail(vm, "out of memory registering mutex");
  }
  return tj_make_int(id);
}

static TjValue builtin_cond_new(VM *vm) {
  SyncEntry *e = calloc(1, sizeof(*e));
  if (!e) {
    vm_fail(vm, "out of memory creating condition variable");
  }
  e->type = SYNC_COND;
  e->alive = true;
  int rc = pthread_cond_init(&e->cond, NULL);
  if (rc != 0) {
    free(e);
    vm_fail(vm, "pthread_cond_init failed: %s", strerror(rc));
  }
  int32_t id = sync_register(e);
  if (id < 0) {
    pthread_cond_destroy(&e->cond);
    free(e);
    vm_fail(vm, "out of memory registering condition variable");
  }
  return tj_make_int(id);
}

static TjValue builtin_atomic_new(VM *vm, uint32_t arg_base, uint32_t argc) {
  SyncEntry *e = calloc(1, sizeof(*e));
  if (!e) {
    vm_fail(vm, "out of memory creating atomic cell");
  }
  e->type = SYNC_ATOMIC;
  e->alive = true;
  e->atomic_value = argc ? pt_value_i64(vm, vm->stack[arg_base], "atomic") : 0;
  int32_t id = sync_register(e);
  if (id < 0) {
    free(e);
    vm_fail(vm, "out of memory registering atomic cell");
  }
  return tj_make_int(id);
}

static TjValue builtin_mutex_lock(VM *vm, uint32_t arg_base) {
  SyncEntry *e = sync_lookup(vm, vm->stack[arg_base], SYNC_MUTEX, NULL);
  int rc = pthread_mutex_trylock(&e->mutex);
  if (rc == 0) {
    return tj_make_int(0);
  }
  if (rc != EBUSY) {
    vm_fail(vm, "pthread_mutex_trylock failed: %s", strerror(rc));
  }
  if (!tj_vm_async_context(vm)) {
    rc = pthread_mutex_lock(&e->mutex);
    if (rc != 0) {
      vm_fail(vm, "pthread_mutex_lock failed: %s", strerror(rc));
    }
    return tj_make_int(0);
  }
  int wake_r = -1;
  int wake_w = -1;
  if (!async_sync_wake_fds(vm, &wake_r, &wake_w)) {
    rc = pthread_mutex_lock(&e->mutex);
    if (rc != 0) {
      vm_fail(vm, "pthread_mutex_lock failed: %s", strerror(rc));
    }
    return tj_make_int(0);
  }
  AsyncSyncWaiter *w = calloc(1, sizeof(*w));
  if (!w) {
    vm_fail(vm, "out of memory creating async mutex waiter");
  }
  w->wake_w = wake_w;
  w->entry = e;
  w->kind = SYNC_MUTEX;
  pthread_mutex_lock(&g_sync_lock);
  w->next = e->async_waiters;
  e->async_waiters = w;
  w->linked = true;
  pthread_mutex_unlock(&g_sync_lock);
  tj_vm_async_set_cleanup(vm, async_waiter_cleanup, w);
  for (;;) {
    rc = pthread_mutex_trylock(&e->mutex);
    if (rc == 0) {
      break;
    }
    if (rc != EBUSY) {
      async_waiter_finish(vm, w);
      vm_fail(vm, "pthread_mutex_trylock failed: %s", strerror(rc));
    }
    tj_vm_async_wait_fd(vm, wake_r, 1u);
    pthread_drain_wake(vm);
  }
  async_waiter_finish(vm, w);
  return tj_make_int(0);
}

static TjValue builtin_mutex_trylock(VM *vm, uint32_t arg_base) {
  SyncEntry *e = sync_lookup(vm, vm->stack[arg_base], SYNC_MUTEX, NULL);
  int rc = pthread_mutex_trylock(&e->mutex);
  if (rc == 0) {
    return TJ_TRUE;
  }
  if (rc == EBUSY) {
    return TJ_FALSE;
  }
  vm_fail(vm, "pthread_mutex_trylock failed: %s", strerror(rc));
}

static TjValue builtin_mutex_unlock(VM *vm, uint32_t arg_base) {
  SyncEntry *e = sync_lookup(vm, vm->stack[arg_base], SYNC_MUTEX, NULL);
  int rc = pthread_mutex_unlock(&e->mutex);
  if (rc != 0) {
    vm_fail(vm, "pthread_mutex_unlock failed: %s", strerror(rc));
  }
  pthread_mutex_lock(&g_sync_lock);
  for (AsyncSyncWaiter *w = e->async_waiters; w; w = w->next) {
    pthread_signal_wake_fd(w->wake_w);
  }
  pthread_mutex_unlock(&g_sync_lock);
  return tj_make_int(0);
}

static TjValue builtin_cond_wait(VM *vm, uint32_t arg_base) {
  SyncEntry *cv = sync_lookup(vm, vm->stack[arg_base], SYNC_COND, NULL);
  SyncEntry *mu =
      sync_lookup(vm, vm->stack[arg_base + 1u], SYNC_MUTEX, NULL);
  if (tj_vm_async_context(vm)) {
    int wake_r = -1;
    int wake_w = -1;
    if (!async_sync_wake_fds(vm, &wake_r, &wake_w)) {
      int rc = pthread_cond_wait(&cv->cond, &mu->mutex);
      if (rc != 0) {
        vm_fail(vm, "pthread_cond_wait failed: %s", strerror(rc));
      }
      return tj_make_int(0);
    }
    AsyncSyncWaiter *w = calloc(1, sizeof(*w));
    if (!w) {
      vm_fail(vm, "out of memory creating async cond waiter");
    }
    w->wake_w = wake_w;
    w->entry = cv;
    w->kind = SYNC_COND;
    pthread_mutex_lock(&g_sync_lock);
    w->next = cv->async_waiters;
    cv->async_waiters = w;
    w->linked = true;
    pthread_mutex_unlock(&g_sync_lock);
    tj_vm_async_set_cleanup(vm, async_waiter_cleanup, w);
    int urc = pthread_mutex_unlock(&mu->mutex);
    if (urc != 0) {
      async_waiter_finish(vm, w);
      vm_fail(vm, "pthread_mutex_unlock failed: %s", strerror(urc));
    }
    while (!__atomic_load_n(&w->signaled, __ATOMIC_ACQUIRE)) {
      tj_vm_async_wait_fd(vm, wake_r, 1u);
      pthread_drain_wake(vm);
    }
    async_waiter_finish(vm, w);
    (void)builtin_mutex_lock(vm, arg_base + 1u);
    return tj_make_int(0);
  }
  int rc = pthread_cond_wait(&cv->cond, &mu->mutex);
  if (rc != 0) {
    vm_fail(vm, "pthread_cond_wait failed: %s", strerror(rc));
  }
  return tj_make_int(0);
}

static TjValue builtin_cond_signal(VM *vm, uint32_t arg_base, bool broadcast) {
  SyncEntry *cv = sync_lookup(vm, vm->stack[arg_base], SYNC_COND, NULL);
  bool woke_async = false;
  pthread_mutex_lock(&g_sync_lock);
  if (broadcast) {
    AsyncSyncWaiter *w = cv->async_waiters;
    cv->async_waiters = NULL;
    while (w) {
      AsyncSyncWaiter *next = w->next;
      w->linked = false;
      __atomic_store_n(&w->signaled, true, __ATOMIC_RELEASE);
      pthread_signal_wake_fd(w->wake_w);
      woke_async = true;
      w = next;
    }
  } else {
    AsyncSyncWaiter *w = cv->async_waiters;
    if (w) {
      cv->async_waiters = w->next;
      w->linked = false;
      __atomic_store_n(&w->signaled, true, __ATOMIC_RELEASE);
      pthread_signal_wake_fd(w->wake_w);
      woke_async = true;
    }
  }
  pthread_mutex_unlock(&g_sync_lock);
  if (broadcast) {
    int rc = pthread_cond_broadcast(&cv->cond);
    if (rc != 0) {
      vm_fail(vm, "pthread_cond_broadcast failed: %s", strerror(rc));
    }
  } else if (!woke_async) {
    int rc = pthread_cond_signal(&cv->cond);
    if (rc != 0) {
      vm_fail(vm, "pthread_cond_signal failed: %s", strerror(rc));
    }
  }
  return tj_make_int(0);
}

static TjValue builtin_atomic_load(VM *vm, uint32_t arg_base) {
  SyncEntry *e = sync_lookup(vm, vm->stack[arg_base], SYNC_ATOMIC, NULL);
  int64_t v = __atomic_load_n(&e->atomic_value, __ATOMIC_SEQ_CST);
  return pt_make_i64(vm, v);
}

static TjValue builtin_atomic_store(VM *vm, uint32_t arg_base) {
  SyncEntry *e = sync_lookup(vm, vm->stack[arg_base], SYNC_ATOMIC, NULL);
  int64_t v = pt_value_i64(vm, vm->stack[arg_base + 1u], "atomic_store");
  __atomic_store_n(&e->atomic_value, v, __ATOMIC_SEQ_CST);
  return pt_make_i64(vm, v);
}

static TjValue builtin_atomic_addsub(VM *vm, uint32_t arg_base, bool sub) {
  SyncEntry *e = sync_lookup(vm, vm->stack[arg_base], SYNC_ATOMIC, NULL);
  int64_t delta = pt_value_i64(vm, vm->stack[arg_base + 1u],
                               sub ? "atomic_sub" : "atomic_add");
  int64_t v = sub
                  ? __atomic_sub_fetch(&e->atomic_value, delta,
                                       __ATOMIC_SEQ_CST)
                  : __atomic_add_fetch(&e->atomic_value, delta,
                                       __ATOMIC_SEQ_CST);
  return pt_make_i64(vm, v);
}

static TjValue builtin_atomic_exchange(VM *vm, uint32_t arg_base) {
  SyncEntry *e = sync_lookup(vm, vm->stack[arg_base], SYNC_ATOMIC, NULL);
  int64_t v = pt_value_i64(vm, vm->stack[arg_base + 1u], "atomic_exchange");
  int64_t old = __atomic_exchange_n(&e->atomic_value, v, __ATOMIC_SEQ_CST);
  return pt_make_i64(vm, old);
}

static TjValue builtin_atomic_cas(VM *vm, uint32_t arg_base) {
  SyncEntry *e = sync_lookup(vm, vm->stack[arg_base], SYNC_ATOMIC, NULL);
  int64_t expected =
      pt_value_i64(vm, vm->stack[arg_base + 1u], "atomic_cas");
  int64_t desired =
      pt_value_i64(vm, vm->stack[arg_base + 2u], "atomic_cas");
  bool ok = __atomic_compare_exchange_n(&e->atomic_value, &expected, desired,
                                        false, __ATOMIC_SEQ_CST,
                                        __ATOMIC_SEQ_CST);
  return ok ? TJ_TRUE : TJ_FALSE;
}

/*
 * A zygote child inherits a quiescent copy of the parent's synchronization
 * tables.  Parent threads are intentionally not carried across fork, so
 * drop inherited pthread handles and reinitialize the process-local locks.
 * Preloaded atomic values remain available to the child through g_sync.
 */
void pthread_vm_after_fork(VM *vm) {
  if (vm) {
    PthreadVmState *ps = (PthreadVmState *)vm->pthread_state;
    if (ps) {
      if (ps->wake_r >= 0) {
        close(ps->wake_r);
      }
      if (ps->wake_w >= 0) {
        close(ps->wake_w);
      }
      free(ps);
    }
    vm->pthread_state = NULL;
  }
  (void)pthread_mutex_init(&g_io_lock, NULL);
  (void)pthread_mutex_init(&g_thread_id_lock, NULL);
  g_next_thread_id = 1u;
  (void)pthread_mutex_init(&g_sync_lock, NULL);
  for (uint32_t i = 0; i < g_sync_count; i++) {
    SyncEntry *e = g_sync[i];
    if (!e || !e->alive) {
      continue;
    }
    if (e->type == SYNC_MUTEX) {
      (void)pthread_mutex_init(&e->mutex, NULL);
    } else if (e->type == SYNC_COND) {
      (void)pthread_cond_init(&e->cond, NULL);
    }
  }
}

/* ------------------------------------------------------------------------- */
/* Public builtin dispatch                                                   */
/* ------------------------------------------------------------------------- */

bool pthread_builtin_call(VM *vm, uint32_t bid, uint32_t arg_base,
                          uint32_t argc, TjValue *out) {
  TjValue r;
  switch (bid) {
    case BI_PTHREAD_SPAWN:
      r = builtin_pthread_spawn(vm, arg_base, argc);
      break;
    case BI_PTHREAD_JOIN:
      r = builtin_pthread_join(vm, arg_base);
      break;
    case BI_PTHREAD_SELF:
      r = heap_make_u64(vm, (uint64_t)(uintptr_t)pthread_self());
      break;
    case BI_PTHREAD_YIELD:
      (void)sched_yield();
      r = tj_make_int(0);
      break;
    case BI_MUTEX_NEW:
      r = builtin_mutex_new(vm);
      break;
    case BI_MUTEX_LOCK:
      r = builtin_mutex_lock(vm, arg_base);
      break;
    case BI_MUTEX_TRYLOCK:
      r = builtin_mutex_trylock(vm, arg_base);
      break;
    case BI_MUTEX_UNLOCK:
      r = builtin_mutex_unlock(vm, arg_base);
      break;
    case BI_MUTEX_FREE:
      sync_release_handle(vm, vm->stack[arg_base], SYNC_MUTEX);
      r = tj_make_int(0);
      break;
    case BI_COND_NEW:
      r = builtin_cond_new(vm);
      break;
    case BI_COND_WAIT:
      r = builtin_cond_wait(vm, arg_base);
      break;
    case BI_COND_SIGNAL:
      r = builtin_cond_signal(vm, arg_base, false);
      break;
    case BI_COND_BROADCAST:
      r = builtin_cond_signal(vm, arg_base, true);
      break;
    case BI_COND_FREE:
      sync_release_handle(vm, vm->stack[arg_base], SYNC_COND);
      r = tj_make_int(0);
      break;
    case BI_ATOMIC_NEW:
      r = builtin_atomic_new(vm, arg_base, argc);
      break;
    case BI_ATOMIC_LOAD:
      r = builtin_atomic_load(vm, arg_base);
      break;
    case BI_ATOMIC_STORE:
      r = builtin_atomic_store(vm, arg_base);
      break;
    case BI_ATOMIC_ADD:
      r = builtin_atomic_addsub(vm, arg_base, false);
      break;
    case BI_ATOMIC_SUB:
      r = builtin_atomic_addsub(vm, arg_base, true);
      break;
    case BI_ATOMIC_EXCHANGE:
      r = builtin_atomic_exchange(vm, arg_base);
      break;
    case BI_ATOMIC_CAS:
      r = builtin_atomic_cas(vm, arg_base);
      break;
    case BI_ATOMIC_FREE:
      sync_release_handle(vm, vm->stack[arg_base], SYNC_ATOMIC);
      r = tj_make_int(0);
      break;
    default:
      return false;
  }
  *out = r;
  return true;
}
