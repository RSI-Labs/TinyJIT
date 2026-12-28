#ifndef TINYJIT_RUNTIME_H
#define TINYJIT_RUNTIME_H

#include "tj.h"
#include "context.h"

#include <setjmp.h>
#include <stdio.h>

/* ------------------------------------------------------------------------- */
/* Heap cell layout                                                           */
/* ------------------------------------------------------------------------- */

/*
 * Every heap object starts with one 32-bit header word:
 *
 *   bit 31      : GC mark bit (only set while a collection is in progress)
 *   bits 30..27 : kind (0 free, 1 string, 2 array, 3 object, 4..9 numbers,
 *                       10 JSON map, 11 closure/function)
 *   bits 26..0  : kind-specific count/data
 *
 * Strings: count = byte length, payload = bytes (no terminator, no padding
 *          beyond a 4-byte cell boundary).
 * Arrays : count = element count, payload = count * 4-byte TjValue.
 * Objects: count = field count, payload = ceil(count/2) cells of packed u16
 *          keys followed by count aligned u32 values. Total cells equal the
 *          old 6-byte-record layout (1 + ceil(count/2) + count) but values are
 *          naturally aligned and contiguous for faster GC and JIT access.
 */

#define HJ_MARK 0x80000000u
#define HJ_KIND_SHIFT 27u
#define HJ_KIND_MASK 15u
#define HJ_DATA_MASK 0x07FFFFFFu

enum {
  HJ_FREE = 0,
  HJ_STRING = 1,
  HJ_ARRAY = 2,
  HJ_OBJECT = 3,
  HJ_I32 = 4,
  HJ_U32 = 5,
  HJ_I64 = 6,
  HJ_U64 = 7,
  HJ_F32 = 8,
  HJ_F64 = 9,
  HJ_MAP = 10,
  HJ_CLOSURE = 11,
  HJ_REGEX = 12,
  HJ_FIBER = 13,
  HJ_TYPED_ARRAY = 14,
  HJ_CSTRUCT = 15
};

#define HJ_RAW_PTR_MARK 0x200u
#define HJ_RAW_SLICE_MARK 0x300u

static inline bool hj_is_raw_marker(uint32_t marker) {
  return (marker >= HJ_RAW_PTR_MARK &&
          marker <= HJ_RAW_PTR_MARK + (uint32_t)NUM_F64) ||
         (marker >= HJ_RAW_SLICE_MARK &&
          marker <= HJ_RAW_SLICE_MARK + (uint32_t)NUM_F64);
}

static inline bool hj_is_raw_ptr_marker(uint32_t marker) {
  return marker >= HJ_RAW_PTR_MARK &&
         marker <= HJ_RAW_PTR_MARK + (uint32_t)NUM_F64;
}

static inline bool hj_is_raw_slice_marker(uint32_t marker) {
  return marker >= HJ_RAW_SLICE_MARK &&
         marker <= HJ_RAW_SLICE_MARK + (uint32_t)NUM_F64;
}

static inline uint32_t hj_kind(uint32_t header) {
  return (header >> HJ_KIND_SHIFT) & HJ_KIND_MASK;
}

static inline uint32_t hj_count(uint32_t header) {
  return header & HJ_DATA_MASK;
}

/*
 * Compact fixed-shape small-object encoding for HJ_OBJECT.  When a program
 * has at most 4096 distinct keys, 1..2 field objects pack up to two 12-bit
 * key ids directly into the header payload:
 *
 *   bit 26       compact flag
 *   bits 25..24  field count (0..2)
 *   bits 23..12  key 0
 *   bits 11..0   key 1
 *
 * Only values follow the header (header + count cells = 8 B for one field,
 * 12 B for two fields instead of the legacy 12 B / 16 B layout).
 */
#define HJ_OBJECT_COMPACT 0x04000000u
#define HJ_OBJECT_COMPACT_KEY_BITS 12u
#define HJ_OBJECT_COMPACT_MAX_KEYS 4096u

static inline bool hj_object_compact(uint32_t header) {
  return (header & HJ_OBJECT_COMPACT) != 0;
}

static inline uint32_t hj_object_field_count(uint32_t header) {
  if (hj_object_compact(header)) {
    return (header >> 24) & 3u;
  }
  return hj_count(header);
}

static inline uint32_t hj_object_value_offset(uint32_t header) {
  if (hj_object_compact(header)) {
    return 1u;
  }
  return 1u + (hj_count(header) + 1u) / 2u;
}

static inline uint32_t hj_string_words(uint32_t len) {
  return 1u + (len + 3u) / 4u;
}

static inline uint32_t hj_array_words(uint32_t count) {
  return 1u + count;
}

static inline uint32_t hj_object_words(uint32_t count) {
  return 1u + (count + 1u) / 2u + count;
}

static inline uint32_t hj_regex_words(uint32_t len) {
  return 2u + (len + 3u) / 4u;
}

static inline uint32_t hj_fiber_words(void) {
  return 2u;
}

static inline uint32_t hj_typed_elem_size(uint32_t kind) {
  switch (kind) {
    case NUM_I8:
    case NUM_U8: return 1u;
    case NUM_I16:
    case NUM_U16: return 2u;
    case NUM_INT29:
    case NUM_I32:
    case NUM_U32:
    case NUM_F32: return 4u;
    case NUM_I64:
    case NUM_U64:
    case NUM_F64: return 8u;
    default: return 0u;
  }
}

static inline uint64_t hj_typed_array_words64(uint32_t kind,
                                               uint32_t count) {
  uint64_t es = hj_typed_elem_size(kind);
  if (es == 0) {
    return 0;
  }
  return 2u + ((uint64_t)count * es + 3u) / 4u;
}

static inline bool hj_is_number_kind(uint32_t kind) {
  return kind >= HJ_I32 && kind <= HJ_F64;
}

static inline uint32_t hj_number_words(uint32_t kind) {
  return (kind == HJ_I64 || kind == HJ_U64 || kind == HJ_F64) ? 3u : 2u;
}

/* ------------------------------------------------------------------------- */
/* VM state                                                                   */
/* ------------------------------------------------------------------------- */

typedef struct JitChunk {
  uint8_t *base;
  uint32_t cap;
  uint32_t used;
  bool apple_jit;
  struct JitChunk *next;
} JitChunk;

typedef struct JitSharedMap {
  uint8_t *base;
  size_t size;
  struct JitSharedMap *next;
} JitSharedMap;

typedef struct {
  void *jit_code;
  uint32_t jit_size;
  uint32_t osr_off;
  uint16_t hot;
  uint8_t flags;
  uint8_t reserved;
} TjFuncRuntime;

/* Runtime helper slots used by position-independent JIT code. */
enum {
  TJ_RT_HELPER_GETIDX = 0,
  TJ_RT_HELPER_SETIDX,
  TJ_RT_HELPER_GETPROP,
  TJ_RT_HELPER_SETPROP,
  TJ_RT_HELPER_BINOP,
  TJ_RT_HELPER_NEG,
  TJ_RT_HELPER_SQRT,
  TJ_RT_HELPER_BUILTIN,
  TJ_RT_HELPER_CALL,
  TJ_RT_HELPER_CALLV,
  TJ_RT_HELPER_CALLVA,
  TJ_RT_HELPER_DEOPT,
  TJ_RT_HELPER_FAST_DEOPT,
  TJ_RT_HELPER_FAST_PUSH_ROOT,
  TJ_RT_HELPER_MAKE_ARRAY,
  TJ_RT_HELPER_MAKE_OBJECT,
  TJ_RT_HELPER_GETGLOBAL,
  TJ_RT_HELPER_SETGLOBAL,
  TJ_RT_HELPER_MAKE_CLOSURE,
  TJ_RT_HELPER_RAW_FUSED_GET,
  TJ_RT_HELPER_RAW_FUSED_SET,
  TJ_RT_HELPER_MAKE_NUMBER_RAW,
  TJ_RT_HELPER_ASM_RESULT,
  TJ_RT_HELPER_FAST_DEOPT_UNBOXED,
  TJ_RT_HELPER_COUNT
};

typedef struct {
  uint32_t off;
  uint32_t words;
} TjFreeBlock;

typedef struct {
  int32_t fd;
  uint8_t events;
} TjNetReady;

#define TJ_MAX_HANDLERS 64u

typedef struct {
  jmp_buf env;
  uint32_t target_pc;
  uint32_t saved_sp;
  uint32_t saved_depth;
  uint32_t saved_cur_fn;
  uint32_t saved_jit_depth;
} TjExcHandler;

typedef struct VM VM;

/*
 * Persistent one-byte type feedback recorded per bytecode site while a
 * function is warming up.  Feedback tables are allocated lazily only for
 * functions that actually become hot, so cold programs pay zero bytes.
 */
enum {
  TJ_FB_UNKNOWN = 0,
  TJ_FB_INT = 1,
  TJ_FB_SMALL = 2,
  TJ_FB_NUM = 3,
  TJ_FB_ARRAY = 4,
  TJ_FB_TYPED_BASE = 0x10, /* | TjNumKind */
  TJ_FB_OBJECT_BASE = 0x20, /* | field count (0..15) */
  TJ_FB_OTHER = 0x30,
  TJ_FB_RAW_PTR_BASE = 0x50,   /* | TjNumKind */
  TJ_FB_RAW_SLICE_BASE = 0x60, /* | TjNumKind */
  TJ_FB_POLY = 0xFE
};

/*
 * Shared cold-path trampolines.  Each stub calls one C runtime helper while
 * preserving the JIT's allocatable registers (x9..x15), reloads the value
 * stack base after a possible stack growth, optionally stores w0 into the
 * destination slot encoded in w4, and returns to the per-function cold block.
 */
enum {
  TJ_COLD_GETIDX = 0,
  TJ_COLD_SETIDX,
  TJ_COLD_GETPROP,
  TJ_COLD_SETPROP,
  TJ_COLD_BINOP,
  TJ_COLD_NEG,
  TJ_COLD_BUILTIN,
  TJ_COLD_CALL,
  TJ_COLD_MAKE_ARRAY,
  TJ_COLD_MAKE_OBJ,
  TJ_COLD_GETGLOBAL,
  TJ_COLD_SETGLOBAL,
  TJ_COLD_CLOSURE,
  TJ_COLD_CALLV,
  TJ_COLD_CALLVA,
  TJ_COLD_DEOPT,
  TJ_COLD_RAW_FUSED_GET,
  TJ_COLD_RAW_FUSED_SET,
  TJ_COLD_CALL_INDIRECT,
  TJ_COLD_STUB_COUNT
};

enum {
  TJ_FIBER_READY = 0,
  TJ_FIBER_RUNNING = 1,
  TJ_FIBER_SUSPENDED = 2,
  TJ_FIBER_DONE = 3,
  TJ_FIBER_DEAD = 4,
  TJ_FIBER_WAIT_TASK = 5,
  TJ_FIBER_WAIT_TIMER = 6,
  TJ_FIBER_WAIT_FD = 7
};

typedef struct {
  int fd;
  uint8_t events;
  uint8_t revents;
} TjAsyncEvent;

typedef void (*TjAsyncCleanupFn)(VM *vm, void *data);

typedef struct TjFiber {
  VM *vm;
  TjCtx *ctx;
  void *cstack;
  size_t cstack_size;
  TjValue *stack;
  uint32_t stack_cap;
  uint32_t sp;
  uint32_t cur_fn;
  uint32_t depth;
  uint32_t jit_depth;
  TjExcHandler *exc_handlers;
  uint32_t exc_depth;
  TjValue thrown_value;
  TjValue start_env;
  TjValue result;
  TjValue yielded;
  TjValue sent;
  uint32_t start_fid;
  uint32_t start_argc;
  uint8_t state;
  bool is_main;
  bool gc_mark;
  bool force_direct_call;
  bool is_async;
  bool scheduled;
  bool async_queued;
  bool failed;
  bool cancelled;
  bool cancel_requested;
  bool wait_has_deadline;
  bool wait_timed_out;
  bool error_observed;
  bool has_error_value;
  bool has_uncaught_value;
  TjValue error_value;
  TjValue uncaught_value;
  char error[192];
  uint32_t *wait_targets;
  uint32_t wait_ntargets;
  uint32_t wait_cap;
  int wait_fd;
  uint8_t wait_events;
  TjAsyncEvent *wait_evlist;
  uint32_t wait_nevents;
  uint32_t wait_evcap;
  int wait_pid;
  bool wait_pid_ready;
  uint64_t wait_deadline_ns;
  uint64_t finish_seq;
  jmp_buf err_jmp;
  struct TjFiber *caller;
  uint32_t index;
  uint32_t parent_index;
  int restore_fd;
  int restore_flags;
  TjAsyncCleanupFn cleanup_fn;
  void *cleanup_data;
} TjFiber;

struct VM {
  Program *prog;
  TjConfig cfg;
  FILE *out;

  /*
   * Per-process helper address table.  Position-independent JIT code loads
   * runtime helper addresses from here via offsets relative to x19 (VM *),
   * so cached native code contains no absolute host addresses.
   */
  void *rt_helpers[TJ_RT_HELPER_COUNT];

  /* Language value stack: one uint32_t per local/temporary. */
  uint32_t *stack;
  uint32_t stack_cap;
  uint32_t sp;
  uint32_t stack_peak;

  /* Runtime slots for the constant pool (loaded once per run). */
  uint32_t *const_vals;
  TjValue *globals;
  uint32_t globals_cap;

  /* Packed heap. */
  uint32_t *heap;
  uint32_t heap_used;
  uint32_t heap_cap;
  bool heap_mmap;
  bool heap_reserved;
  uint32_t heap_reserved_words;
  uint32_t heap_peak_used;
  uint32_t heap_peak_cap;
  uint32_t heap_allocs;
  TjFreeBlock *free_blocks;
  uint32_t nfree;
  uint32_t free_cap;
  bool free_blocks_mmap;
  uint32_t free_cells;
  uint32_t small_free2;
  uint32_t small_free3;
  uint32_t small_free4;
  uint32_t gc_count;
  uint32_t gc_minor_count;
  uint32_t gc_young_start;
  uint32_t gc_young_limit;
  uint32_t gc_young_budget;
  uint32_t gc_minor_since_major;
  uint32_t gc_last_live;
  uint32_t gc_aux_peak_words;
  uint32_t *gc_fwd;
  uint32_t gc_fwd_cap;
  bool gc_fwd_mmap;
  uint32_t *gc_worklist;
  uint32_t gc_worklist_cap;
  bool gc_worklist_mmap;

  /* Call depth accounting; execution frames live on the host stack. */
  uint32_t depth;
  uint32_t depth_peak;
  uint32_t jit_depth;
  uint32_t jit_depth_peak;
  uint32_t cur_fn;

  /* Writable/executable code arena. */
  JitChunk *jit_chunks;
  uint64_t jit_code_bytes;
  uint64_t jit_arena_used_bytes;
  uint64_t jit_mapped_bytes;
  uint64_t jit_compiles;
  uint64_t jit_calls;
  uint64_t interp_calls;
  uint64_t builtin_calls;
  uint64_t jit_loop_specs;
  uint64_t jit_deopts;
  uint64_t jit_ir_funcs;
  uint64_t jit_ir_values;
  uint64_t jit_fast_funcs;
  uint64_t jit_shared_bytes;
  uint64_t jit_cache_hits;
  uint64_t jit_cache_misses;
  uint64_t jit_cache_puts;
  uint64_t jit_program_hash;
  bool jit_program_hash_ready;
  bool jit_cache_broken;
  bool jit_stub_pack_attempted;
  bool jit_stub_pack_loaded;
  JitSharedMap *jit_shared_maps;
  TjFuncRuntime *func_rt;
  uint32_t *func_rt_map;
  uint32_t func_rt_count;
  uint32_t func_rt_cap;
  uint32_t *func_feedback_map;
  uint8_t **feedback_bufs;
  uint32_t func_feedback_n;
  uint32_t feedback_count;
  uint32_t feedback_cap;
  uint64_t feedback_bytes;
  bool jit_available;

  bool failed;
  bool running;
  bool consts_ready;
  jmp_buf err_jmp;
  char error[256];

  TjExcHandler *exc_handlers;
  uint32_t exc_depth;
  TjValue thrown_value;

  /* Cooperative fibers (coroutines, async tasks, spawned threads). */
  TjFiber **fibers;
  uint32_t nfibers;
  uint32_t cap_fibers;
  TjFiber *current;
  TjFiber *gc_temp_fiber;
  bool force_direct_call;
  void *fiber_cstack_pool[4];
  uint32_t fiber_cstack_pool_count;

  /* Async task scheduler + event loop (lazily allocated). */
  uint32_t *async_ready;
  uint32_t async_ready_head;
  uint32_t async_ready_count;
  uint32_t async_ready_cap;
  TjFiber *async_driver;
  uint64_t async_seq;
  int async_backend;
  uint8_t *async_fd_events;
  uint32_t async_fd_cap;
  void *async_event_buf;
  uint32_t async_event_cap;
  uint32_t *async_proc_pids;
  uint32_t async_proc_count;
  uint32_t async_proc_cap;

  /* Network event loop and runtime random state. */
  int net_backend;
  uint8_t *net_watch;
  uint32_t net_watch_cap;
  TjNetReady *net_ready;
  uint32_t net_ready_cap;
  uint32_t net_ready_count;
  void *net_event_buf;
  uint32_t net_event_cap;
  uint32_t rng_state;

  /*
   * Lazily generated ARM64 numeric fast-path stubs. One stub per binary
   * numeric opcode plus unary neg and sqrt; shared by all JIT functions.
   */
  void *numeric_stubs[OP_GE - OP_ADD + 1];
  void *numeric_neg_stub;
  void *numeric_sqrt_stub;
  void *cold_stubs[TJ_COLD_STUB_COUNT];

  /* Lazily allocated f64 -> shortest decimal cache for JSON stringify. */
  void *json_cache;

  /* Lazily allocated C FFI symbol/library cache (NULL for non-FFI programs). */
  void *ffi_state;
  /* Lazily allocated persistent HTTP/1.1 connection pool. */
  void *http_state;

  /* Lazily allocated real-pthread registry and worker entry bypass state. */
  void *pthread_state;
  uint32_t pthread_force_fid;
  bool pthread_force_once;
};

/* vm.c */
VM *tj_vm_new(Program *program, TjConfig cfg, FILE *out);
void tj_vm_free(VM *vm);
TjFuncRuntime *vm_func_rt(VM *vm, uint32_t fid);
const TjFuncRuntime *vm_func_rt_const(const VM *vm, uint32_t fid);
bool tj_vm_run(VM *vm);
bool tj_vm_call_closure_rooted(VM *vm, uint32_t closure_slot,
                               uint32_t arg_base, uint32_t argc,
                               TjValue *out);
bool tj_vm_call_named(VM *vm, const char *name, uint32_t name_len,
                      uint32_t arg_base, uint32_t argc, TjValue *out);
void tj_vm_after_fork(VM *vm);
void tj_vm_async_after_fork(VM *vm);
void tj_vm_async_destroy(VM *vm);
bool tj_vm_async_context(VM *vm);
bool tj_vm_async_sleep_task(VM *vm, uint64_t ms);
void tj_vm_async_sleep_drive(VM *vm, uint64_t ms);
void tj_vm_async_wait_fd(VM *vm, int fd, uint8_t events);
bool tj_vm_async_wait_fd_timeout(VM *vm, int fd, uint8_t events,
                                 uint64_t timeout_ms, bool *timed_out);
bool tj_vm_async_wait_events(VM *vm, TjAsyncEvent *events, uint32_t nevents,
                             int pid, bool has_timeout,
                             uint64_t timeout_ms, bool *timed_out);
void tj_vm_async_set_cleanup(VM *vm, TjAsyncCleanupFn fn, void *data);
void tj_vm_async_note_fd_restore(VM *vm, int fd, int flags);
void tj_vm_async_restore_fd(VM *vm);
void tj_vm_async_fd_closed(VM *vm, int fd);
int tj_vm_async_drain(VM *vm, bool has_timeout, uint64_t timeout_ms);
void tj_vm_collect(VM *vm);
void tj_vm_get_stats(VM *vm, TjStats *stats);
const char *tj_vm_error(const VM *vm);
void tj_release_allocator_pages(void);

void vm_fail(VM *vm, const char *fmt, ...)
    __attribute__((noreturn, format(printf, 2, 3)));
void vm_throw_value(VM *vm, TjValue value) __attribute__((noreturn));
void vm_ensure_stack(VM *vm, uint32_t slots);
int32_t vm_to_i32(VM *vm, TjValue value, const char *what);
bool vm_numeric_format(VM *vm, TjValue value, char *buf, size_t cap);
void vm_print_value(FILE *out, VM *vm, TjValue value, bool quoted,
                    uint32_t depth);

/* Runtime helpers called by generated code and by the interpreter. */
TjValue tj_rt_call(VM *vm, uint32_t fid, uint32_t base, uint32_t argc);
TjValue tj_rt_builtin(VM *vm, uint32_t bid, uint32_t base, uint32_t argc);
TjValue tj_rt_make_array(VM *vm, uint32_t base, uint32_t count);
TjValue tj_rt_make_object(VM *vm, uint32_t base, uint32_t pairs);
TjValue tj_rt_getidx(VM *vm, TjValue arr, TjValue idx);
TjValue tj_rt_setidx(VM *vm, TjValue arr, TjValue idx, TjValue val);
TjValue tj_rt_raw_fused_getidx(VM *vm, uint32_t op, TjValue a, TjValue b,
                               TjValue idx);
TjValue tj_rt_raw_fused_setidx(VM *vm, uint32_t op, TjValue a, TjValue b,
                               TjValue idx, TjValue val);
TjValue tj_rt_raw_scratch_getidx(VM *vm, uint64_t addr, uint32_t kind,
                                 TjValue idx, TjValue off);
TjValue tj_rt_raw_scratch_setidx(VM *vm, uint64_t addr, uint32_t kind,
                                 TjValue idx, TjValue val, TjValue off);
TjValue tj_rt_getprop(VM *vm, TjValue obj, uint32_t key);
TjValue tj_rt_setprop(VM *vm, TjValue obj, TjValue val, uint32_t key);
TjValue tj_rt_binop(VM *vm, uint32_t op, TjValue a, TjValue b);
TjValue tj_rt_neg(VM *vm, TjValue a);
TjValue tj_rt_sqrt(VM *vm, TjValue a);
TjValue tj_rt_make_number_raw(VM *vm, uint32_t kind, uint64_t bits);
TjValue tj_rt_asm_result(VM *vm, uint64_t bits);
TjValue tj_rt_not(TjValue a);
TjValue tj_rt_getglobal(VM *vm, uint32_t key);
TjValue tj_rt_setglobal(VM *vm, uint32_t key, TjValue value);
TjValue tj_rt_make_closure(VM *vm, uint32_t fid, uint32_t env_base,
                           uint32_t env_count);
TjValue tj_rt_callv(VM *vm, TjValue fn, uint32_t arg_base, uint32_t argc);
TjValue tj_rt_callva(VM *vm, TjValue fn, TjValue args_array);
TjValue tj_rt_deopt(VM *vm, uint32_t fid, uint32_t pc_rel,
                    uint32_t frame_base);
TjValue tj_rt_fast_deopt(VM *vm, uint32_t fid, uint32_t pc_rel,
                         TjValue *native_slots, uint32_t nregs,
                         uint32_t root_idx);
TjValue tj_rt_fast_deopt_unboxed(VM *vm, uint32_t fid, uint32_t pc_rel,
                                 int32_t *native_slots, uint32_t nregs,
                                 uint32_t root_idx, uint64_t wrapper_mask,
                                 uint64_t bool_mask);
uint32_t tj_rt_fast_push_root(VM *vm, TjValue wrapper);
uint8_t *tj_vm_feedback(VM *vm, uint32_t fid, bool create);

/* net.c: nonblocking sockets + kqueue/epoll event builtins. */
bool net_builtin_call(VM *vm, uint32_t bid, uint32_t arg_base, uint32_t argc,
                      TjValue *out);
void net_destroy(VM *vm);

/* heap.c */
void heap_init(VM *vm);
void heap_destroy(VM *vm);
void heap_gc(VM *vm);
uint32_t heap_alloc_words(VM *vm, uint32_t words);
TjValue heap_make_string(VM *vm, const uint8_t *bytes, uint32_t len);
TjValue heap_make_i32(VM *vm, int32_t value);
TjValue heap_make_u32(VM *vm, uint32_t value);
TjValue heap_make_i64(VM *vm, int64_t value);
TjValue heap_make_u64(VM *vm, uint64_t value);
TjValue heap_make_f32(VM *vm, float value);
TjValue heap_make_f64(VM *vm, double value);
TjValue heap_make_number_raw(VM *vm, uint32_t kind, uint64_t bits);
TjValue heap_concat_strings(VM *vm, TjValue a, TjValue b);
TjValue heap_make_array_from_stack(VM *vm, uint32_t base, uint32_t count);
TjValue heap_make_object_from_stack(VM *vm, uint32_t pair_base,
                                    uint32_t pairs);
TjValue heap_make_map_from_stack(VM *vm, uint32_t pair_base, uint32_t pairs);
TjValue heap_make_closure_from_stack(VM *vm, uint32_t fid,
                                     uint32_t env_base, uint32_t env_count);
TjValue heap_make_regex(VM *vm, const uint8_t *pattern, uint32_t len,
                        uint32_t flags);
bool heap_regex_view(VM *vm, TjValue value, const uint8_t **pattern,
                     uint32_t *len, uint32_t *flags);
TjValue heap_make_fiber(VM *vm, uint32_t index);
bool heap_fiber_view(VM *vm, TjValue value, uint32_t *index);
TjValue heap_make_typed_array(VM *vm, TjNumKind elem_kind, uint32_t count);
bool heap_typed_array_view(VM *vm, TjValue value, TjNumKind *elem_kind,
                           uint32_t *count, uint8_t **data);
TjValue heap_make_raw_ptr(VM *vm, TjNumKind elem_kind, uintptr_t addr);
TjValue heap_make_raw_slice(VM *vm, TjNumKind elem_kind, uintptr_t addr,
                            uint32_t count);
bool heap_raw_ptr_view(VM *vm, TjValue value, TjNumKind *elem_kind,
                       uintptr_t *addr);
bool heap_raw_slice_view(VM *vm, TjValue value, TjNumKind *elem_kind,
                         uintptr_t *addr, uint32_t *count);
bool heap_is_raw_value(VM *vm, TjValue value);
TjValue heap_make_string_uninit(VM *vm, uint32_t len);
uint32_t heap_object_count(VM *vm);

bool heap_string_view(VM *vm, TjValue value, const uint8_t **bytes,
                      uint32_t *len);
int heap_kind_of(VM *vm, TjValue value);
uint32_t heap_array_len(VM *vm, TjValue value);
TjValue *heap_array_data(VM *vm, TjValue value);
uint32_t heap_object_len(VM *vm, TjValue value);
uint32_t heap_object_key_at(VM *vm, TjValue object, uint32_t index);
TjValue *heap_object_values(VM *vm, TjValue object, uint32_t *count);
bool heap_object_get(VM *vm, TjValue object, uint32_t key, TjValue *out);
bool heap_object_set(VM *vm, TjValue object, uint32_t key, TjValue value);
bool heap_map_view(VM *vm, TjValue value, uint32_t *pairs, TjValue **data);
TjValue heap_make_map(VM *vm, uint32_t capacity_pairs);
bool heap_map_get(VM *vm, TjValue map, TjValue key, TjValue *out);
bool heap_map_set(VM *vm, TjValue map, TjValue key, TjValue value);
bool heap_map_delete(VM *vm, TjValue map, TjValue key);
TjValue heap_make_cstruct(VM *vm, uint32_t sid);
uint32_t *heap_cstruct_data(VM *vm, TjValue value, uint32_t *sid);
bool heap_closure_view(VM *vm, TjValue value, uint32_t *fid,
                       uint32_t *env_count, TjValue **env);

/* json.c: compact JSON parser/serializer, MD5 and file helpers. */
TjValue json_parse_value(VM *vm, TjValue source);
TjValue json_stringify_value(VM *vm, TjValue value);
TjValue json_md5_hex(VM *vm, TjValue value);
TjValue json_read_file(VM *vm, TjValue path);
void json_cache_destroy(VM *vm);

/* jit_arm64.c */
bool tj_jit_compile(VM *vm, uint32_t fid, int32_t osr_bc);
void tj_jit_init_vm(VM *vm);
void tj_jit_free(VM *vm);
void tj_jit_after_fork(VM *vm);

#endif /* TINYJIT_RUNTIME_H */
