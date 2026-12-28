#include "runtime.h"
#include "asm.h"
#include "os.h"
#include "ffi.h"
#include "pthread_rt.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <regex.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

#if defined(__APPLE__)
#include <malloc/malloc.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

#if defined(__APPLE__)
#include <sys/event.h>
#elif defined(__linux__)
#include <sys/epoll.h>
#endif

#define VM_INITIAL_STACK 32u
#define VM_MAX_STACK_SLOTS (UINT32_MAX / sizeof(TjValue))
#define TJ_PI 3.14159265358979323846264338327950288
#define RAW_MMAP_THRESHOLD (256u * 1024u)

typedef struct {
  void *ptr;
  size_t bytes;
} RawMapEntry;

static RawMapEntry *g_raw_maps;
static uint32_t g_raw_map_count;
static uint32_t g_raw_map_cap;
static pthread_mutex_t g_raw_map_mu = PTHREAD_MUTEX_INITIALIZER;

static uint16_t rd_u16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int16_t rd_i16(const uint8_t *p) {
  return (int16_t)rd_u16(p);
}

static const char *func_name(const VM *vm, uint32_t fid) {
  if (fid >= vm->prog->nfuncs) {
    return "?";
  }
  const TjFunc *f = &vm->prog->funcs[fid];
  return (const char *)(vm->prog->names + f->name_off);
}

static uint32_t func_name_len(const VM *vm, uint32_t fid) {
  if (fid >= vm->prog->nfuncs) {
    return 1;
  }
  return vm->prog->funcs[fid].name_len;
}

void vm_fail(VM *vm, const char *fmt, ...) {
  char detail[192];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(detail, sizeof(detail), fmt, ap);
  va_end(ap);

  if (vm->cur_fn < vm->prog->nfuncs) {
    snprintf(vm->error, sizeof(vm->error), "runtime error in '%.*s': %s",
             (int)func_name_len(vm, vm->cur_fn), func_name(vm, vm->cur_fn),
             detail);
  } else {
    snprintf(vm->error, sizeof(vm->error), "runtime error: %s", detail);
  }
  vm->failed = true;
  if (vm->running) {
    longjmp(vm->err_jmp, 1);
  }
  fprintf(stderr, "tinyjit: %s\n", vm->error);
  abort();
}

void vm_throw_value(VM *vm, TjValue value) {
  if (vm->exc_depth == 0 || !vm->exc_handlers) {
    if (vm->current && !vm->current->is_main) {
      vm->current->has_uncaught_value = true;
      vm->current->uncaught_value = value;
    }
    const uint8_t *bytes = NULL;
    uint32_t len = 0;
    if (heap_string_view(vm, value, &bytes, &len)) {
      uint32_t cap = len > 160u ? 160u : len;
      char msg[192];
      snprintf(msg, sizeof(msg), "uncaught throw: %.*s", (int)cap,
               (const char *)bytes);
      vm_fail(vm, "%s", msg);
    }
    vm_fail(vm, "uncaught throw");
  }
  vm->thrown_value = value;
  TjExcHandler *h = &vm->exc_handlers[vm->exc_depth - 1u];
  vm->sp = h->saved_sp;
  vm->depth = h->saved_depth;
  vm->cur_fn = h->saved_cur_fn;
  vm->jit_depth = h->saved_jit_depth;
  longjmp(h->env, 1);
}

void vm_ensure_stack(VM *vm, uint32_t slots) {
  if (slots <= vm->stack_cap) {
    return;
  }
  if (slots > VM_MAX_STACK_SLOTS) {
    vm_fail(vm, "value stack limit exceeded");
  }
  uint64_t nc = vm->stack_cap ? vm->stack_cap : VM_INITIAL_STACK;
  while (nc < slots) {
    uint64_t next = nc + nc / 3u;
    if (next <= nc) {
      next = nc + 1u;
    }
    nc = next;
  }
  if (nc > VM_MAX_STACK_SLOTS) {
    nc = slots;
  }
  uint32_t *ns = realloc(vm->stack, (size_t)nc * sizeof(TjValue));
  if (!ns) {
    vm_fail(vm, "out of memory growing value stack to %" PRIu64 " slots",
            nc);
  }
  if (nc > vm->stack_cap) {
    memset(ns + vm->stack_cap, 0,
           (size_t)(nc - vm->stack_cap) * sizeof(TjValue));
  }
  vm->stack = ns;
  vm->stack_cap = (uint32_t)nc;
}

/* ========================================================================= */
/* Value semantics                                                           */
/* ========================================================================= */

static TjValue bool_value(bool b) {
  return b ? TJ_TRUE : TJ_FALSE;
}

static const char *numeric_kind_name(int kind) {
  switch (kind) {
    case NUM_INT29: return "int";
    case NUM_I8: return "i8";
    case NUM_I16: return "i16";
    case NUM_I32: return "i32";
    case NUM_I64: return "i64";
    case NUM_U8: return "u8";
    case NUM_U16: return "u16";
    case NUM_U32: return "u32";
    case NUM_U64: return "u64";
    case NUM_F32: return "f32";
    case NUM_F64: return "f64";
    default: return "invalid";
  }
}

static int small_kind_from_sub(uint32_t sub) {
  switch (sub) {
    case TJ_SMALL_I8: return NUM_I8;
    case TJ_SMALL_I16: return NUM_I16;
    case TJ_SMALL_U8: return NUM_U8;
    case TJ_SMALL_U16: return NUM_U16;
    default: return NUM_NONE;
  }
}

static int num_kind_from_heap(uint32_t kind) {
  switch (kind) {
    case HJ_I32: return NUM_I32;
    case HJ_U32: return NUM_U32;
    case HJ_I64: return NUM_I64;
    case HJ_U64: return NUM_U64;
    case HJ_F32: return NUM_F32;
    case HJ_F64: return NUM_F64;
    default: return NUM_NONE;
  }
}

static int value_num_kind(VM *vm, TjValue value) {
  switch (tj_tag(value)) {
    case TJ_TAG_INT:
      return NUM_INT29;
    case TJ_TAG_SMALL_INT:
      return small_kind_from_sub(tj_small_subkind(value));
    case TJ_TAG_HEAP:
      return num_kind_from_heap((uint32_t)heap_kind_of(vm, value));
    default:
      return NUM_NONE;
  }
}

static bool num_is_float(int kind) {
  return kind == NUM_F32 || kind == NUM_F64;
}

static bool num_is_unsigned(int kind) {
  return kind == NUM_U8 || kind == NUM_U16 || kind == NUM_U32 ||
         kind == NUM_U64;
}

static int num_rank(int kind) {
  switch (kind) {
    case NUM_I8:
    case NUM_U8: return 1;
    case NUM_I16:
    case NUM_U16: return 2;
    case NUM_INT29: return 3;
    case NUM_I32:
    case NUM_U32: return 4;
    case NUM_I64:
    case NUM_U64: return 5;
    default: return 0;
  }
}

static uint64_t heap_number_bits(VM *vm, TjValue value, bool wide) {
  uint32_t cell = tj_heap_cell(value);
  uint64_t lo = vm->heap[cell + 1u];
  if (!wide) {
    return lo;
  }
  return lo | ((uint64_t)vm->heap[cell + 2u] << 32);
}

static __int128 numeric_get_int(VM *vm, TjValue value, int kind) {
  switch (kind) {
    case NUM_INT29:
      return tj_as_int(value);
    case NUM_I8:
    case NUM_I16:
    case NUM_U8:
    case NUM_U16:
      return tj_small_as_int(value);
    case NUM_I32: {
      uint32_t bits = (uint32_t)heap_number_bits(vm, value, false);
      int32_t v = 0;
      memcpy(&v, &bits, sizeof(v));
      return v;
    }
    case NUM_U32:
      return (uint32_t)heap_number_bits(vm, value, false);
    case NUM_I64: {
      uint64_t bits = heap_number_bits(vm, value, true);
      int64_t v = 0;
      memcpy(&v, &bits, sizeof(v));
      return v;
    }
    case NUM_U64:
      return (__int128)heap_number_bits(vm, value, true);
    default:
      vm_fail(vm, "internal error: value is not an integer");
  }
}

static double numeric_get_double(VM *vm, TjValue value, int kind) {
  if (!num_is_float(kind)) {
    return (double)numeric_get_int(vm, value, kind);
  }
  uint64_t bits = heap_number_bits(vm, value, kind == NUM_F64);
  if (kind == NUM_F32) {
    uint32_t b32 = (uint32_t)bits;
    float f = 0.0f;
    memcpy(&f, &b32, sizeof(f));
    return (double)f;
  }
  double d = 0.0;
  memcpy(&d, &bits, sizeof(d));
  return d;
}

static void numeric_check_range(VM *vm, int kind, __int128 value) {
  __int128 lo = 0;
  __int128 hi = 0;
  switch (kind) {
    case NUM_INT29:
      lo = TJ_INT_MIN;
      hi = TJ_INT_MAX;
      break;
    case NUM_I8: lo = -128; hi = 127; break;
    case NUM_I16: lo = -32768; hi = 32767; break;
    case NUM_I32: lo = -((__int128)1 << 31); hi = ((__int128)1 << 31) - 1; break;
    case NUM_I64: lo = -((__int128)1 << 63); hi = ((__int128)1 << 63) - 1; break;
    case NUM_U8: lo = 0; hi = 255; break;
    case NUM_U16: lo = 0; hi = 65535; break;
    case NUM_U32: lo = 0; hi = ((__int128)1 << 32) - 1; break;
    case NUM_U64: lo = 0; hi = ((__int128)1 << 64) - 1; break;
    default:
      vm_fail(vm, "internal error: invalid integer kind");
  }
  if (value < lo || value > hi) {
    vm_fail(vm, "integer overflow for %s", numeric_kind_name(kind));
  }
}

static TjValue numeric_make_int(VM *vm, int kind, __int128 value) {
  numeric_check_range(vm, kind, value);
  switch (kind) {
    case NUM_INT29:
      return tj_make_int((int32_t)value);
    case NUM_I8:
      return tj_make_small_int(TJ_SMALL_I8, (uint32_t)(int32_t)value);
    case NUM_I16:
      return tj_make_small_int(TJ_SMALL_I16, (uint32_t)(int32_t)value);
    case NUM_U8:
      return tj_make_small_int(TJ_SMALL_U8, (uint32_t)value);
    case NUM_U16:
      return tj_make_small_int(TJ_SMALL_U16, (uint32_t)value);
    case NUM_I32:
      return heap_make_i32(vm, (int32_t)value);
    case NUM_U32:
      return heap_make_u32(vm, (uint32_t)value);
    case NUM_I64:
      return heap_make_i64(vm, (int64_t)value);
    case NUM_U64:
      return heap_make_u64(vm, (uint64_t)value);
    default:
      vm_fail(vm, "internal error: invalid integer result kind");
  }
}

static int promote_int_kind(VM *vm, int ka, int kb) {
  bool ua = num_is_unsigned(ka);
  bool ub = num_is_unsigned(kb);
  int ra = num_rank(ka);
  int rb = num_rank(kb);
  if (ua == ub) {
    return ra >= rb ? ka : kb;
  }
  int unsigned_kind = ua ? ka : kb;
  int signed_kind = ua ? kb : ka;
  int ru = num_rank(unsigned_kind);
  int rs = num_rank(signed_kind);
  if (ru < rs) {
    return signed_kind;
  }
  switch (ru) {
    case 1: return NUM_I16;
    case 2: return NUM_INT29;
    case 4: return NUM_I64;
    default:
      vm_fail(vm,
              "mixed u64 and signed integer requires an explicit conversion");
  }
}

static bool numeric_equal(VM *vm, int ka, int kb, TjValue a, TjValue b) {
  if (num_is_float(ka) || num_is_float(kb)) {
    if (ka == NUM_F64 || kb == NUM_F64) {
      return numeric_get_double(vm, a, ka) == numeric_get_double(vm, b, kb);
    }
    float fa = (float)numeric_get_double(vm, a, ka);
    float fb = (float)numeric_get_double(vm, b, kb);
    return fa == fb;
  }
  return numeric_get_int(vm, a, ka) == numeric_get_int(vm, b, kb);
}

static unsigned __int128 numeric_uint_limit(int kind) {
  switch (kind) {
    case NUM_U8: return 0xFFu;
    case NUM_U16: return 0xFFFFu;
    case NUM_U32: return 0xFFFFFFFFu;
    case NUM_U64: return ((unsigned __int128)1u << 64) - 1u;
    default: return 0;
  }
}

static TjValue numeric_binop(VM *vm, uint32_t op, int ka, int kb,
                             TjValue a, TjValue b) {
  if (num_is_float(ka) || num_is_float(kb)) {
    bool use_f64 = (ka == NUM_F64 || kb == NUM_F64);
    double da = numeric_get_double(vm, a, ka);
    double db = numeric_get_double(vm, b, kb);
    if (!use_f64) {
      float fa = (float)da;
      float fb = (float)db;
      float r = 0.0f;
      switch (op) {
        case OP_ADD: r = fa + fb; break;
        case OP_SUB: r = fa - fb; break;
        case OP_MUL: r = fa * fb; break;
        case OP_DIV: r = fa / fb; break;
        case OP_MOD: r = fmodf(fa, fb); break;
        case OP_LT: return bool_value(fa < fb);
        case OP_LE: return bool_value(fa <= fb);
        case OP_GT: return bool_value(fa > fb);
        case OP_GE: return bool_value(fa >= fb);
        default: vm_fail(vm, "internal error: bad float operator");
      }
      return heap_make_f32(vm, r);
    }
    double r = 0.0;
    switch (op) {
      case OP_ADD: r = da + db; break;
      case OP_SUB: r = da - db; break;
      case OP_MUL: r = da * db; break;
      case OP_DIV: r = da / db; break;
      case OP_MOD: r = fmod(da, db); break;
      case OP_LT: return bool_value(da < db);
      case OP_LE: return bool_value(da <= db);
      case OP_GT: return bool_value(da > db);
      case OP_GE: return bool_value(da >= db);
      default: vm_fail(vm, "internal error: bad float operator");
    }
    return heap_make_f64(vm, r);
  }

  __int128 ia = numeric_get_int(vm, a, ka);
  __int128 ib = numeric_get_int(vm, b, kb);
  switch (op) {
    case OP_LT: return bool_value(ia < ib);
    case OP_LE: return bool_value(ia <= ib);
    case OP_GT: return bool_value(ia > ib);
    case OP_GE: return bool_value(ia >= ib);
    default: break;
  }
  int rk = promote_int_kind(vm, ka, kb);
  if (num_is_unsigned(rk)) {
    unsigned __int128 ua = (unsigned __int128)(uint64_t)ia;
    unsigned __int128 ub = (unsigned __int128)(uint64_t)ib;
    unsigned __int128 r = 0;
    switch (op) {
      case OP_ADD: r = ua + ub; break;
      case OP_SUB:
        if (ua < ub) {
          vm_fail(vm, "unsigned integer underflow for %s",
                  numeric_kind_name(rk));
        }
        r = ua - ub;
        break;
      case OP_MUL: r = ua * ub; break;
      case OP_DIV:
        if (ub == 0) vm_fail(vm, "division by zero");
        r = ua / ub;
        break;
      case OP_MOD:
        if (ub == 0) vm_fail(vm, "modulo by zero");
        r = ua % ub;
        break;
      default: vm_fail(vm, "internal error: bad integer operator");
    }
    if (r > numeric_uint_limit(rk)) {
      vm_fail(vm, "integer overflow for %s", numeric_kind_name(rk));
    }
    return numeric_make_int(vm, rk, (__int128)r);
  }

  __int128 r = 0;
  switch (op) {
    case OP_ADD: r = ia + ib; break;
    case OP_SUB: r = ia - ib; break;
    case OP_MUL: r = ia * ib; break;
    case OP_DIV:
      if (ib == 0) vm_fail(vm, "division by zero");
      r = ia / ib;
      break;
    case OP_MOD:
      if (ib == 0) vm_fail(vm, "modulo by zero");
      r = ia % ib;
      break;
    default: vm_fail(vm, "internal error: bad integer operator");
  }
  return numeric_make_int(vm, rk, r);
}

static TjValue numeric_neg(VM *vm, int kind, TjValue value) {
  if (kind == NUM_F32) {
    return heap_make_f32(vm, -(float)numeric_get_double(vm, value, kind));
  }
  if (kind == NUM_F64) {
    return heap_make_f64(vm, -numeric_get_double(vm, value, kind));
  }
  __int128 v = numeric_get_int(vm, value, kind);
  if (num_is_unsigned(kind)) {
    int target;
    switch (kind) {
      case NUM_U8: target = NUM_I16; break;
      case NUM_U16: target = NUM_INT29; break;
      case NUM_U32: target = NUM_I64; break;
      default:
        vm_fail(vm, "cannot negate u64 without an explicit conversion");
    }
    return numeric_make_int(vm, target, -v);
  }
  return numeric_make_int(vm, kind, -v);
}

static TjValue numeric_convert(VM *vm, int target, TjValue value) {
  int source = value_num_kind(vm, value);
  if (source == NUM_NONE) {
    vm_fail(vm, "%s() expects a number", numeric_kind_name(target));
  }
  if (source == target) {
    return value;
  }
  if (num_is_float(target)) {
    double d = numeric_get_double(vm, value, source);
    if (target == NUM_F32) {
      return heap_make_f32(vm, (float)d);
    }
    return heap_make_f64(vm, d);
  }
  if (num_is_float(source)) {
    double d = numeric_get_double(vm, value, source);
    if (isnan(d) || isinf(d)) {
      vm_fail(vm, "cannot convert non-finite float to %s",
              numeric_kind_name(target));
    }
    double t = trunc(d);
    long double minv = 0;
    long double max_exclusive = 0;
    switch (target) {
      case NUM_INT29:
        minv = (long double)TJ_INT_MIN;
        max_exclusive = (long double)TJ_INT_MAX + 1.0L;
        break;
      case NUM_I8: minv = -128.0L; max_exclusive = 128.0L; break;
      case NUM_I16: minv = -32768.0L; max_exclusive = 32768.0L; break;
      case NUM_I32:
        minv = -2147483648.0L;
        max_exclusive = 2147483648.0L;
        break;
      case NUM_I64:
        minv = -9223372036854775808.0L;
        max_exclusive = 9223372036854775808.0L;
        break;
      case NUM_U8: minv = 0; max_exclusive = 256.0L; break;
      case NUM_U16: minv = 0; max_exclusive = 65536.0L; break;
      case NUM_U32: minv = 0; max_exclusive = 4294967296.0L; break;
      case NUM_U64: minv = 0; max_exclusive = 18446744073709551616.0L; break;
      default: vm_fail(vm, "internal error: bad conversion target");
    }
    if ((long double)t < minv || (long double)t >= max_exclusive) {
      vm_fail(vm, "float value is out of range for %s",
              numeric_kind_name(target));
    }
    __int128 iv;
    if (target == NUM_U64) {
      iv = (__int128)(uint64_t)t;
    } else {
      iv = (__int128)(int64_t)t;
    }
    return numeric_make_int(vm, target, iv);
  }
  __int128 iv = numeric_get_int(vm, value, source);
  return numeric_make_int(vm, target, iv);
}

int32_t vm_to_i32(VM *vm, TjValue value, const char *what) {
  int kind = value_num_kind(vm, value);
  if (kind == NUM_NONE || num_is_float(kind)) {
    vm_fail(vm, "%s expects an integer", what);
  }
  __int128 v = numeric_get_int(vm, value, kind);
  if (v < INT32_MIN || v > INT32_MAX) {
    vm_fail(vm, "%s integer is out of range", what);
  }
  return (int32_t)v;
}

/* ------------------------------------------------------------------------- */
/* Typed arrays                                                              */
/* ------------------------------------------------------------------------- */

static bool typed_kind_is_float(TjNumKind kind) {
  return kind == NUM_F32 || kind == NUM_F64;
}

static uint64_t typed_load_le(const uint8_t *p, uint32_t nbytes) {
  uint64_t v = 0;
  for (uint32_t i = 0; i < nbytes; i++) {
    v |= (uint64_t)p[i] << (8u * i);
  }
  return v;
}

static void typed_store_le(uint8_t *p, uint32_t nbytes, uint64_t v) {
  for (uint32_t i = 0; i < nbytes; i++) {
    p[i] = (uint8_t)(v >> (8u * i));
  }
}

static __int128 typed_double_to_int(VM *vm, double d, TjNumKind target) {
  if (isnan(d) || isinf(d)) {
    vm_fail(vm, "cannot convert non-finite float to %s",
            numeric_kind_name(target));
  }
  double t = trunc(d);
  long double minv = 0;
  long double max_exclusive = 0;
  switch (target) {
    case NUM_INT29:
      minv = (long double)TJ_INT_MIN;
      max_exclusive = (long double)TJ_INT_MAX + 1.0L;
      break;
    case NUM_I8: minv = -128.0L; max_exclusive = 128.0L; break;
    case NUM_I16: minv = -32768.0L; max_exclusive = 32768.0L; break;
    case NUM_I32:
      minv = -2147483648.0L;
      max_exclusive = 2147483648.0L;
      break;
    case NUM_I64:
      minv = -9223372036854775808.0L;
      max_exclusive = 9223372036854775808.0L;
      break;
    case NUM_U8: minv = 0; max_exclusive = 256.0L; break;
    case NUM_U16: minv = 0; max_exclusive = 65536.0L; break;
    case NUM_U32: minv = 0; max_exclusive = 4294967296.0L; break;
    case NUM_U64: minv = 0; max_exclusive = 18446744073709551616.0L; break;
    default: vm_fail(vm, "internal error: bad typed integer target");
  }
  if ((long double)t < minv || (long double)t >= max_exclusive) {
    vm_fail(vm, "float value is out of range for %s",
            numeric_kind_name(target));
  }
  if (target == NUM_U64) {
    return (__int128)(uint64_t)t;
  }
  return (__int128)(int64_t)t;
}

static __int128 typed_value_to_int(VM *vm, TjValue value, TjNumKind target,
                                   const char *what) {
  int source = value_num_kind(vm, value);
  if (source == NUM_NONE) {
    vm_fail(vm, "%s expects a number", what);
  }
  if (num_is_float(source)) {
    return typed_double_to_int(
        vm, numeric_get_double(vm, value, source), target);
  }
  __int128 iv = numeric_get_int(vm, value, source);
  numeric_check_range(vm, (int)target, iv);
  return iv;
}

static __int128 typed_data_read_int(const uint8_t *data, uint32_t index,
                                    TjNumKind kind) {
  uint32_t es = hj_typed_elem_size((uint32_t)kind);
  uint64_t bits = typed_load_le(data + (size_t)index * es, es);
  switch (kind) {
    case NUM_I8: return (__int128)(int8_t)(uint8_t)bits;
    case NUM_I16: return (__int128)(int16_t)(uint16_t)bits;
    case NUM_INT29:
    case NUM_I32: return (__int128)(int32_t)(uint32_t)bits;
    case NUM_I64: return (__int128)(int64_t)bits;
    case NUM_U8:
    case NUM_U16:
    case NUM_U32:
    case NUM_U64: return (__int128)bits;
    default: return 0;
  }
}

static double typed_data_read_double(const uint8_t *data, uint32_t index,
                                     TjNumKind kind) {
  uint32_t es = hj_typed_elem_size((uint32_t)kind);
  const uint8_t *p = data + (size_t)index * es;
  if (kind == NUM_F32) {
    uint32_t bits = (uint32_t)typed_load_le(p, 4u);
    float f = 0.0f;
    memcpy(&f, &bits, sizeof(f));
    return (double)f;
  }
  if (kind == NUM_F64) {
    uint64_t bits = typed_load_le(p, 8u);
    double d = 0.0;
    memcpy(&d, &bits, sizeof(d));
    return d;
  }
  return (double)typed_data_read_int(data, index, kind);
}

static void typed_data_write_double(uint8_t *data, uint32_t index,
                                    TjNumKind kind, double d) {
  uint32_t es = hj_typed_elem_size((uint32_t)kind);
  uint8_t *p = data + (size_t)index * es;
  if (kind == NUM_F32) {
    float f = (float)d;
    uint32_t bits = 0;
    memcpy(&bits, &f, sizeof(bits));
    typed_store_le(p, 4u, bits);
  } else if (kind == NUM_F64) {
    uint64_t bits = 0;
    memcpy(&bits, &d, sizeof(bits));
    typed_store_le(p, 8u, bits);
  }
}

static void typed_data_write_int_value(VM *vm, uint8_t *data, uint32_t index,
                                       TjNumKind kind, __int128 iv) {
  if (typed_kind_is_float(kind)) {
    typed_data_write_double(data, index, kind, (double)iv);
    return;
  }
  numeric_check_range(vm, (int)kind, iv);
  uint32_t es = hj_typed_elem_size((uint32_t)kind);
  typed_store_le(data + (size_t)index * es, es, (uint64_t)iv);
}

static void typed_data_copy_element(VM *vm, uint8_t *dst, TjNumKind dst_kind,
                                    uint32_t dst_idx, const uint8_t *src,
                                    TjNumKind src_kind, uint32_t src_idx) {
  if (typed_kind_is_float(dst_kind)) {
    double d = typed_data_read_double(src, src_idx, src_kind);
    typed_data_write_double(dst, dst_idx, dst_kind, d);
    return;
  }
  __int128 iv;
  if (typed_kind_is_float(src_kind)) {
    iv = typed_double_to_int(
        vm, typed_data_read_double(src, src_idx, src_kind), dst_kind);
  } else {
    iv = typed_data_read_int(src, src_idx, src_kind);
    numeric_check_range(vm, (int)dst_kind, iv);
  }
  uint32_t es = hj_typed_elem_size((uint32_t)dst_kind);
  typed_store_le(dst + (size_t)dst_idx * es, es, (uint64_t)iv);
}

static void typed_data_write_value(VM *vm, uint8_t *data, uint32_t index,
                                   TjNumKind kind, TjValue value,
                                   const char *what) {
  int source = value_num_kind(vm, value);
  if (source == NUM_NONE) {
    vm_fail(vm, "%s expects a number", what);
  }
  if (typed_kind_is_float(kind)) {
    double d = num_is_float(source)
                   ? numeric_get_double(vm, value, source)
                   : (double)numeric_get_int(vm, value, source);
    typed_data_write_double(data, index, kind, d);
  } else {
    __int128 iv = typed_value_to_int(vm, value, kind, what);
    uint32_t es = hj_typed_elem_size((uint32_t)kind);
    typed_store_le(data + (size_t)index * es, es, (uint64_t)iv);
  }
}

static TjValue typed_data_make_value(VM *vm, TjNumKind kind,
                                     const uint8_t *data, uint32_t index) {
  uint32_t es = hj_typed_elem_size((uint32_t)kind);
  const uint8_t *p = data + (size_t)index * es;
  switch (kind) {
    case NUM_INT29:
      return tj_make_int((int32_t)typed_data_read_int(data, index, kind));
    case NUM_I8:
      return tj_make_small_int(TJ_SMALL_I8,
                               (uint32_t)(int32_t)typed_data_read_int(
                                   data, index, kind));
    case NUM_I16:
      return tj_make_small_int(TJ_SMALL_I16,
                               (uint32_t)(int32_t)typed_data_read_int(
                                   data, index, kind));
    case NUM_U8:
      return tj_make_small_int(TJ_SMALL_U8,
                               (uint32_t)typed_data_read_int(data, index, kind));
    case NUM_U16:
      return tj_make_small_int(TJ_SMALL_U16,
                               (uint32_t)typed_data_read_int(data, index, kind));
    case NUM_I32:
      return heap_make_i32(
          vm, (int32_t)typed_data_read_int(data, index, kind));
    case NUM_U32:
      return heap_make_u32(
          vm, (uint32_t)typed_data_read_int(data, index, kind));
    case NUM_I64:
      return heap_make_i64(
          vm, (int64_t)typed_data_read_int(data, index, kind));
    case NUM_U64:
      return heap_make_u64(
          vm, (uint64_t)typed_data_read_int(data, index, kind));
    case NUM_F32: {
      uint32_t bits = (uint32_t)typed_load_le(p, 4u);
      float f = 0.0f;
      memcpy(&f, &bits, sizeof(f));
      return heap_make_f32(vm, f);
    }
    case NUM_F64: {
      uint64_t bits = typed_load_le(p, 8u);
      double d = 0.0;
      memcpy(&d, &bits, sizeof(d));
      return heap_make_f64(vm, d);
    }
    default:
      vm_fail(vm, "internal error: invalid typed array element kind");
  }
}

static uint8_t *raw_mem_elem_ptr(VM *vm, TjValue raw, TjValue idx,
                                 TjNumKind *kind_out) {
  TjNumKind rk = NUM_NONE;
  uintptr_t addr = 0;
  uint32_t len = 0;
  bool is_slice = false;
  if (heap_raw_slice_view(vm, raw, &rk, &addr, &len)) {
    is_slice = true;
  } else if (!heap_raw_ptr_view(vm, raw, &rk, &addr)) {
    vm_fail(vm, "expected a raw_ptr or raw_slice");
  }
  int ik = value_num_kind(vm, idx);
  if (ik == NUM_NONE || num_is_float(ik)) {
    vm_fail(vm, "raw memory index must be an integer");
  }
  __int128 iv = numeric_get_int(vm, idx, ik);
  if (is_slice) {
    if (iv < 0 || iv >= (__int128)len) {
      vm_fail(vm, "raw_slice index out of bounds (length %u)", len);
    }
  } else if (iv < (__int128)INT64_MIN || iv > (__int128)INT64_MAX) {
    vm_fail(vm, "raw_ptr index is out of range");
  }
  if (addr == 0) {
    vm_fail(vm, "null pointer dereference");
  }
  uint32_t es = hj_typed_elem_size((uint32_t)rk);
  if (es == 0) {
    vm_fail(vm, "raw memory has an invalid element kind");
  }
  __int128 p = (__int128)addr + iv * (__int128)es;
  if (p < 0 || p > (__int128)UINTPTR_MAX) {
    vm_fail(vm, "raw pointer arithmetic overflow");
  }
  if (kind_out) {
    *kind_out = rk;
  }
  return (uint8_t *)(uintptr_t)p;
}

static __int128 raw_integer_arg(VM *vm, TjValue value, const char *what) {
  int kind = value_num_kind(vm, value);
  if (kind == NUM_NONE || num_is_float(kind)) {
    vm_fail(vm, "%s must be an integer", what);
  }
  return numeric_get_int(vm, value, kind);
}

static TjValue raw_ptr_add(VM *vm, TjValue raw, TjValue offset,
                           bool subtract) {
  TjNumKind rk = NUM_NONE;
  uintptr_t addr = 0;
  if (!heap_raw_ptr_view(vm, raw, &rk, &addr)) {
    vm_fail(vm, "pointer arithmetic expects a raw_ptr");
  }
  __int128 delta = raw_integer_arg(vm, offset, "pointer offset");
  if (subtract) {
    delta = -delta;
  }
  if (addr == 0 && delta != 0) {
    vm_fail(vm, "null pointer arithmetic");
  }
  uint32_t es = hj_typed_elem_size((uint32_t)rk);
  if (es == 0) {
    vm_fail(vm, "raw pointer has an invalid element kind");
  }
  __int128 p = (__int128)addr + delta * (__int128)es;
  if (p < 0 || p > (__int128)UINTPTR_MAX) {
    vm_fail(vm, "raw pointer arithmetic overflow");
  }
  return heap_make_raw_ptr(vm, rk, (uintptr_t)p);
}

static const char *typed_array_type_name(TjNumKind kind) {
  switch (kind) {
    case NUM_INT29: return "int_array";
    case NUM_I8: return "i8_array";
    case NUM_I16: return "i16_array";
    case NUM_I32: return "i32_array";
    case NUM_I64: return "i64_array";
    case NUM_U8: return "u8_array";
    case NUM_U16: return "u16_array";
    case NUM_U32: return "u32_array";
    case NUM_U64: return "u64_array";
    case NUM_F32: return "f32_array";
    case NUM_F64: return "f64_array";
    default: return "typed_array";
  }
}

static bool numeric_format(VM *vm, TjValue value, char *buf, size_t cap) {
  int kind = value_num_kind(vm, value);
  if (kind == NUM_NONE) {
    return false;
  }
  if (kind == NUM_F32) {
    float f = (float)numeric_get_double(vm, value, kind);
    for (int prec = 1; prec <= 9; prec++) {
      snprintf(buf, cap, "%.*g", prec, (double)f);
      char *end = NULL;
      float parsed = strtof(buf, &end);
      uint32_t a = 0;
      uint32_t b = 0;
      memcpy(&a, &f, sizeof(a));
      memcpy(&b, &parsed, sizeof(b));
      if (end && *end == '\0' && a == b) {
        return true;
      }
    }
    snprintf(buf, cap, "%.9g", (double)f);
    return true;
  }
  if (kind == NUM_F64) {
    double d = numeric_get_double(vm, value, kind);
    for (int prec = 1; prec <= 17; prec++) {
      snprintf(buf, cap, "%.*g", prec, d);
      char *end = NULL;
      double parsed = strtod(buf, &end);
      uint64_t a = 0;
      uint64_t b = 0;
      memcpy(&a, &d, sizeof(a));
      memcpy(&b, &parsed, sizeof(b));
      if (end && *end == '\0' && a == b) {
        return true;
      }
    }
    snprintf(buf, cap, "%.17g", d);
    return true;
  }
  __int128 iv = numeric_get_int(vm, value, kind);
  if (num_is_unsigned(kind)) {
    snprintf(buf, cap, "%" PRIu64, (uint64_t)iv);
  } else {
    snprintf(buf, cap, "%" PRId64, (int64_t)iv);
  }
  return true;
}

bool vm_numeric_format(VM *vm, TjValue value, char *buf, size_t cap) {
  return numeric_format(vm, value, buf, cap);
}

static bool value_equal(VM *vm, TjValue a, TjValue b) {
  if (tj_is_int(a) && tj_is_int(b)) {
    return a == b;
  }
  int ka = value_num_kind(vm, a);
  int kb = value_num_kind(vm, b);
  if (ka != NUM_NONE || kb != NUM_NONE) {
    return ka != NUM_NONE && kb != NUM_NONE && numeric_equal(vm, ka, kb, a, b);
  }
  if (a == b) return true;
  if (!tj_is_heap(a) || !tj_is_heap(b)) {
    return false;
  }
  {
    TjNumKind aka = NUM_NONE;
    TjNumKind bka = NUM_NONE;
    uintptr_t aa = 0;
    uintptr_t ba = 0;
    bool ap = heap_raw_ptr_view(vm, a, &aka, &aa);
    bool bp = heap_raw_ptr_view(vm, b, &bka, &ba);
    if (ap || bp) {
      return ap && bp && aka == bka && aa == ba;
    }
    uint32_t alen = 0;
    uint32_t blen = 0;
    bool as = heap_raw_slice_view(vm, a, &aka, &aa, &alen);
    bool bs = heap_raw_slice_view(vm, b, &bka, &ba, &blen);
    if (as || bs) {
      return as && bs && aka == bka && aa == ba && alen == blen;
    }
  }
  if (heap_kind_of(vm, a) != HJ_STRING ||
      heap_kind_of(vm, b) != HJ_STRING) {
    return false;
  }
  const uint8_t *sa = NULL;
  const uint8_t *sb = NULL;
  uint32_t la = 0;
  uint32_t lb = 0;
  heap_string_view(vm, a, &sa, &la);
  heap_string_view(vm, b, &sb, &lb);
  return la == lb && (la == 0 || memcmp(sa, sb, la) == 0);
}

static TjValue value_binop(VM *vm, uint32_t op, TjValue a, TjValue b) {
  if (op == OP_EQ) {
    return bool_value(value_equal(vm, a, b));
  }
  if (op == OP_NE) {
    return bool_value(!value_equal(vm, a, b));
  }
  if (tj_is_int(a) && tj_is_int(b)) {
    int32_t ia = tj_as_int(a);
    int32_t ib = tj_as_int(b);
    switch (op) {
      case OP_LT: return bool_value(ia < ib);
      case OP_LE: return bool_value(ia <= ib);
      case OP_GT: return bool_value(ia > ib);
      case OP_GE: return bool_value(ia >= ib);
      default: break;
    }
    int64_t r = 0;
    switch (op) {
      case OP_ADD: r = (int64_t)ia + ib; break;
      case OP_SUB: r = (int64_t)ia - ib; break;
      case OP_MUL: r = (int64_t)ia * ib; break;
      case OP_DIV:
        if (ib == 0) vm_fail(vm, "division by zero");
        r = (int64_t)ia / ib;
        break;
      case OP_MOD:
        if (ib == 0) vm_fail(vm, "modulo by zero");
        r = (int64_t)ia % ib;
        break;
      default: vm_fail(vm, "internal error: bad integer operator");
    }
    if (r < TJ_INT_MIN || r > TJ_INT_MAX) {
      vm_fail(vm, "integer overflow for int");
    }
    return tj_make_int((int32_t)r);
  }
  int ka = value_num_kind(vm, a);
  int kb = value_num_kind(vm, b);
  if (ka != NUM_NONE && kb != NUM_NONE) {
    return numeric_binop(vm, op, ka, kb, a, b);
  }
  if (op == OP_ADD) {
    if (heap_raw_ptr_view(vm, a, NULL, NULL)) {
      return raw_ptr_add(vm, a, b, false);
    }
    if (heap_raw_ptr_view(vm, b, NULL, NULL)) {
      return raw_ptr_add(vm, b, a, false);
    }
  }
  if (op == OP_SUB && heap_raw_ptr_view(vm, a, NULL, NULL)) {
    return raw_ptr_add(vm, a, b, true);
  }
  if (op == OP_ADD) {
    if (heap_kind_of(vm, a) == HJ_STRING &&
        heap_kind_of(vm, b) == HJ_STRING) {
      return heap_concat_strings(vm, a, b);
    }
    vm_fail(vm, "operator '+' expects two numbers or two strings");
  }
  vm_fail(vm, "operator expects two numbers");
}

TjValue tj_rt_binop(VM *vm, uint32_t op, TjValue a, TjValue b) {
  return value_binop(vm, op, a, b);
}

TjValue tj_rt_neg(VM *vm, TjValue a) {
  if (tj_is_int(a)) {
    int32_t v = tj_as_int(a);
    if (v == TJ_INT_MIN) {
      vm_fail(vm, "integer overflow for int");
    }
    return tj_make_int(-v);
  }
  int kind = value_num_kind(vm, a);
  if (kind == NUM_NONE) {
    vm_fail(vm, "unary '-' expects a number");
  }
  return numeric_neg(vm, kind, a);
}

TjValue tj_rt_not(TjValue a) {
  return bool_value(tj_is_falsey(a));
}

/* ========================================================================= */
/* Indexing, properties and constructors                                     */
/* ========================================================================= */

static uint32_t array_index(VM *vm, TjValue idx, uint32_t len) {
  int kind = value_num_kind(vm, idx);
  if (kind == NUM_NONE || num_is_float(kind)) {
    vm_fail(vm, "array index must be an integer");
  }
  __int128 v = numeric_get_int(vm, idx, kind);
  if (v < 0 || v >= (__int128)len) {
    if (v >= INT32_MIN && v <= INT32_MAX) {
      vm_fail(vm, "array index %d out of bounds (length %u)", (int32_t)v,
              len);
    }
    vm_fail(vm, "array index out of bounds (length %u)", len);
  }
  return (uint32_t)v;
}

static uint32_t array_index_fast(VM *vm, TjValue idx, uint32_t len) {
  if (tj_is_int(idx)) {
    int32_t v = tj_as_int(idx);
    if (v < 0 || (uint32_t)v >= len) {
      vm_fail(vm, "array index %d out of bounds (length %u)", v, len);
    }
    return (uint32_t)v;
  }
  return array_index(vm, idx, len);
}

TjValue tj_rt_getidx(VM *vm, TjValue arr, TjValue idx) {
  int akind = heap_kind_of(vm, arr);
  if (akind == HJ_MAP) {
    TjValue out = TJ_NIL;
    (void)heap_map_get(vm, arr, idx, &out);
    return out;
  }
  if (akind == HJ_OBJECT && tj_is_heap(idx) &&
      heap_kind_of(vm, idx) == HJ_STRING) {
    const uint8_t *kb = NULL;
    uint32_t klen = 0;
    heap_string_view(vm, idx, &kb, &klen);
    for (uint32_t i = 0; i < vm->prog->nkeys; i++) {
      TjKey *k = &vm->prog->keys[i];
      if (k->len == klen &&
          (klen == 0 || memcmp(vm->prog->names + k->off, kb, klen) == 0)) {
        TjValue out = TJ_NIL;
        if (heap_object_get(vm, arr, i, &out)) {
          return out;
        }
        return TJ_NIL;
      }
    }
    return TJ_NIL;
  }
  if (heap_kind_of(vm, arr) == HJ_TYPED_ARRAY) {
    if (heap_is_raw_value(vm, arr)) {
      TjNumKind rk = NUM_NONE;
      uint8_t *p = raw_mem_elem_ptr(vm, arr, idx, &rk);
      return typed_data_make_value(vm, rk, p, 0u);
    }
    TjNumKind kind;
    uint32_t len = 0;
    uint8_t *data = NULL;
    heap_typed_array_view(vm, arr, &kind, &len, &data);
    uint32_t i = array_index_fast(vm, idx, len);
    if (kind == NUM_U8) {
      return tj_make_small_int(TJ_SMALL_U8, data[i]);
    }
    if (kind == NUM_I8) {
      return tj_make_small_int(
          TJ_SMALL_I8, (uint32_t)(int32_t)(int8_t)data[i]);
    }
    if (kind == NUM_I16) {
      int16_t v = (int16_t)(uint16_t)typed_load_le(data + (size_t)i * 2u, 2u);
      return tj_make_small_int(TJ_SMALL_I16, (uint32_t)(int32_t)v);
    }
    if (kind == NUM_U16) {
      return tj_make_small_int(
          TJ_SMALL_U16,
          (uint32_t)typed_load_le(data + (size_t)i * 2u, 2u));
    }
    return typed_data_make_value(vm, kind, data, i);
  }
  uint32_t len = heap_array_len(vm, arr);
  uint32_t i = array_index(vm, idx, len);
  return heap_array_data(vm, arr)[i];
}

TjValue tj_rt_setidx(VM *vm, TjValue arr, TjValue idx, TjValue val) {
  int akind = heap_kind_of(vm, arr);
  if (akind == HJ_MAP) {
    heap_map_set(vm, arr, idx, val);
    return val;
  }
  if (akind == HJ_OBJECT && tj_is_heap(idx) &&
      heap_kind_of(vm, idx) == HJ_STRING) {
    const uint8_t *kb = NULL;
    uint32_t klen = 0;
    heap_string_view(vm, idx, &kb, &klen);
    for (uint32_t i = 0; i < vm->prog->nkeys; i++) {
      TjKey *k = &vm->prog->keys[i];
      if (k->len == klen &&
          (klen == 0 || memcmp(vm->prog->names + k->off, kb, klen) == 0)) {
        if (heap_object_set(vm, arr, i, val)) {
          return val;
        }
        vm_fail(vm, "object has no property '%.*s'", (int)klen,
                (const char *)kb);
      }
    }
    vm_fail(vm, "object has no property '%.*s'", (int)klen,
            (const char *)kb);
  }
  if (heap_kind_of(vm, arr) == HJ_TYPED_ARRAY) {
    if (heap_is_raw_value(vm, arr)) {
      TjNumKind rk = NUM_NONE;
      uint8_t *p = raw_mem_elem_ptr(vm, arr, idx, &rk);
      typed_data_write_value(vm, p, 0u, rk, val,
                             "raw memory assignment");
      return val;
    }
    TjNumKind kind;
    uint32_t len = 0;
    uint8_t *data = NULL;
    heap_typed_array_view(vm, arr, &kind, &len, &data);
    uint32_t i = array_index_fast(vm, idx, len);
    if (tj_is_int(val)) {
      int32_t v = tj_as_int(val);
      uint32_t es = hj_typed_elem_size((uint32_t)kind);
      switch (kind) {
        case NUM_U8:
          if (v < 0 || v > 255) vm_fail(vm, "integer overflow for u8");
          data[i] = (uint8_t)v;
          return val;
        case NUM_I8:
          if (v < -128 || v > 127) vm_fail(vm, "integer overflow for i8");
          data[i] = (uint8_t)(int8_t)v;
          return val;
        case NUM_U16:
          if (v < 0 || v > 65535) vm_fail(vm, "integer overflow for u16");
          typed_store_le(data + (size_t)i * es, es, (uint64_t)v);
          return val;
        case NUM_I16:
          if (v < -32768 || v > 32767) vm_fail(vm, "integer overflow for i16");
          typed_store_le(data + (size_t)i * es, es, (uint64_t)(int64_t)v);
          return val;
        case NUM_U32:
          if (v < 0) vm_fail(vm, "integer overflow for u32");
          typed_store_le(data + (size_t)i * es, es, (uint64_t)v);
          return val;
        case NUM_U64:
          if (v < 0) vm_fail(vm, "integer overflow for u64");
          typed_store_le(data + (size_t)i * es, es, (uint64_t)v);
          return val;
        case NUM_INT29:
        case NUM_I32:
          typed_store_le(data + (size_t)i * es, es, (uint64_t)(int64_t)v);
          return val;
        case NUM_I64:
          typed_store_le(data + (size_t)i * es, es, (uint64_t)(int64_t)v);
          return val;
        case NUM_F32:
          typed_data_write_double(data, i, NUM_F32, (double)v);
          return val;
        case NUM_F64:
          typed_data_write_double(data, i, NUM_F64, (double)v);
          return val;
        default:
          break;
      }
    }
    typed_data_write_value(vm, data, i, kind, val, "typed array assignment");
    return val;
  }
  uint32_t len = heap_array_len(vm, arr);
  uint32_t i = array_index(vm, idx, len);
  heap_array_data(vm, arr)[i] = val;
  return val;
}

TjValue tj_rt_raw_fused_getidx(VM *vm, uint32_t op, TjValue a, TjValue b,
                               TjValue idx) {
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + 3u);
  vm->stack[save] = a;
  vm->stack[save + 1u] = b;
  vm->stack[save + 2u] = idx;
  vm->sp = save + 3u;
  TjValue ptr = value_binop(vm, op, vm->stack[save],
                            vm->stack[save + 1u]);
  vm->stack[save] = ptr;
  TjValue out =
      tj_rt_getidx(vm, vm->stack[save], vm->stack[save + 2u]);
  vm->sp = save;
  return out;
}

TjValue tj_rt_raw_fused_setidx(VM *vm, uint32_t op, TjValue a, TjValue b,
                               TjValue idx, TjValue val) {
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + 4u);
  vm->stack[save] = a;
  vm->stack[save + 1u] = b;
  vm->stack[save + 2u] = idx;
  vm->stack[save + 3u] = val;
  vm->sp = save + 4u;
  TjValue ptr = value_binop(vm, op, vm->stack[save],
                            vm->stack[save + 1u]);
  vm->stack[save] = ptr;
  (void)tj_rt_setidx(vm, vm->stack[save], vm->stack[save + 2u],
                     vm->stack[save + 3u]);
  TjValue out = vm->stack[save + 3u];
  vm->sp = save;
  return out;
}

TjValue tj_rt_raw_scratch_getidx(VM *vm, uint64_t addr, uint32_t kind,
                                 TjValue idx, TjValue off) {
  int32_t offv = tj_as_int(off);
  uint32_t es = hj_typed_elem_size(kind);
  uint64_t base = addr + (uint64_t)((int64_t)offv * (int64_t)es);
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + 2u);
  vm->stack[save + 1u] = idx;
  vm->sp = save + 2u;
  TjValue ptr = heap_make_raw_ptr(vm, (TjNumKind)kind, (uintptr_t)base);
  vm->stack[save] = ptr;
  TjValue out =
      tj_rt_getidx(vm, vm->stack[save], vm->stack[save + 1u]);
  vm->sp = save;
  return out;
}

TjValue tj_rt_raw_scratch_setidx(VM *vm, uint64_t addr, uint32_t kind,
                                 TjValue idx, TjValue val, TjValue off) {
  int32_t offv = tj_as_int(off);
  uint32_t es = hj_typed_elem_size(kind);
  uint64_t base = addr + (uint64_t)((int64_t)offv * (int64_t)es);
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + 3u);
  vm->stack[save + 1u] = idx;
  vm->stack[save + 2u] = val;
  vm->sp = save + 3u;
  TjValue ptr = heap_make_raw_ptr(vm, (TjNumKind)kind, (uintptr_t)base);
  vm->stack[save] = ptr;
  (void)tj_rt_setidx(vm, vm->stack[save], vm->stack[save + 1u],
                     vm->stack[save + 2u]);
  TjValue out = vm->stack[save + 2u];
  vm->sp = save;
  return out;
}

TjValue tj_rt_getprop(VM *vm, TjValue obj, uint32_t key) {
  if (key >= vm->prog->nkeys) {
    vm_fail(vm, "internal error: invalid property id %u", key);
  }
  TjKey *k = &vm->prog->keys[key];
  if (heap_kind_of(vm, obj) == HJ_CSTRUCT) {
    TjValue out = TJ_NIL;
    if (ffi_cstruct_get(vm, obj, key, &out)) {
      return out;
    }
    vm_fail(vm, "C struct has no property '%.*s'", (int)k->len,
            (const char *)(vm->prog->names + k->off));
  }
  if (heap_kind_of(vm, obj) == HJ_MAP) {
    uint32_t pairs = 0;
    TjValue *data = NULL;
    heap_map_view(vm, obj, &pairs, &data);
    const uint8_t *name = (const uint8_t *)(vm->prog->names + k->off);
    for (uint32_t i = 0; i < pairs; i++) {
      const uint8_t *kb = NULL;
      uint32_t klen = 0;
      if (heap_string_view(vm, data[i * 2u], &kb, &klen) &&
          klen == k->len && (klen == 0 || memcmp(kb, name, klen) == 0)) {
        return data[i * 2u + 1u];
      }
    }
    vm_fail(vm, "object has no property '%.*s'", (int)k->len,
            (const char *)(vm->prog->names + k->off));
  }
  TjValue out = TJ_NIL;
  if (!heap_object_get(vm, obj, key, &out)) {
    vm_fail(vm, "object has no property '%.*s'", (int)k->len,
            (const char *)(vm->prog->names + k->off));
  }
  return out;
}

TjValue tj_rt_setprop(VM *vm, TjValue obj, TjValue val, uint32_t key) {
  if (key >= vm->prog->nkeys) {
    vm_fail(vm, "internal error: invalid property id %u", key);
  }
  TjKey *k = &vm->prog->keys[key];
  if (heap_kind_of(vm, obj) == HJ_CSTRUCT) {
    if (ffi_cstruct_set(vm, obj, key, val)) {
      return val;
    }
    vm_fail(vm, "C struct has no property '%.*s'", (int)k->len,
            (const char *)(vm->prog->names + k->off));
  }
  if (heap_kind_of(vm, obj) == HJ_MAP) {
    const uint8_t *name = (const uint8_t *)(vm->prog->names + k->off);
    uint32_t save = vm->sp;
    vm_ensure_stack(vm, save + 3u);
    vm->stack[save] = obj;
    vm->stack[save + 1u] = val;
    vm->stack[save + 2u] = TJ_NIL;
    vm->sp = save + 3u;
    TjValue keyv = heap_make_string(vm, name, k->len);
    vm->stack[save + 2u] = keyv;
    heap_map_set(vm, vm->stack[save], vm->stack[save + 2u],
                 vm->stack[save + 1u]);
    TjValue result = vm->stack[save + 1u];
    vm->sp = save;
    return result;
  }
  if (!heap_object_set(vm, obj, key, val)) {
    vm_fail(vm, "object has no property '%.*s'", (int)k->len,
            (const char *)(vm->prog->names + k->off));
  }
  return val;
}

TjValue tj_rt_make_array(VM *vm, uint32_t base, uint32_t count) {
  return heap_make_array_from_stack(vm, base, count);
}

TjValue tj_rt_make_object(VM *vm, uint32_t pair_base, uint32_t pairs) {
  return heap_make_object_from_stack(vm, pair_base, pairs);
}

TjValue tj_rt_make_closure(VM *vm, uint32_t fid, uint32_t env_base,
                           uint32_t env_count) {
  return heap_make_closure_from_stack(vm, fid, env_base, env_count);
}

/* ========================================================================= */
/* Cooperative fibers: coroutines, async tasks, spawned threads               */
/* ========================================================================= */

#define TJ_FIBER_CSTACK_BYTES (64u * 1024u)
#define TJ_FIBER_CSTACK_POOL_MAX 4u

static void *fiber_cstack_alloc(VM *vm) {
  if (vm->fiber_cstack_pool_count > 0) {
    return vm->fiber_cstack_pool[--vm->fiber_cstack_pool_count];
  }
  return malloc(TJ_FIBER_CSTACK_BYTES);
}

static void fiber_cstack_release(VM *vm, void *stack) {
  if (!stack) {
    return;
  }
  if (vm && vm->fiber_cstack_pool_count < TJ_FIBER_CSTACK_POOL_MAX) {
    vm->fiber_cstack_pool[vm->fiber_cstack_pool_count++] = stack;
    return;
  }
  free(stack);
}

static TjValue vm_call_env(VM *vm, uint32_t fid, uint32_t arg_base,
                           uint32_t argc, TjValue closure_env);
static TjValue vm_call(VM *vm, uint32_t fid, uint32_t arg_base, uint32_t argc);
static void vm_switch_to(VM *vm, TjFiber *to);
static void vm_async_notify_waiters(VM *vm);
static void vm_async_clear_wait(TjFiber *f);
static void vm_async_enqueue(VM *vm, TjFiber *f);
static void vm_async_checkpoint(VM *vm);
static void vm_async_fd_recompute(VM *vm, int fd);
static void vm_async_recompute_fiber_watches(VM *vm, TjFiber *f);

static void fiber_run_cleanup(VM *vm, TjFiber *f) {
  if (!f || !f->cleanup_fn) {
    return;
  }
  TjAsyncCleanupFn fn = f->cleanup_fn;
  void *data = f->cleanup_data;
  f->cleanup_fn = NULL;
  f->cleanup_data = NULL;
  fn(vm, data);
}

static void fiber_entry(void *arg) {
  TjFiber *f = (TjFiber *)arg;
  VM *vm = f->vm;
  vm->force_direct_call = true;
  if (setjmp(vm->err_jmp) != 0) {
    vm->force_direct_call = false;
    if (f->restore_fd >= 0 && f->restore_flags >= 0) {
      (void)fcntl(f->restore_fd, F_SETFL, f->restore_flags);
    }
    f->restore_fd = -1;
    f->restore_flags = -1;
    fiber_run_cleanup(vm, f);
    f->failed = true;
    if (f->has_uncaught_value) {
      f->error_value = f->uncaught_value;
      f->has_error_value = true;
      f->has_uncaught_value = false;
      f->uncaught_value = TJ_NIL;
    } else {
      f->has_error_value = false;
    }
    const char *failure = vm->error[0] ? vm->error : "async task failed";
    size_t failure_len = strlen(failure);
    if (failure_len >= sizeof(f->error)) {
      failure_len = sizeof(f->error) - 1;
    }
    memcpy(f->error, failure, failure_len);
    f->error[failure_len] = '\0';
    vm->failed = false;
    vm->error[0] = '\0';
    vm->exc_depth = 0;
    vm->thrown_value = TJ_NIL;
    f->state = TJ_FIBER_DONE;
    f->finish_seq = ++vm->async_seq;
    TjFiber *caller = f->caller;
    if (!caller) {
      abort();
    }
    vm_switch_to(vm, caller);
    abort();
  }
  TjValue result =
      vm_call_env(vm, f->start_fid, 0, f->start_argc, f->start_env);
  vm->force_direct_call = false;
  fiber_run_cleanup(vm, f);
  f->result = result;
  f->failed = false;
  f->has_error_value = false;
  f->error[0] = '\0';
  f->state = TJ_FIBER_DONE;
  f->finish_seq = ++vm->async_seq;
  TjFiber *caller = f->caller;
  if (!caller) {
    abort();
  }
  vm_switch_to(vm, caller);
  abort();
}

static void fiber_release_runtime(TjFiber *f) {
  if (f->is_main) {
    return;
  }
  fiber_run_cleanup(f->vm, f);
  if (f->ctx) {
    tj_ctx_destroy(f->ctx);
    f->ctx = NULL;
  }
  fiber_cstack_release(f->vm, f->cstack);
  f->cstack = NULL;
  f->cstack_size = 0;
  free(f->stack);
  f->stack = NULL;
  f->stack_cap = 0;
  f->sp = 0;
  free(f->exc_handlers);
  f->exc_handlers = NULL;
  f->exc_depth = 0;
  vm_async_clear_wait(f);
  free(f->wait_evlist);
  f->wait_evlist = NULL;
  f->wait_evcap = 0;
}

static TjFiber *fiber_from_handle(VM *vm, TjValue handle) {
  uint32_t index = 0;
  if (!heap_fiber_view(vm, handle, &index) || index >= vm->nfibers) {
    vm_fail(vm, "expected a coroutine or task handle");
  }
  TjFiber *f = vm->fibers[index];
  if (!f || f->state == TJ_FIBER_DEAD) {
    vm_fail(vm, "coroutine handle is no longer valid");
  }
  return f;
}

static TjValue vm_new_fiber(VM *vm, uint32_t fid, TjValue start_env,
                            uint32_t argc, const TjValue *args,
                            bool scheduled) {
  if (fid >= vm->prog->nfuncs) {
    vm_fail(vm, "call to invalid function id %u", fid);
  }
  TjFunc *fn = &vm->prog->funcs[fid];
  if (argc < fn->min_arity || (!fn->variadic && argc > fn->arity)) {
    if (fn->min_arity == fn->arity && !fn->variadic) {
      vm_fail(vm, "function '%.*s' expects %u argument%s, got %u",
              (int)fn->name_len, func_name(vm, fid), fn->arity,
              fn->arity == 1u ? "" : "s", argc);
    }
    vm_fail(vm, "function '%.*s' expects %u..%u arguments, got %u",
            (int)fn->name_len, func_name(vm, fid), fn->min_arity,
            fn->variadic ? 255u : (uint32_t)fn->arity, argc);
  }
  TjFiber *f = calloc(1, sizeof(*f));
  if (!f) {
    vm_fail(vm, "out of memory creating coroutine");
  }
  f->vm = vm;
  f->stack_cap = argc > 32u ? argc : 32u;
  f->stack = malloc((size_t)f->stack_cap * sizeof(TjValue));
  f->cstack = fiber_cstack_alloc(vm);
  if (!f->stack || !f->cstack) {
    free(f->stack);
    fiber_cstack_release(vm, f->cstack);
    free(f);
    vm_fail(vm, "out of memory creating coroutine");
  }
  for (uint32_t i = 0; i < f->stack_cap; i++) {
    f->stack[i] = TJ_NIL;
  }
  if (argc) {
    memcpy(f->stack, args, (size_t)argc * sizeof(TjValue));
  }
  f->cstack_size = TJ_FIBER_CSTACK_BYTES;
  f->sp = argc;
  f->cur_fn = fid;
  f->depth = 0;
  f->jit_depth = 0;
  f->start_fid = fid;
  f->start_env = start_env;
  f->start_argc = argc;
  f->result = TJ_NIL;
  f->yielded = TJ_NIL;
  f->sent = TJ_NIL;
  f->thrown_value = TJ_NIL;
  f->error_value = TJ_NIL;
  f->uncaught_value = TJ_NIL;
  f->wait_fd = -1;
  f->restore_fd = -1;
  f->restore_flags = -1;
  f->is_async = scheduled;
  f->scheduled = scheduled;
  f->state = TJ_FIBER_READY;
  f->parent_index =
      (vm->current && !vm->current->is_main) ? vm->current->index
                                             : UINT32_MAX;
  f->ctx = tj_ctx_create(fiber_entry, f, f->cstack, f->cstack_size);
  if (!f->ctx) {
    free(f->stack);
    fiber_cstack_release(vm, f->cstack);
    free(f);
    vm_fail(vm, "failed to create coroutine context");
  }
  uint32_t index = UINT32_MAX;
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    if (!vm->fibers[i]) {
      index = i;
      vm->fibers[i] = f;
      break;
    }
  }
  if (index == UINT32_MAX) {
    if (vm->nfibers == vm->cap_fibers) {
      uint32_t nc = vm->cap_fibers ? vm->cap_fibers * 2u : 8u;
      TjFiber **nf =
          realloc(vm->fibers, (size_t)nc * sizeof(TjFiber *));
      if (!nf) {
        tj_ctx_destroy(f->ctx);
        free(f->stack);
        fiber_cstack_release(vm, f->cstack);
        free(f);
        vm_fail(vm, "out of memory growing fiber table");
      }
      vm->fibers = nf;
      vm->cap_fibers = nc;
    }
    index = vm->nfibers++;
    vm->fibers[index] = f;
  }
  f->index = index;
  vm->gc_temp_fiber = f;
  TjValue handle = heap_make_fiber(vm, index);
  vm->gc_temp_fiber = NULL;
  if (scheduled) {
    vm_async_enqueue(vm, f);
  }
  return handle;
}

static void vm_switch_to(VM *vm, TjFiber *to) {
  TjFiber *from = vm->current;
  if (from == to) {
    return;
  }
  if (from) {
    from->stack = vm->stack;
    from->stack_cap = vm->stack_cap;
    from->sp = vm->sp;
    from->cur_fn = vm->cur_fn;
    from->depth = vm->depth;
    from->jit_depth = vm->jit_depth;
    from->exc_handlers = vm->exc_handlers;
    from->exc_depth = vm->exc_depth;
    from->thrown_value = vm->thrown_value;
    from->force_direct_call = vm->force_direct_call;
    memcpy(from->err_jmp, vm->err_jmp, sizeof(jmp_buf));
  }
  vm->current = to;
  vm->stack = to->stack;
  vm->stack_cap = to->stack_cap;
  vm->sp = to->sp;
  vm->cur_fn = to->cur_fn;
  vm->depth = to->depth;
  vm->jit_depth = to->jit_depth;
  vm->exc_handlers = to->exc_handlers;
  vm->exc_depth = to->exc_depth;
  vm->thrown_value = to->thrown_value;
  vm->force_direct_call = to->force_direct_call;
  memcpy(vm->err_jmp, to->err_jmp, sizeof(jmp_buf));
  tj_ctx_switch(from->ctx, to->ctx);
}

static TjValue vm_resume_fiber(VM *vm, TjFiber *f, TjValue sent) {
  if (f->state == TJ_FIBER_DONE || f->state == TJ_FIBER_DEAD) {
    return f->result;
  }
  if (f->state == TJ_FIBER_RUNNING) {
    vm_fail(vm, "cannot resume a running coroutine");
  }
  if (f->state == TJ_FIBER_WAIT_TASK || f->state == TJ_FIBER_WAIT_TIMER ||
      f->state == TJ_FIBER_WAIT_FD) {
    vm_fail(vm, "cannot resume a waiting async task");
  }
  f->caller = vm->current;
  f->sent = sent;
  f->state = TJ_FIBER_RUNNING;
  vm_switch_to(vm, f);
  if (f->state == TJ_FIBER_DONE) {
    TjValue result = f->result;
    vm_async_notify_waiters(vm);
    fiber_release_runtime(f);
    return result;
  }
  return f->yielded;
}

static TjValue builtin_yield(VM *vm, uint32_t arg_base) {
  TjFiber *f = vm->current;
  if (!f || f->is_main || !f->caller) {
    vm_fail(vm, "yield outside coroutine");
  }
  vm_async_checkpoint(vm);
  f->yielded = vm->stack[arg_base];
  f->state = TJ_FIBER_SUSPENDED;
  TjFiber *caller = f->caller;
  vm_switch_to(vm, caller);
  return f->sent;
}

static TjValue builtin_resume(VM *vm, uint32_t arg_base, uint32_t argc) {
  TjFiber *f = fiber_from_handle(vm, vm->stack[arg_base]);
  TjValue sent = argc >= 2u ? vm->stack[arg_base + 1u] : TJ_NIL;
  return vm_resume_fiber(vm, f, sent);
}

/* ========================================================================= */
/* Real async event loop and task scheduler                                  */
/* ========================================================================= */

static uint64_t vm_monotonic_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t vm_deadline_after_ms(uint64_t ms) {
  uint64_t now = vm_monotonic_ns();
  uint64_t add =
      ms > UINT64_MAX / 1000000ull ? UINT64_MAX : ms * 1000000ull;
  if (now > UINT64_MAX - add) {
    return UINT64_MAX;
  }
  return now + add;
}

static void vm_async_ready_grow(VM *vm) {
  uint32_t old = vm->async_ready_cap;
  uint32_t nc = old ? old * 2u : 8u;
  uint32_t *nr = malloc((size_t)nc * sizeof(uint32_t));
  if (!nr) {
    vm_fail(vm, "out of memory growing async ready queue");
  }
  for (uint32_t i = 0; i < vm->async_ready_count; i++) {
    nr[i] = vm->async_ready[(vm->async_ready_head + i) % old];
  }
  free(vm->async_ready);
  vm->async_ready = nr;
  vm->async_ready_head = 0;
  vm->async_ready_cap = nc;
}

static void vm_async_enqueue(VM *vm, TjFiber *f) {
  if (!vm || !f || f->is_main || f->async_queued ||
      f->state == TJ_FIBER_DONE || f->state == TJ_FIBER_DEAD) {
    return;
  }
  if (vm->async_ready_count == vm->async_ready_cap) {
    vm_async_ready_grow(vm);
  }
  uint32_t pos =
      (vm->async_ready_head + vm->async_ready_count) %
      vm->async_ready_cap;
  vm->async_ready[pos] = f->index;
  vm->async_ready_count++;
  f->async_queued = true;
}

static bool vm_async_pop_ready(VM *vm, uint32_t *idx_out) {
  if (vm->async_ready_count == 0) {
    return false;
  }
  *idx_out = vm->async_ready[vm->async_ready_head];
  vm->async_ready_head =
      (vm->async_ready_head + 1u) % vm->async_ready_cap;
  vm->async_ready_count--;
  if (vm->async_ready_count == 0) {
    vm->async_ready_head = 0;
  }
  return true;
}

static void vm_async_clear_wait(TjFiber *f) {
  if (!f) {
    return;
  }
  free(f->wait_targets);
  f->wait_targets = NULL;
  f->wait_ntargets = 0;
  f->wait_cap = 0;
  f->wait_fd = -1;
  f->wait_events = 0;
  f->wait_nevents = 0;
  f->wait_pid = 0;
  f->wait_pid_ready = false;
  f->wait_has_deadline = false;
  f->wait_deadline_ns = 0;
}

static void vm_async_set_wait_targets(VM *vm, TjFiber *f,
                                      const uint32_t *targets, uint32_t n,
                                      bool has_deadline,
                                      uint64_t deadline_ns) {
  vm_async_clear_wait(f);
  if (n) {
    f->wait_targets = malloc((size_t)n * sizeof(uint32_t));
    if (!f->wait_targets) {
      vm_fail(vm, "out of memory growing async wait targets");
    }
    memcpy(f->wait_targets, targets, (size_t)n * sizeof(uint32_t));
    f->wait_ntargets = n;
    f->wait_cap = n;
  }
  f->wait_has_deadline = has_deadline;
  f->wait_deadline_ns = deadline_ns;
  f->wait_timed_out = false;
}

bool tj_vm_async_context(VM *vm) {
  if (!vm || !vm->current) {
    return false;
  }
  TjFiber *f = vm->current;
  return !f->is_main && vm->async_driver != NULL &&
         vm->async_driver != f;
}

static void vm_async_checkpoint(VM *vm) {
  TjFiber *f = vm ? vm->current : NULL;
  if (!f || !f->cancel_requested) {
    return;
  }
  f->cancel_requested = false;
  vm_async_clear_wait(f);
  TjValue msg =
      heap_make_string(vm, (const uint8_t *)"task cancelled", 14u);
  vm_throw_value(vm, msg);
}

static void vm_async_notify_waiters(VM *vm) {
  if (!vm) {
    return;
  }
  uint64_t now = vm_monotonic_ns();
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    TjFiber *f = vm->fibers[i];
    if (!f || f->is_main) {
      continue;
    }
    if (f->state == TJ_FIBER_WAIT_TASK) {
      bool ready = false;
      for (uint32_t j = 0; j < f->wait_ntargets; j++) {
        uint32_t ti = f->wait_targets[j];
        TjFiber *t = ti < vm->nfibers ? vm->fibers[ti] : NULL;
        if (!t || t->state == TJ_FIBER_DONE ||
            t->state == TJ_FIBER_DEAD) {
          ready = true;
          break;
        }
      }
      if (!ready && f->wait_has_deadline &&
          now >= f->wait_deadline_ns) {
        ready = true;
        f->wait_timed_out = true;
        f->wait_has_deadline = false;
      }
      if (ready) {
        f->state = TJ_FIBER_READY;
        vm_async_enqueue(vm, f);
      }
    } else if (f->state == TJ_FIBER_WAIT_TIMER) {
      if (!f->wait_has_deadline || now >= f->wait_deadline_ns) {
        f->wait_has_deadline = false;
        f->state = TJ_FIBER_READY;
        vm_async_enqueue(vm, f);
      }
    } else if (f->state == TJ_FIBER_WAIT_FD && f->wait_has_deadline &&
               now >= f->wait_deadline_ns) {
      f->wait_has_deadline = false;
      f->wait_timed_out = true;
      f->state = TJ_FIBER_READY;
      vm_async_enqueue(vm, f);
      vm_async_recompute_fiber_watches(vm, f);
    }
  }
}

static bool vm_async_has_active(VM *vm) {
  if (vm->async_ready_count) {
    return true;
  }
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    TjFiber *f = vm->fibers[i];
    if (!f || f->is_main || f == vm->async_driver) {
      continue;
    }
    if (f->state == TJ_FIBER_DONE || f->state == TJ_FIBER_DEAD) {
      continue;
    }
    if (f->state == TJ_FIBER_WAIT_TASK ||
        f->state == TJ_FIBER_WAIT_TIMER ||
        f->state == TJ_FIBER_WAIT_FD || f->scheduled) {
      return true;
    }
  }
  return false;
}

static bool vm_async_has_fd_wait(VM *vm) {
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    TjFiber *f = vm->fibers[i];
    if (f && f->state == TJ_FIBER_WAIT_FD) {
      return true;
    }
  }
  return false;
}

static bool vm_async_backend_ensure(VM *vm) {
  if (vm->async_backend >= 0) {
    return true;
  }
#if defined(__APPLE__)
  int fd = kqueue();
  if (fd < 0) {
    return false;
  }
  vm->async_backend = fd;
  return true;
#elif defined(__linux__)
  int fd = epoll_create1(0);
  if (fd < 0) {
    return false;
  }
  vm->async_backend = fd;
  return true;
#else
  return false;
#endif
}

static void vm_async_fd_ensure(VM *vm, uint32_t fd) {
  if (fd < vm->async_fd_cap) {
    return;
  }
  uint32_t nc = vm->async_fd_cap ? vm->async_fd_cap : 64u;
  while (nc <= fd) {
    nc *= 2u;
  }
  uint8_t *ne = realloc(vm->async_fd_events, nc);
  if (!ne) {
    vm_fail(vm, "out of memory growing async fd table");
  }
  memset(ne + vm->async_fd_cap, 0, nc - vm->async_fd_cap);
  vm->async_fd_events = ne;
  vm->async_fd_cap = nc;
}

static bool vm_async_backend_update(VM *vm, int fd, uint8_t old_events,
                                    uint8_t new_events) {
  if (old_events == new_events) {
    return true;
  }
  if (!vm_async_backend_ensure(vm)) {
    return false;
  }
#if defined(__APPLE__)
  struct kevent changes[2];
  int n = 0;
  if ((old_events & 1u) != (new_events & 1u)) {
    EV_SET(&changes[n], (uintptr_t)fd, EVFILT_READ,
           (new_events & 1u) ? (EV_ADD | EV_ENABLE) : EV_DELETE, 0, 0,
           NULL);
    n++;
  }
  if ((old_events & 2u) != (new_events & 2u)) {
    EV_SET(&changes[n], (uintptr_t)fd, EVFILT_WRITE,
           (new_events & 2u) ? (EV_ADD | EV_ENABLE) : EV_DELETE, 0, 0,
           NULL);
    n++;
  }
  if (n && kevent(vm->async_backend, changes, n, NULL, 0, NULL) < 0) {
    return false;
  }
  return true;
#elif defined(__linux__)
  struct epoll_event ev;
  memset(&ev, 0, sizeof(ev));
  if (new_events & 1u) ev.events |= EPOLLIN;
  if (new_events & 2u) ev.events |= EPOLLOUT;
#ifdef EPOLLRDHUP
  ev.events |= EPOLLRDHUP;
#endif
  ev.data.fd = fd;
  int op;
  if (old_events == 0) {
    op = EPOLL_CTL_ADD;
  } else if (new_events == 0) {
    op = EPOLL_CTL_DEL;
  } else {
    op = EPOLL_CTL_MOD;
  }
  if (epoll_ctl(vm->async_backend, op, fd, &ev) < 0) {
    if (op == EPOLL_CTL_ADD && errno == EEXIST) {
      return epoll_ctl(vm->async_backend, EPOLL_CTL_MOD, fd, &ev) == 0;
    }
    if (op == EPOLL_CTL_DEL && (errno == ENOENT || errno == EBADF)) {
      return true;
    }
    return false;
  }
  return true;
#else
  (void)fd;
  (void)old_events;
  (void)new_events;
  return false;
#endif
}

static uint8_t vm_async_fd_desired(VM *vm, int fd) {
  uint8_t ev = 0;
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    TjFiber *f = vm->fibers[i];
    if (!f || f->state != TJ_FIBER_WAIT_FD) {
      continue;
    }
    if (f->wait_nevents) {
      for (uint32_t j = 0; j < f->wait_nevents; j++) {
        if (f->wait_evlist[j].fd == fd) {
          ev |= f->wait_evlist[j].events;
        }
      }
    } else if (f->wait_fd == fd) {
      ev |= f->wait_events;
    }
  }
  return ev;
}

static void vm_async_fd_recompute(VM *vm, int fd) {
  if (!vm || fd < 0) {
    return;
  }
  uint8_t old = (uint32_t)fd < vm->async_fd_cap
                    ? vm->async_fd_events[fd]
                    : 0;
  uint8_t want = vm_async_fd_desired(vm, fd);
  if (old == want) {
    return;
  }
  if (!vm_async_backend_update(vm, fd, old, want)) {
    vm_fail(vm, "async fd watch failed on fd %d", fd);
  }
  if ((uint32_t)fd < vm->async_fd_cap) {
    vm->async_fd_events[fd] = want;
  }
}

#if defined(__APPLE__)
static bool vm_async_proc_watched(VM *vm, int pid) {
  for (uint32_t i = 0; i < vm->async_proc_count; i++) {
    if (vm->async_proc_pids[i] == (uint32_t)pid) {
      return true;
    }
  }
  return false;
}

static void vm_async_proc_watch_add(VM *vm, int pid) {
  if (vm_async_proc_watched(vm, pid)) {
    return;
  }
  if (vm->async_proc_count == vm->async_proc_cap) {
    uint32_t nc = vm->async_proc_cap ? vm->async_proc_cap * 2u : 8u;
    uint32_t *np = realloc(vm->async_proc_pids,
                           (size_t)nc * sizeof(uint32_t));
    if (!np) {
      vm_fail(vm, "out of memory growing async process watch table");
    }
    vm->async_proc_pids = np;
    vm->async_proc_cap = nc;
  }
  vm->async_proc_pids[vm->async_proc_count++] = (uint32_t)pid;
}

static void vm_async_proc_watch_remove(VM *vm, int pid) {
  for (uint32_t i = 0; i < vm->async_proc_count; i++) {
    if (vm->async_proc_pids[i] == (uint32_t)pid) {
      vm->async_proc_pids[i] =
          vm->async_proc_pids[vm->async_proc_count - 1u];
      vm->async_proc_count--;
      return;
    }
  }
}

static void vm_async_proc_recompute(VM *vm, int pid) {
  if (!vm || pid <= 0) {
    return;
  }
  bool want = false;
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    TjFiber *f = vm->fibers[i];
    if (f && f->state == TJ_FIBER_WAIT_FD && f->wait_pid == pid &&
        !f->wait_pid_ready) {
      want = true;
      break;
    }
  }
  bool old = vm_async_proc_watched(vm, pid);
  if (want == old) {
    return;
  }
  if (!vm_async_backend_ensure(vm)) {
    vm_fail(vm, "async process backend unavailable");
  }
  struct kevent ch;
  EV_SET(&ch, (uintptr_t)pid, EVFILT_PROC,
         want ? (EV_ADD | EV_ENABLE) : EV_DELETE, NOTE_EXIT, 0, NULL);
  if (kevent(vm->async_backend, &ch, 1, NULL, 0, NULL) < 0) {
    if (!want && (errno == ENOENT || errno == ESRCH)) {
      vm_async_proc_watch_remove(vm, pid);
      return;
    }
    if (want && (errno == ENOENT || errno == ESRCH)) {
      /*
       * The child already exited (or was reaped) before the knote could be
       * registered. Wake waiters and let them reap via waitpid(WNOHANG).
       */
      for (uint32_t i = 0; i < vm->nfibers; i++) {
        TjFiber *f = vm->fibers[i];
        if (!f || f->state != TJ_FIBER_WAIT_FD ||
            f->wait_pid != pid) {
          continue;
        }
        f->wait_pid_ready = true;
        f->state = TJ_FIBER_READY;
        vm_async_enqueue(vm, f);
        if (f->wait_nevents) {
          for (uint32_t j = 0; j < f->wait_nevents; j++) {
            vm_async_fd_recompute(vm, f->wait_evlist[j].fd);
          }
        } else if (f->wait_fd >= 0) {
          vm_async_fd_recompute(vm, f->wait_fd);
        }
      }
      return;
    }
    vm_fail(vm, "async process watch failed on pid %d: %s", pid,
            strerror(errno));
  }
  if (want) {
    vm_async_proc_watch_add(vm, pid);
  } else {
    vm_async_proc_watch_remove(vm, pid);
  }
}

static void vm_async_wake_proc(VM *vm, int pid) {
  bool woke = false;
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    TjFiber *f = vm->fibers[i];
    if (!f || f->state != TJ_FIBER_WAIT_FD || f->wait_pid != pid) {
      continue;
    }
    f->wait_pid_ready = true;
    f->state = TJ_FIBER_READY;
    vm_async_enqueue(vm, f);
    vm_async_recompute_fiber_watches(vm, f);
    woke = true;
  }
  if (woke) {
    vm_async_proc_recompute(vm, pid);
  }
}
#else
static void vm_async_proc_recompute(VM *vm, int pid) {
  (void)vm;
  (void)pid;
}
#endif

static void vm_async_recompute_fiber_watches(VM *vm, TjFiber *f) {
  if (!vm || !f) {
    return;
  }
  if (f->wait_nevents) {
    for (uint32_t i = 0; i < f->wait_nevents; i++) {
      if (f->wait_evlist[i].fd >= 0) {
        vm_async_fd_recompute(vm, f->wait_evlist[i].fd);
      }
    }
  } else if (f->wait_fd >= 0) {
    vm_async_fd_recompute(vm, f->wait_fd);
  }
#if defined(__APPLE__)
  if (f->wait_pid > 0) {
    vm_async_proc_recompute(vm, f->wait_pid);
  }
#else
  (void)vm_async_proc_recompute;
#endif
}

static void vm_async_wake_fd(VM *vm, int fd, uint8_t bits) {
  bool woke = false;
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    TjFiber *f = vm->fibers[i];
    if (!f || f->state != TJ_FIBER_WAIT_FD) {
      continue;
    }
    if (f->wait_nevents) {
      bool hit = false;
      for (uint32_t j = 0; j < f->wait_nevents; j++) {
        TjAsyncEvent *e = &f->wait_evlist[j];
        if (e->fd == fd && (e->events & bits) != 0) {
          e->revents |= (uint8_t)(e->events & bits);
          hit = true;
        }
      }
      if (hit) {
        f->state = TJ_FIBER_READY;
        vm_async_enqueue(vm, f);
        vm_async_recompute_fiber_watches(vm, f);
        woke = true;
      }
    } else if (f->wait_fd == fd && (f->wait_events & bits) != 0) {
      f->wait_fd = -1;
      f->wait_events = 0;
      f->state = TJ_FIBER_READY;
      vm_async_enqueue(vm, f);
      woke = true;
    }
  }
  if (woke) {
    vm_async_fd_recompute(vm, fd);
  }
}

static void vm_async_poll_fds(VM *vm, int timeout_ms) {
  if (vm->async_event_cap < 64u) {
    void *nb = NULL;
#if defined(__APPLE__)
    nb = realloc(vm->async_event_buf, sizeof(struct kevent) * 64u);
#elif defined(__linux__)
    nb = realloc(vm->async_event_buf, sizeof(struct epoll_event) * 64u);
#endif
    if (!nb) {
      vm_fail(vm, "out of memory growing async event buffer");
    }
    vm->async_event_buf = nb;
    vm->async_event_cap = 64u;
  }
#if defined(__APPLE__)
  struct kevent *evs = (struct kevent *)vm->async_event_buf;
  struct timespec ts;
  struct timespec *tsp = NULL;
  if (timeout_ms >= 0) {
    ts.tv_sec = timeout_ms / 1000;
    ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
    tsp = &ts;
  }
  int n = kevent(vm->async_backend, NULL, 0, evs,
                 (int)vm->async_event_cap, tsp);
  if (n < 0) {
    if (errno == EINTR) {
      return;
    }
    vm_fail(vm, "async kevent failed: %s", strerror(errno));
  }
  for (int i = 0; i < n; i++) {
    if (evs[i].filter == EVFILT_PROC) {
      vm_async_wake_proc(vm, (int)evs[i].ident);
      continue;
    }
    uint8_t bits = 0;
    if (evs[i].filter == EVFILT_READ) bits |= 1u;
    if (evs[i].filter == EVFILT_WRITE) bits |= 2u;
    if (evs[i].flags & EV_ERROR) {
      if (evs[i].filter == EVFILT_READ) bits |= 1u;
      if (evs[i].filter == EVFILT_WRITE) bits |= 2u;
    }
    if (bits) {
      vm_async_wake_fd(vm, (int)evs[i].ident, bits);
    }
  }
#elif defined(__linux__)
  struct epoll_event *evs = (struct epoll_event *)vm->async_event_buf;
  int n = epoll_wait(vm->async_backend, evs,
                     (int)vm->async_event_cap, timeout_ms);
  if (n < 0) {
    if (errno == EINTR) {
      return;
    }
    vm_fail(vm, "async epoll_wait failed: %s", strerror(errno));
  }
  for (int i = 0; i < n; i++) {
    uint8_t bits = 0;
    uint32_t e = evs[i].events;
    if (e & (EPOLLIN | EPOLLHUP | EPOLLERR
#ifdef EPOLLRDHUP
             | EPOLLRDHUP
#endif
             )) {
      bits |= 1u;
    }
    if (e & (EPOLLOUT | EPOLLHUP | EPOLLERR)) {
      bits |= 2u;
    }
    if (bits) {
      vm_async_wake_fd(vm, evs[i].data.fd, bits);
    }
  }
#else
  (void)timeout_ms;
  vm_fail(vm, "async event backend unavailable");
#endif
}

static void vm_async_sleep_c(int64_t ms) {
  if (ms <= 0) {
    return;
  }
  struct timespec ts;
  ts.tv_sec = (time_t)(ms / 1000);
  ts.tv_nsec = (long)((ms % 1000) * 1000000);
  while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
  }
}

static bool vm_async_target_done(VM *vm, TjFiber *until,
                                 const uint32_t *any, uint32_t nany) {
  if (until && (until->state == TJ_FIBER_DONE ||
                until->state == TJ_FIBER_DEAD)) {
    return true;
  }
  for (uint32_t i = 0; i < nany; i++) {
    uint32_t idx = any[i];
    TjFiber *t = idx < vm->nfibers ? vm->fibers[idx] : NULL;
    if (!t || t->state == TJ_FIBER_DONE || t->state == TJ_FIBER_DEAD) {
      return true;
    }
  }
  return false;
}

static void vm_async_ensure_target(VM *vm, TjFiber *f) {
  if (!f || f->is_main || f->state == TJ_FIBER_DONE ||
      f->state == TJ_FIBER_DEAD) {
    return;
  }
  f->scheduled = true;
  if (f->state == TJ_FIBER_SUSPENDED) {
    f->state = TJ_FIBER_READY;
  }
  if (f->state == TJ_FIBER_READY) {
    vm_async_enqueue(vm, f);
  }
}

static void vm_async_drive(VM *vm, TjFiber *until,
                           const uint32_t *any, uint32_t nany,
                           bool has_deadline, uint64_t deadline_ns,
                           bool *timed_out) {
  if (timed_out) {
    *timed_out = false;
  }
  for (;;) {
    vm_async_notify_waiters(vm);
    if (until) {
      vm_async_ensure_target(vm, until);
    }
    for (uint32_t i = 0; i < nany; i++) {
      vm_async_ensure_target(
          vm, any[i] < vm->nfibers ? vm->fibers[any[i]] : NULL);
    }
    if (vm_async_target_done(vm, until, any, nany)) {
      return;
    }

    /* Drain every currently ready task before blocking in the backend. */
    for (;;) {
      uint32_t idx = UINT32_MAX;
      if (!vm_async_pop_ready(vm, &idx)) {
        break;
      }
      TjFiber *f = idx < vm->nfibers ? vm->fibers[idx] : NULL;
      if (!f) {
        continue;
      }
      f->async_queued = false;
      if (f->state != TJ_FIBER_READY) {
        continue;
      }
      (void)vm_resume_fiber(vm, f, TJ_NIL);
      if (f->state == TJ_FIBER_SUSPENDED &&
          (f->scheduled || f->is_async)) {
        f->state = TJ_FIBER_READY;
        vm_async_enqueue(vm, f);
      }
      vm_async_notify_waiters(vm);
      if (vm_async_target_done(vm, until, any, nany)) {
        return;
      }
      if (has_deadline && vm_monotonic_ns() >= deadline_ns) {
        if (timed_out) {
          *timed_out = true;
        }
        return;
      }
    }

    vm_async_notify_waiters(vm);
    if (vm_async_target_done(vm, until, any, nany)) {
      return;
    }
    if (has_deadline && vm_monotonic_ns() >= deadline_ns) {
      if (timed_out) {
        *timed_out = true;
      }
      return;
    }

    bool have_deadline = has_deadline;
    uint64_t next_deadline = has_deadline ? deadline_ns : 0;
    for (uint32_t i = 0; i < vm->nfibers; i++) {
      TjFiber *f = vm->fibers[i];
      if (!f || f->is_main || !f->wait_has_deadline) {
        continue;
      }
      if (f->state == TJ_FIBER_WAIT_TASK ||
          f->state == TJ_FIBER_WAIT_TIMER ||
          f->state == TJ_FIBER_WAIT_FD) {
        if (!have_deadline || f->wait_deadline_ns < next_deadline) {
          have_deadline = true;
          next_deadline = f->wait_deadline_ns;
        }
      }
    }
    int timeout_ms = -1;
    if (have_deadline) {
      uint64_t now = vm_monotonic_ns();
      if (next_deadline <= now) {
        timeout_ms = 0;
      } else {
        uint64_t delta = next_deadline - now;
        uint64_t ms = (delta + 999999ull) / 1000000ull;
        timeout_ms = ms > (uint64_t)INT32_MAX ? INT32_MAX : (int)ms;
      }
    }
    if (vm_async_has_fd_wait(vm)) {
      vm_async_poll_fds(vm, timeout_ms);
      continue;
    }
    if (timeout_ms >= 0) {
      if (timeout_ms == 0) {
        continue;
      }
      vm_async_sleep_c(timeout_ms);
      continue;
    }
    if (!until && nany == 0 && !vm_async_has_active(vm)) {
      return;
    }
    vm_fail(vm, "async deadlock: no ready task, timer, or fd can make "
                "progress");
  }
}

static bool vm_async_wait_fd_core(VM *vm, int fd, uint8_t events,
                                  bool has_deadline, uint64_t deadline_ns,
                                  bool *timed_out) {
  if (timed_out) {
    *timed_out = false;
  }
  if (!vm || !vm->current || fd < 0) {
    return false;
  }
  if (!tj_vm_async_context(vm)) {
    return false;
  }
  vm_async_checkpoint(vm);
  TjFiber *cur = vm->current;
  vm_async_clear_wait(cur);
  cur->wait_fd = fd;
  cur->wait_events = events & 3u;
  cur->wait_timed_out = false;
  cur->wait_has_deadline = has_deadline;
  cur->wait_deadline_ns = deadline_ns;
  cur->state = TJ_FIBER_WAIT_FD;
  vm_async_fd_ensure(vm, (uint32_t)fd);
  vm_async_fd_recompute(vm, fd);
  TjFiber *caller = cur->caller;
  if (!caller) {
    vm_fail(vm, "async task has no scheduler");
  }
  vm_switch_to(vm, caller);
  cur->wait_fd = -1;
  cur->wait_events = 0;
  bool to = cur->wait_timed_out;
  cur->wait_has_deadline = false;
  cur->wait_deadline_ns = 0;
  cur->wait_timed_out = false;
  if (timed_out) {
    *timed_out = to;
  }
  return true;
}

void tj_vm_async_wait_fd(VM *vm, int fd, uint8_t events) {
  (void)vm_async_wait_fd_core(vm, fd, events, false, 0, NULL);
}

bool tj_vm_async_wait_fd_timeout(VM *vm, int fd, uint8_t events,
                                 uint64_t timeout_ms, bool *timed_out) {
  uint64_t deadline = vm_deadline_after_ms(timeout_ms);
  return vm_async_wait_fd_core(vm, fd, events, true, deadline, timed_out);
}

bool tj_vm_async_wait_events(VM *vm, TjAsyncEvent *events, uint32_t nevents,
                             int pid, bool has_timeout,
                             uint64_t timeout_ms, bool *timed_out) {
  if (timed_out) {
    *timed_out = false;
  }
  if (!vm || !vm->current) {
    return false;
  }
  if (!tj_vm_async_context(vm)) {
    return false;
  }
  vm_async_checkpoint(vm);
  TjFiber *cur = vm->current;
  vm_async_clear_wait(cur);
  if (nevents) {
    if (nevents > cur->wait_evcap) {
      TjAsyncEvent *ne =
          realloc(cur->wait_evlist,
                  (size_t)nevents * sizeof(TjAsyncEvent));
      if (!ne) {
        vm_fail(vm, "out of memory growing async wait list");
      }
      cur->wait_evlist = ne;
      cur->wait_evcap = nevents;
    }
    memcpy(cur->wait_evlist, events, (size_t)nevents * sizeof(TjAsyncEvent));
    for (uint32_t i = 0; i < nevents; i++) {
      cur->wait_evlist[i].revents = 0;
    }
    cur->wait_nevents = nevents;
  }
#if defined(__APPLE__)
  cur->wait_pid = pid;
#else
  if (pid > 0 && nevents == 0) {
    vm_fail(vm, "async process wait is unavailable on this platform");
  }
#endif
  cur->wait_pid_ready = false;
  cur->wait_timed_out = false;
  cur->wait_has_deadline = has_timeout;
  cur->wait_deadline_ns =
      has_timeout ? vm_deadline_after_ms(timeout_ms) : 0;
  cur->state = TJ_FIBER_WAIT_FD;
  for (uint32_t i = 0; i < nevents; i++) {
    int fd = cur->wait_evlist[i].fd;
    if (fd >= 0) {
      vm_async_fd_ensure(vm, (uint32_t)fd);
      vm_async_fd_recompute(vm, fd);
    }
  }
#if defined(__APPLE__)
  if (pid > 0) {
    vm_async_proc_recompute(vm, pid);
  }
#endif
  TjFiber *caller = cur->caller;
  if (!caller) {
    vm_fail(vm, "async task has no scheduler");
  }
  vm_switch_to(vm, caller);
  bool to = cur->wait_timed_out;
  if (timed_out) {
    *timed_out = to;
  }
  if (events && nevents) {
    for (uint32_t i = 0; i < nevents; i++) {
      events[i].revents =
          i < cur->wait_nevents ? cur->wait_evlist[i].revents : 0;
    }
  }
  vm_async_clear_wait(cur);
  cur->wait_timed_out = false;
  return true;
}

void tj_vm_async_set_cleanup(VM *vm, TjAsyncCleanupFn fn, void *data) {
  if (!vm || !vm->current) {
    return;
  }
  TjFiber *f = vm->current;
  if (fn && f->cleanup_fn &&
      (f->cleanup_fn != fn || f->cleanup_data != data)) {
    fiber_run_cleanup(vm, f);
  }
  f->cleanup_fn = fn;
  f->cleanup_data = data;
}

void tj_vm_async_note_fd_restore(VM *vm, int fd, int flags) {
  if (!vm || !vm->current) {
    return;
  }
  tj_vm_async_restore_fd(vm);
  vm->current->restore_fd = fd;
  vm->current->restore_flags = flags;
}

void tj_vm_async_restore_fd(VM *vm) {
  if (!vm || !vm->current) {
    return;
  }
  TjFiber *f = vm->current;
  if (f->restore_fd >= 0) {
    if (f->restore_flags >= 0) {
      (void)fcntl(f->restore_fd, F_SETFL, f->restore_flags);
    }
    f->restore_fd = -1;
    f->restore_flags = -1;
  }
}

void tj_vm_async_fd_closed(VM *vm, int fd) {
  if (!vm || fd < 0) {
    return;
  }
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    TjFiber *f = vm->fibers[i];
    if (!f || f->state != TJ_FIBER_WAIT_FD) {
      continue;
    }
    bool hit = false;
    if (f->wait_nevents) {
      for (uint32_t j = 0; j < f->wait_nevents; j++) {
        TjAsyncEvent *e = &f->wait_evlist[j];
        if (e->fd == fd) {
          e->revents |= (uint8_t)(e->events ? e->events : 3u);
          hit = true;
        }
      }
    } else if (f->wait_fd == fd) {
      f->wait_fd = -1;
      f->wait_events = 0;
      hit = true;
    }
    if (hit) {
      f->state = TJ_FIBER_READY;
      vm_async_enqueue(vm, f);
      vm_async_recompute_fiber_watches(vm, f);
    }
  }
  if ((uint32_t)fd < vm->async_fd_cap) {
    uint8_t old = vm->async_fd_events[fd];
    if (old && vm->async_backend >= 0) {
      (void)vm_async_backend_update(vm, fd, old, 0);
    }
    vm->async_fd_events[fd] = 0;
  }
}

bool tj_vm_async_sleep_task(VM *vm, uint64_t ms) {
  if (!tj_vm_async_context(vm)) {
    return false;
  }
  vm_async_checkpoint(vm);
  TjFiber *cur = vm->current;
  vm_async_clear_wait(cur);
  cur->wait_has_deadline = true;
  cur->wait_deadline_ns = vm_deadline_after_ms(ms);
  cur->wait_timed_out = false;
  cur->state = TJ_FIBER_WAIT_TIMER;
  TjFiber *caller = cur->caller;
  if (!caller) {
    vm_fail(vm, "async task has no scheduler");
  }
  vm_switch_to(vm, caller);
  vm_async_clear_wait(cur);
  return true;
}

void tj_vm_async_sleep_drive(VM *vm, uint64_t ms) {
  if (!vm || !vm->current) {
    vm_async_sleep_c((int64_t)ms);
    return;
  }
  if (tj_vm_async_context(vm)) {
    (void)tj_vm_async_sleep_task(vm, ms);
    return;
  }
  TjFiber *prev = vm->async_driver;
  vm->async_driver = vm->current;
  bool timed_out = false;
  vm_async_drive(vm, NULL, NULL, 0u, true,
                 vm_deadline_after_ms(ms), &timed_out);
  vm->async_driver = prev;
}

static void vm_async_report_unhandled(VM *vm) {
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    TjFiber *f = vm->fibers[i];
    if (!f || f->is_main || f->state != TJ_FIBER_DONE || !f->failed ||
        f->error_observed || f->cancelled) {
      continue;
    }
    f->error_observed = true;
    if (f->has_error_value) {
      vm_throw_value(vm, f->error_value);
    }
    char msg[192];
    if (f->error[0]) {
      snprintf(msg, sizeof(msg), "%s", f->error);
    } else {
      snprintf(msg, sizeof(msg), "%s", "async task failed");
    }
    TjValue s = heap_make_string(vm, (const uint8_t *)msg,
                                 (uint32_t)strlen(msg));
    vm_throw_value(vm, s);
  }
}

int tj_vm_async_drain(VM *vm, bool has_timeout, uint64_t timeout_ms) {
  if (!vm || !vm->current) {
    return 0;
  }
  if (!vm_async_has_active(vm)) {
    vm_async_report_unhandled(vm);
    return 0;
  }
  uint64_t seq0 = vm->async_seq;
  TjFiber *prev = vm->async_driver;
  vm->async_driver = vm->current;
  bool timed_out = false;
  vm_async_drive(vm, NULL, NULL, 0u, has_timeout,
                 has_timeout ? vm_deadline_after_ms(timeout_ms) : 0,
                 &timed_out);
  vm->async_driver = prev;
  vm_async_report_unhandled(vm);
  uint64_t done = vm->async_seq - seq0;
  return done > (uint64_t)INT32_MAX ? INT32_MAX : (int)done;
}

static TjValue vm_async_fiber_result(VM *vm, TjFiber *f) {
  if (!f || f->state == TJ_FIBER_DEAD) {
    vm_fail(vm, "awaited task is no longer valid");
  }
  f->error_observed = true;
  if (f->failed) {
    if (f->has_error_value) {
      vm_throw_value(vm, f->error_value);
    }
    char msg[192];
    if (f->error[0]) {
      snprintf(msg, sizeof(msg), "%s", f->error);
    } else {
      snprintf(msg, sizeof(msg), "%s",
               f->cancelled ? "task cancelled" : "awaited task failed");
    }
    TjValue s = heap_make_string(vm, (const uint8_t *)msg,
                                 (uint32_t)strlen(msg));
    vm_throw_value(vm, s);
  }
  return f->result;
}

void tj_vm_async_destroy(VM *vm) {
  if (!vm) {
    return;
  }
  if (vm->async_backend >= 0) {
    close(vm->async_backend);
    vm->async_backend = -1;
  }
  free(vm->async_ready);
  vm->async_ready = NULL;
  vm->async_ready_head = 0;
  vm->async_ready_count = 0;
  vm->async_ready_cap = 0;
  free(vm->async_fd_events);
  vm->async_fd_events = NULL;
  vm->async_fd_cap = 0;
  free(vm->async_event_buf);
  vm->async_event_buf = NULL;
  vm->async_event_cap = 0;
  free(vm->async_proc_pids);
  vm->async_proc_pids = NULL;
  vm->async_proc_count = 0;
  vm->async_proc_cap = 0;
  vm->async_driver = NULL;
}

void tj_vm_async_after_fork(VM *vm) {
  tj_vm_async_destroy(vm);
  if (vm) {
    vm->async_seq = 0;
  }
}

static TjValue vm_async_await_fiber(VM *vm, TjFiber *target,
                                    uint32_t target_index) {
  if (!target || target->state == TJ_FIBER_DEAD) {
    vm_fail(vm, "awaited coroutine is invalid");
  }
  if (target == vm->current) {
    vm_fail(vm, "a coroutine cannot await itself");
  }
  if (target->state != TJ_FIBER_DONE) {
    vm_async_ensure_target(vm, target);
    if (!tj_vm_async_context(vm)) {
      TjFiber *prev = vm->async_driver;
      vm->async_driver = vm->current;
      bool timed_out = false;
      vm_async_drive(vm, target, NULL, 0u, false, 0, &timed_out);
      vm->async_driver = prev;
    } else {
      vm_async_checkpoint(vm);
      TjFiber *cur = vm->current;
      vm_async_set_wait_targets(vm, cur, &target_index, 1u, false, 0);
      cur->state = TJ_FIBER_WAIT_TASK;
      TjFiber *caller = cur->caller;
      if (!caller) {
        vm_fail(vm, "async task has no scheduler");
      }
      vm_switch_to(vm, caller);
      vm_async_clear_wait(cur);
    }
  }
  return vm_async_fiber_result(vm, target);
}

static TjValue builtin_await(VM *vm, uint32_t arg_base) {
  vm_async_checkpoint(vm);
  TjValue value = vm->stack[arg_base];
  TjValue pthread_result = TJ_NIL;
  if (pthread_try_join_value(vm, value, &pthread_result)) {
    return pthread_result;
  }
  uint32_t index = 0;
  if (!heap_fiber_view(vm, value, &index)) {
    return value;
  }
  if (index >= vm->nfibers) {
    vm_fail(vm, "awaited coroutine is invalid");
  }
  return vm_async_await_fiber(vm, vm->fibers[index], index);
}

static TjValue builtin_spawn(VM *vm, uint32_t arg_base) {
  TjValue fn = vm->stack[arg_base];
  TjValue args_array = vm->stack[arg_base + 1u];
  uint32_t fid = 0;
  uint32_t env_count = 0;
  TjValue *env = NULL;
  if (!heap_closure_view(vm, fn, &fid, &env_count, &env)) {
    vm_fail(vm, "spawn expects a function value");
  }
  (void)env_count;
  (void)env;
  if (fid >= TJ_BUILTIN_BASE) {
    vm_fail(vm, "cannot spawn a builtin function");
  }
  uint32_t argc = heap_array_len(vm, args_array);
  TjValue *items = heap_array_data(vm, args_array);
  return vm_new_fiber(vm, fid, fn, argc, items, true);
}

static uint64_t vm_arg_ms(VM *vm, TjValue value, const char *what) {
  int kind = value_num_kind(vm, value);
  if (kind == NUM_NONE || num_is_float(kind)) {
    vm_fail(vm, "%s expects an integer", what);
  }
  __int128 iv = numeric_get_int(vm, value, kind);
  if (iv < 0) {
    iv = 0;
  }
  if (iv > (__int128)4000000000000LL) {
    iv = (__int128)4000000000000LL;
  }
  return (uint64_t)iv;
}

static TjFiber *vm_async_task_arg(VM *vm, TjValue value,
                                  const char *what) {
  uint32_t idx = 0;
  if (!heap_fiber_view(vm, value, &idx) || idx >= vm->nfibers ||
      !vm->fibers[idx] || vm->fibers[idx]->state == TJ_FIBER_DEAD) {
    vm_fail(vm, "%s expects a task handle", what);
  }
  return vm->fibers[idx];
}

static TjValue builtin_task_done(VM *vm, uint32_t arg_base) {
  TjFiber *f =
      vm_async_task_arg(vm, vm->stack[arg_base], "task_done");
  return bool_value(f->state == TJ_FIBER_DONE ||
                    f->state == TJ_FIBER_DEAD);
}

static bool vm_async_cancel_fiber(VM *vm, TjFiber *f,
                                  const char *reason) {
  if (!f || f->state == TJ_FIBER_DONE || f->state == TJ_FIBER_DEAD) {
    return false;
  }
  if (f == vm->current) {
    f->cancelled = true;
    f->cancel_requested = true;
    return true;
  }
  uint32_t *stack = NULL;
  uint8_t *seen = NULL;
  uint32_t sp = 0;
  if (vm->nfibers) {
    stack = malloc((size_t)vm->nfibers * sizeof(uint32_t));
    seen = calloc((size_t)vm->nfibers, 1u);
    if (stack && seen) {
      stack[sp++] = f->index;
      seen[f->index] = 1u;
    } else {
      free(stack);
      free(seen);
      stack = NULL;
      seen = NULL;
    }
  }
  /*
   * Structured cancellation: cancelling a task also cancels tasks created
   * by it (child tasks), iteratively so deep await chains do not leak
   * pending timers or fds.
   */
  bool fallback_root = stack == NULL;
  while (sp > 0 || fallback_root) {
    uint32_t idx;
    if (fallback_root) {
      fallback_root = false;
      idx = f->index;
    } else {
      idx = stack[--sp];
    }
    TjFiber *g = idx < vm->nfibers ? vm->fibers[idx] : NULL;
    if (!g || g->state == TJ_FIBER_DONE ||
        g->state == TJ_FIBER_DEAD) {
      continue;
    }
    if (g == vm->current) {
      g->cancelled = true;
      g->cancel_requested = true;
      continue;
    }
    if (stack && seen) {
      for (uint32_t i = 0; i < g->wait_ntargets; i++) {
        uint32_t ti = g->wait_targets[i];
        if (ti < vm->nfibers && !seen[ti]) {
          seen[ti] = 1u;
          stack[sp++] = ti;
        }
      }
    }
    g->cancelled = true;
    g->failed = true;
    g->error_observed = false;
    g->has_error_value = false;
    snprintf(g->error, sizeof(g->error), "%s",
             reason ? reason : "task cancelled");
    g->result = TJ_NIL;
    g->state = TJ_FIBER_DONE;
    g->finish_seq = ++vm->async_seq;
    if (g->restore_fd >= 0 && g->restore_flags >= 0) {
      (void)fcntl(g->restore_fd, F_SETFL, g->restore_flags);
    }
    g->restore_fd = -1;
    g->restore_flags = -1;
    vm_async_recompute_fiber_watches(vm, g);
    vm_async_clear_wait(g);
    fiber_release_runtime(g);
    if (stack && seen) {
      for (uint32_t i = 0; i < vm->nfibers; i++) {
        TjFiber *child = vm->fibers[i];
        if (child && child->parent_index == idx &&
            child->state != TJ_FIBER_DONE &&
            child->state != TJ_FIBER_DEAD && !seen[i]) {
          seen[i] = 1u;
          stack[sp++] = i;
        }
      }
    }
  }
  free(stack);
  free(seen);
  vm_async_notify_waiters(vm);
  return true;
}

static TjValue builtin_task_cancel(VM *vm, uint32_t arg_base) {
  TjFiber *f =
      vm_async_task_arg(vm, vm->stack[arg_base], "task_cancel");
  return bool_value(vm_async_cancel_fiber(vm, f, "task cancelled"));
}

static uint32_t vm_async_collect_tasks(VM *vm, TjValue seq,
                                       const char *what,
                                       uint32_t **out_idx) {
  if (heap_kind_of(vm, seq) != HJ_ARRAY) {
    vm_fail(vm, "%s expects an array of task handles", what);
  }
  uint32_t n = heap_array_len(vm, seq);
  TjValue *items = heap_array_data(vm, seq);
  uint32_t *idxs = n ? malloc((size_t)n * sizeof(uint32_t)) : NULL;
  if (n && !idxs) {
    vm_fail(vm, "out of memory collecting async tasks");
  }
  for (uint32_t i = 0; i < n; i++) {
    uint32_t idx = 0;
    if (!heap_fiber_view(vm, items[i], &idx) || idx >= vm->nfibers ||
        !vm->fibers[idx] || vm->fibers[idx]->state == TJ_FIBER_DEAD) {
      free(idxs);
      vm_fail(vm, "%s expects task handles", what);
    }
    TjFiber *f = vm->fibers[idx];
    if (f == vm->current) {
      free(idxs);
      vm_fail(vm, "a task cannot await itself");
    }
    if (f->state != TJ_FIBER_DONE) {
      f->scheduled = true;
      if (f->state == TJ_FIBER_SUSPENDED) {
        f->state = TJ_FIBER_READY;
      }
      if (f->state == TJ_FIBER_READY && !f->async_queued) {
        vm_async_enqueue(vm, f);
      }
    }
    idxs[i] = idx;
  }
  *out_idx = idxs;
  return n;
}

static TjFiber *vm_async_pick_done(VM *vm, const uint32_t *idxs,
                                   uint32_t n) {
  TjFiber *best = NULL;
  for (uint32_t i = 0; i < n; i++) {
    uint32_t idx = idxs[i];
    TjFiber *f = idx < vm->nfibers ? vm->fibers[idx] : NULL;
    if (!f || (f->state != TJ_FIBER_DONE &&
               f->state != TJ_FIBER_DEAD)) {
      continue;
    }
    if (!best || f->finish_seq < best->finish_seq) {
      best = f;
    }
  }
  return best;
}

static TjValue builtin_await_all(VM *vm, uint32_t arg_base) {
  uint32_t *idxs = NULL;
  uint32_t n = vm_async_collect_tasks(vm, vm->stack[arg_base],
                                      "await_all", &idxs);
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + n);
  uint32_t base = save;
  for (uint32_t i = 0; i < n; i++) {
    vm->stack[base + i] = TJ_NIL;
  }
  vm->sp = base + n;
  for (uint32_t i = 0; i < n; i++) {
    uint32_t idx = idxs[i];
    TjFiber *f = idx < vm->nfibers ? vm->fibers[idx] : NULL;
    if (!f) {
      vm->sp = save;
      free(idxs);
      vm_fail(vm, "awaited task is no longer valid");
    }
    vm->stack[base + i] = vm_async_await_fiber(vm, f, idx);
  }
  TjValue out = heap_make_array_from_stack(vm, base, n);
  vm->sp = save;
  free(idxs);
  return out;
}

static TjValue builtin_await_any(VM *vm, uint32_t arg_base) {
  uint32_t *idxs = NULL;
  uint32_t n = vm_async_collect_tasks(vm, vm->stack[arg_base],
                                      "await_any", &idxs);
  if (n == 0) {
    free(idxs);
    vm_fail(vm, "await_any expects at least one task");
  }
  TjFiber *done = vm_async_pick_done(vm, idxs, n);
  if (!done) {
    if (tj_vm_async_context(vm)) {
      vm_async_checkpoint(vm);
      TjFiber *cur = vm->current;
      vm_async_set_wait_targets(vm, cur, idxs, n, false, 0);
      cur->state = TJ_FIBER_WAIT_TASK;
      TjFiber *caller = cur->caller;
      if (!caller) {
        free(idxs);
        vm_fail(vm, "async task has no scheduler");
      }
      vm_switch_to(vm, caller);
      vm_async_clear_wait(cur);
    } else {
      TjFiber *prev = vm->async_driver;
      vm->async_driver = vm->current;
      bool timed_out = false;
      vm_async_drive(vm, NULL, idxs, n, false, 0, &timed_out);
      vm->async_driver = prev;
    }
    done = vm_async_pick_done(vm, idxs, n);
  }
  free(idxs);
  if (!done) {
    vm_fail(vm, "await_any finished without a completed task");
  }
  return vm_async_fiber_result(vm, done);
}

static TjValue builtin_await_timeout(VM *vm, uint32_t arg_base) {
  TjValue value = vm->stack[arg_base];
  uint64_t ms =
      vm_arg_ms(vm, vm->stack[arg_base + 1u], "await_timeout");
  uint32_t idx = 0;
  if (!heap_fiber_view(vm, value, &idx)) {
    return value;
  }
  if (idx >= vm->nfibers || !vm->fibers[idx] ||
      vm->fibers[idx]->state == TJ_FIBER_DEAD) {
    vm_fail(vm, "awaited coroutine is invalid");
  }
  TjFiber *target = vm->fibers[idx];
  if (target == vm->current) {
    vm_fail(vm, "a coroutine cannot await itself");
  }
  if (target->state != TJ_FIBER_DONE) {
    vm_async_ensure_target(vm, target);
    uint64_t deadline = vm_deadline_after_ms(ms);
    if (tj_vm_async_context(vm)) {
      vm_async_checkpoint(vm);
      TjFiber *cur = vm->current;
      vm_async_set_wait_targets(vm, cur, &idx, 1u, true, deadline);
      cur->state = TJ_FIBER_WAIT_TASK;
      TjFiber *caller = cur->caller;
      if (!caller) {
        vm_fail(vm, "async task has no scheduler");
      }
      vm_switch_to(vm, caller);
      bool timed_out = cur->wait_timed_out;
      vm_async_clear_wait(cur);
      if (target->state != TJ_FIBER_DONE && timed_out) {
        (void)vm_async_cancel_fiber(vm, target, "task timed out");
        vm_throw_value(
            vm, heap_make_string(vm, (const uint8_t *)"await timeout", 13u));
      }
    } else {
      TjFiber *prev = vm->async_driver;
      vm->async_driver = vm->current;
      bool timed_out = false;
      vm_async_drive(vm, target, NULL, 0u, true, deadline, &timed_out);
      vm->async_driver = prev;
      if (target->state != TJ_FIBER_DONE) {
        (void)vm_async_cancel_fiber(vm, target, "task timed out");
        vm_throw_value(
            vm, heap_make_string(vm, (const uint8_t *)"await timeout", 13u));
      }
    }
  }
  return vm_async_fiber_result(vm, target);
}

static TjValue builtin_run_event_loop(VM *vm, uint32_t arg_base,
                                      uint32_t argc) {
  bool has_timeout = argc >= 1u;
  uint64_t ms = has_timeout
                    ? vm_arg_ms(vm, vm->stack[arg_base],
                                "run_event_loop")
                    : 0;
  int completed = tj_vm_async_drain(vm, has_timeout, ms);
  return tj_make_int(completed);
}

static TjValue builtin_sleep_async(VM *vm, uint32_t arg_base) {
  uint64_t ms = vm_arg_ms(vm, vm->stack[arg_base], "sleep_async");
  tj_vm_async_sleep_drive(vm, ms);
  return TJ_NIL;
}

static TjValue builtin_async_pending(VM *vm) {
  uint32_t n = 0;
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    TjFiber *f = vm->fibers[i];
    if (!f || f->is_main || f->state == TJ_FIBER_DONE ||
        f->state == TJ_FIBER_DEAD) {
      continue;
    }
    if (f->state == TJ_FIBER_WAIT_TASK ||
        f->state == TJ_FIBER_WAIT_TIMER ||
        f->state == TJ_FIBER_WAIT_FD || f->scheduled) {
      n++;
    }
  }
  return tj_make_int((int32_t)(n > (uint32_t)TJ_INT_MAX ? TJ_INT_MAX : n));
}

/* ========================================================================= */
/* Builtins                                                                  */
/* ========================================================================= */

static const char *value_type_cstr(VM *vm, TjValue v) {
  switch (tj_tag(v)) {
    case TJ_TAG_INT: return "int";
    case TJ_TAG_SMALL_INT:
      return numeric_kind_name(small_kind_from_sub(tj_small_subkind(v)));
    case TJ_TAG_SPECIAL:
      if (v == TJ_NIL) return "nil";
      if (v == TJ_TRUE || v == TJ_FALSE) return "bool";
      if (v == TJ_MISSING) return "missing";
      return "invalid";
    case TJ_TAG_HEAP: {
      int kind = heap_kind_of(vm, v);
      if (kind == HJ_STRING) return "string";
      if (kind == HJ_ARRAY) return "array";
      if (kind == HJ_TYPED_ARRAY) {
        if (heap_raw_ptr_view(vm, v, NULL, NULL)) {
          return "raw_ptr";
        }
        if (heap_raw_slice_view(vm, v, NULL, NULL, NULL)) {
          return "raw_slice";
        }
        TjNumKind ek = NUM_NONE;
        if (heap_typed_array_view(vm, v, &ek, NULL, NULL)) {
          return typed_array_type_name(ek);
        }
        return "typed_array";
      }
      if (kind == HJ_OBJECT) return "object";
      if (kind == HJ_MAP) return "object";
      if (kind == HJ_CLOSURE) return "function";
      if (kind == HJ_REGEX) return "regex";
      if (kind == HJ_FIBER) return "coroutine";
      if (kind == HJ_CSTRUCT) return "struct";
      int nk = num_kind_from_heap((uint32_t)kind);
      if (nk != NUM_NONE) return numeric_kind_name(nk);
      return "invalid";
    }
    default:
      return "invalid";
  }
}

static void print_escaped_string(FILE *out, const uint8_t *bytes,
                                 uint32_t len) {
  fputc('"', out);
  for (uint32_t i = 0; i < len; i++) {
    uint8_t c = bytes[i];
    switch (c) {
      case '"': fputs("\\\"", out); break;
      case '\\': fputs("\\\\", out); break;
      case '\n': fputs("\\n", out); break;
      case '\r': fputs("\\r", out); break;
      case '\t': fputs("\\t", out); break;
      default:
        if (c >= 32 && c < 127) {
          fputc(c, out);
        } else {
          fprintf(out, "\\x%02x", c);
        }
    }
  }
  fputc('"', out);
}

void vm_print_value(FILE *out, VM *vm, TjValue value, bool quoted,
                    uint32_t depth) {
  if (value == TJ_NIL) {
    fputs("nil", out);
    return;
  }
  if (value == TJ_TRUE) {
    fputs("true", out);
    return;
  }
  if (value == TJ_FALSE) {
    fputs("false", out);
    return;
  }
  if (value == TJ_MISSING) {
    fputs("<missing>", out);
    return;
  }
  if (tj_is_int(value)) {
    fprintf(out, "%d", tj_as_int(value));
    return;
  }
  int nk = value_num_kind(vm, value);
  if (nk != NUM_NONE) {
    char buf[64];
    if (numeric_format(vm, value, buf, sizeof(buf))) {
      fputs(buf, out);
    }
    return;
  }
  if (!tj_is_heap(value)) {
    fputs("<invalid>", out);
    return;
  }
  int kind = heap_kind_of(vm, value);
  if (kind == HJ_STRING) {
    const uint8_t *bytes = NULL;
    uint32_t len = 0;
    heap_string_view(vm, value, &bytes, &len);
    if (quoted) {
      print_escaped_string(out, bytes, len);
    } else if (len) {
      fwrite(bytes, 1, len, out);
    }
    return;
  }
  if (kind == HJ_ARRAY) {
    uint32_t len = heap_array_len(vm, value);
    if (depth >= 8u) {
      fprintf(out, "[...:%u]", len);
      return;
    }
    TjValue *items = heap_array_data(vm, value);
    fputc('[', out);
    for (uint32_t i = 0; i < len; i++) {
      if (i) {
        fputs(", ", out);
      }
      vm_print_value(out, vm, items[i], true, depth + 1u);
    }
    fputc(']', out);
    return;
  }
  if (kind == HJ_TYPED_ARRAY) {
    TjNumKind rk = NUM_NONE;
    uintptr_t raddr = 0;
    uint32_t rlen = 0;
    if (heap_raw_ptr_view(vm, value, &rk, &raddr)) {
      fprintf(out, "<raw_ptr<%s>:0x%llx>", numeric_kind_name((int)rk),
              (unsigned long long)(uint64_t)raddr);
      return;
    }
    if (heap_raw_slice_view(vm, value, &rk, &raddr, &rlen)) {
      fprintf(out, "<raw_slice<%s>:0x%llx, len=%u>",
              numeric_kind_name((int)rk),
              (unsigned long long)(uint64_t)raddr, rlen);
      return;
    }
    TjNumKind ek;
    uint32_t len = 0;
    if (!heap_typed_array_view(vm, value, &ek, &len, NULL)) {
      fputs("<invalid>", out);
      return;
    }
    if (depth >= 8u) {
      fprintf(out, "[...:%u]", len);
      return;
    }
    uint32_t save = vm->sp;
    vm_ensure_stack(vm, save + 1u);
    vm->stack[save] = value;
    vm->sp = save + 1u;
    fputc('[', out);
    for (uint32_t i = 0; i < len; i++) {
      if (i) {
        fputs(", ", out);
      }
      TjValue arr = vm->stack[save];
      TjNumKind k2;
      uint32_t len2 = 0;
      uint8_t *data = NULL;
      heap_typed_array_view(vm, arr, &k2, &len2, &data);
      TjValue elem = typed_data_make_value(vm, k2, data, i);
      vm_print_value(out, vm, elem, true, depth + 1u);
    }
    vm->sp = save;
    fputc(']', out);
    return;
  }
  if (kind == HJ_OBJECT) {
    uint32_t len = heap_object_len(vm, value);
    if (depth >= 8u) {
      fprintf(out, "{...:%u}", len);
      return;
    }
    fputc('{', out);
    uint32_t vcount = 0;
    TjValue *vals = heap_object_values(vm, value, &vcount);
    for (uint32_t i = 0; i < len; i++) {
      if (i) {
        fputs(", ", out);
      }
      uint32_t key = heap_object_key_at(vm, value, i);
      TjValue val = vals[i];
      if (key < vm->prog->nkeys) {
        TjKey *k = &vm->prog->keys[key];
        fwrite(vm->prog->names + k->off, 1, k->len, out);
      } else {
        fprintf(out, "?%u", key);
      }
      fputs(": ", out);
      vm_print_value(out, vm, val, true, depth + 1u);
    }
    fputc('}', out);
    return;
  }
  if (kind == HJ_MAP) {
    uint32_t len = 0;
    TjValue *pairs = NULL;
    heap_map_view(vm, value, &len, &pairs);
    if (depth >= 8u) {
      fprintf(out, "{...:%u}", len);
      return;
    }
    fputc('{', out);
    for (uint32_t i = 0; i < len; i++) {
      if (i) {
        fputs(", ", out);
      }
      vm_print_value(out, vm, pairs[i * 2u], true, depth + 1u);
      fputs(": ", out);
      vm_print_value(out, vm, pairs[i * 2u + 1u], true, depth + 1u);
    }
    fputc('}', out);
    return;
  }
  if (kind == HJ_CLOSURE) {
    fputs("<function>", out);
    return;
  }
  if (kind == HJ_CSTRUCT) {
    uint32_t sid = hj_count(vm->heap[tj_heap_cell(value)]);
    const char *sn = NULL;
    uint32_t snlen = 0;
    if (ffi_struct_name(vm, sid, &sn, &snlen)) {
      fputs("<struct ", out);
      fwrite(sn, 1, snlen, out);
      fputc('>', out);
    } else {
      fputs("<struct>", out);
    }
    return;
  }
  if (kind == HJ_REGEX) {
    const uint8_t *pat = NULL;
    uint32_t plen = 0;
    uint32_t flags = 0;
    heap_regex_view(vm, value, &pat, &plen, &flags);
    fputc('/', out);
    if (plen) {
      fwrite(pat, 1, plen, out);
    }
    fputc('/', out);
    if (flags & 1u) fputc('i', out);
    if (flags & 2u) fputc('g', out);
    if (flags & 4u) fputc('m', out);
    return;
  }
  if (kind == HJ_FIBER) {
    fputs("<coroutine>", out);
    return;
  }
  fputs("<invalid>", out);
}

static TjValue builtin_str(VM *vm, TjValue value) {
  if (heap_kind_of(vm, value) == HJ_STRING) {
    return value;
  }
  char buf[64];
  int n = 0;
  if (value_num_kind(vm, value) != NUM_NONE) {
    if (!numeric_format(vm, value, buf, sizeof(buf))) {
      n = snprintf(buf, sizeof(buf), "<invalid>");
    } else {
      n = (int)strlen(buf);
    }
  } else if (value == TJ_NIL) {
    n = snprintf(buf, sizeof(buf), "nil");
  } else if (value == TJ_TRUE) {
    n = snprintf(buf, sizeof(buf), "true");
  } else if (value == TJ_FALSE) {
    n = snprintf(buf, sizeof(buf), "false");
  } else {
    int kind = heap_kind_of(vm, value);
    if (kind == HJ_ARRAY) {
      n = snprintf(buf, sizeof(buf), "<array:%u>", heap_array_len(vm, value));
    } else if (kind == HJ_TYPED_ARRAY) {
      TjNumKind rk = NUM_NONE;
      uintptr_t raddr = 0;
      uint32_t rlen = 0;
      if (heap_raw_ptr_view(vm, value, &rk, &raddr)) {
        n = snprintf(buf, sizeof(buf), "<raw_ptr<%s>>",
                     numeric_kind_name((int)rk));
      } else if (heap_raw_slice_view(vm, value, &rk, &raddr, &rlen)) {
        n = snprintf(buf, sizeof(buf), "<raw_slice<%s>:len=%u>",
                     numeric_kind_name((int)rk), rlen);
      } else {
        TjNumKind ek = NUM_NONE;
        uint32_t len = 0;
        heap_typed_array_view(vm, value, &ek, &len, NULL);
        n = snprintf(buf, sizeof(buf), "<%s:%u>",
                     typed_array_type_name(ek), len);
      }
    } else if (kind == HJ_OBJECT) {
      n = snprintf(buf, sizeof(buf), "<object:%u>",
                   heap_object_len(vm, value));
    } else if (kind == HJ_MAP) {
      uint32_t pairs = 0;
      heap_map_view(vm, value, &pairs, NULL);
      n = snprintf(buf, sizeof(buf), "<object:%u>", pairs);
    } else if (kind == HJ_CLOSURE) {
      n = snprintf(buf, sizeof(buf), "<function>");
    } else if (kind == HJ_REGEX) {
      n = snprintf(buf, sizeof(buf), "<regex>");
    } else if (kind == HJ_FIBER) {
      n = snprintf(buf, sizeof(buf), "<coroutine>");
    } else if (kind == HJ_CSTRUCT) {
      uint32_t sid = hj_count(vm->heap[tj_heap_cell(value)]);
      const char *sn = NULL;
      uint32_t snlen = 0;
      if (ffi_struct_name(vm, sid, &sn, &snlen)) {
        n = snprintf(buf, sizeof(buf), "<struct %.*s>",
                     (int)(snlen > 40u ? 40u : snlen), sn);
      } else {
        n = snprintf(buf, sizeof(buf), "<struct>");
      }
    } else {
      n = snprintf(buf, sizeof(buf), "<invalid>");
    }
  }
  return heap_make_string(vm, (const uint8_t *)buf, (uint32_t)n);
}

static TjValue builtin_append(VM *vm, uint32_t arg_base) {
  TjValue first = vm->stack[arg_base];
  if (heap_kind_of(vm, first) == HJ_TYPED_ARRAY) {
    if (heap_is_raw_value(vm, first)) {
      vm_fail(vm, "append does not support raw memory");
    }
    TjNumKind kind;
    uint32_t old_len = 0;
    if (!heap_typed_array_view(vm, first, &kind, &old_len, NULL)) {
      vm_fail(vm, "internal error: bad typed array value");
    }
    if (old_len >= HJ_DATA_MASK - 1u) {
      vm_fail(vm, "typed array is too large");
    }
    TjValue target = heap_make_typed_array(vm, kind, old_len + 1u);
    TjValue arr = vm->stack[arg_base];
    TjValue val = vm->stack[arg_base + 1u];
    TjNumKind sk;
    uint32_t sc = 0;
    uint8_t *src_data = NULL;
    uint8_t *dst_data = NULL;
    TjNumKind dk;
    uint32_t dc = 0;
    heap_typed_array_view(vm, arr, &sk, &sc, &src_data);
    heap_typed_array_view(vm, target, &dk, &dc, &dst_data);
    uint32_t es = hj_typed_elem_size((uint32_t)sk);
    if (old_len) {
      memcpy(dst_data, src_data, (size_t)old_len * es);
    }
    typed_data_write_value(vm, dst_data, old_len, dk, val,
                           "typed array assignment");
    return target;
  }
  uint32_t old_len = heap_array_len(vm, vm->stack[arg_base]);
  if (old_len >= HJ_DATA_MASK - 1u) {
    vm_fail(vm, "array is too large");
  }
  uint32_t new_len = old_len + 1u;
  uint32_t words = hj_array_words(new_len);
  uint32_t cell = heap_alloc_words(vm, words);

  /* heap_alloc_words may have moved both arguments on the value stack. */
  TjValue arr = vm->stack[arg_base];
  TjValue val = vm->stack[arg_base + 1u];
  vm->heap[cell] = ((uint32_t)HJ_ARRAY << HJ_KIND_SHIFT) | new_len;
  TjValue *dst = vm->heap + cell + 1u;
  if (old_len) {
    TjValue *src = heap_array_data(vm, arr);
    memcpy(dst, src, (size_t)old_len * sizeof(TjValue));
  }
  dst[old_len] = val;
  return tj_make_heap_ref(cell);
}

static int32_t builtin_int_arg(VM *vm, uint32_t arg_base, uint32_t index,
                               const char *name) {
  return vm_to_i32(vm, vm->stack[arg_base + index], name);
}

static TjValue builtin_array(VM *vm, uint32_t arg_base) {
  int32_t count = builtin_int_arg(vm, arg_base, 0, "array");
  if (count < 0 || (uint32_t)count > HJ_DATA_MASK - 1u) {
    vm_fail(vm, "array() size out of range");
  }
  uint32_t words = hj_array_words((uint32_t)count);
  uint32_t cell = heap_alloc_words(vm, words);
  TjValue fill = vm->stack[arg_base + 1u];
  vm->heap[cell] = ((uint32_t)HJ_ARRAY << HJ_KIND_SHIFT) | (uint32_t)count;
  TjValue *data = vm->heap + cell + 1u;
  for (uint32_t i = 0; i < (uint32_t)count; i++) {
    data[i] = fill;
  }
  return tj_make_heap_ref(cell);
}

static TjNumKind typed_array_builtin_kind(uint32_t bid) {
  switch (bid) {
    case BI_INT_ARRAY: return NUM_INT29;
    case BI_I8_ARRAY:
    case BI_INT8_ARRAY: return NUM_I8;
    case BI_I16_ARRAY:
    case BI_INT16_ARRAY: return NUM_I16;
    case BI_I32_ARRAY:
    case BI_INT32_ARRAY: return NUM_I32;
    case BI_I64_ARRAY:
    case BI_INT64_ARRAY: return NUM_I64;
    case BI_U8_ARRAY:
    case BI_BYTE_ARRAY:
    case BI_UINT8_ARRAY: return NUM_U8;
    case BI_U16_ARRAY:
    case BI_UINT16_ARRAY: return NUM_U16;
    case BI_U32_ARRAY:
    case BI_UINT_ARRAY:
    case BI_UINT32_ARRAY: return NUM_U32;
    case BI_U64_ARRAY:
    case BI_UINT64_ARRAY: return NUM_U64;
    case BI_F32_ARRAY:
    case BI_FLOAT32_ARRAY: return NUM_F32;
    case BI_F64_ARRAY:
    case BI_FLOAT_ARRAY:
    case BI_DOUBLE_ARRAY:
    case BI_FLOAT64_ARRAY: return NUM_F64;
    default: return NUM_NONE;
  }
}

static TjValue builtin_typed_array(VM *vm, uint32_t bid, uint32_t arg_base,
                                   uint32_t argc) {
  TjNumKind kind = typed_array_builtin_kind(bid);
  if (kind == NUM_NONE) {
    vm_fail(vm, "internal error: bad typed array builtin");
  }
  TjValue first = vm->stack[arg_base];
  int fk = heap_kind_of(vm, first);
  bool copy_init = false;
  uint32_t count = 0;
  if (fk == HJ_ARRAY) {
    count = heap_array_len(vm, first);
    copy_init = true;
  } else if (fk == HJ_TYPED_ARRAY) {
    if (!heap_typed_array_view(vm, first, NULL, &count, NULL)) {
      vm_fail(vm, "internal error: bad typed array source");
    }
    copy_init = true;
  } else if (fk == HJ_STRING) {
    heap_string_view(vm, first, NULL, &count);
    copy_init = true;
  } else {
    int32_t n = builtin_int_arg(vm, arg_base, 0, "typed array");
    if (n < 0) {
      vm_fail(vm, "typed array size out of range");
    }
    count = (uint32_t)n;
  }
  if (copy_init && argc > 1u) {
    vm_fail(vm, "typed array copy initializer takes one argument");
  }

  TjValue target = heap_make_typed_array(vm, kind, count);
  TjNumKind dst_kind;
  uint32_t dst_count = 0;
  uint8_t *dst_data = NULL;
  heap_typed_array_view(vm, target, &dst_kind, &dst_count, &dst_data);

  if (copy_init) {
    TjValue src = vm->stack[arg_base];
    fk = heap_kind_of(vm, src);
    if (fk == HJ_TYPED_ARRAY) {
      TjNumKind src_kind;
      uint32_t src_count = 0;
      uint8_t *src_data = NULL;
      heap_typed_array_view(vm, src, &src_kind, &src_count, &src_data);
      for (uint32_t i = 0; i < src_count; i++) {
        typed_data_copy_element(vm, dst_data, dst_kind, i, src_data,
                                src_kind, i);
      }
      return target;
    }
    if (fk == HJ_ARRAY) {
      for (uint32_t i = 0; i < count; i++) {
        TjValue v = heap_array_data(vm, src)[i];
        typed_data_write_value(vm, dst_data, i, dst_kind, v,
                               "typed array copy");
      }
      return target;
    }
    if (fk == HJ_STRING) {
      const uint8_t *bytes = NULL;
      uint32_t slen = 0;
      heap_string_view(vm, src, &bytes, &slen);
      for (uint32_t i = 0; i < slen; i++) {
        typed_data_write_int_value(vm, dst_data, i, dst_kind,
                                   (__int128)bytes[i]);
      }
      return target;
    }
    vm_fail(vm, "typed array initializer must be an array, typed array, or string");
  }

  if (argc >= 2u) {
    TjValue fill = vm->stack[arg_base + 1u];
    uint32_t es = hj_typed_elem_size((uint32_t)dst_kind);
    uint8_t pat[8];
    memset(pat, 0, sizeof(pat));
    typed_data_write_value(vm, pat, 0, dst_kind, fill, "typed array fill");
    bool zero = true;
    for (uint32_t j = 0; j < es; j++) {
      if (pat[j] != 0) {
        zero = false;
        break;
      }
    }
    if (!zero) {
      for (uint32_t i = 0; i < dst_count; i++) {
        memcpy(dst_data + (size_t)i * es, pat, es);
      }
    }
  }
  return target;
}

static TjValue builtin_char_code(VM *vm, uint32_t arg_base) {
  const uint8_t *bytes = NULL;
  uint32_t len = 0;
  if (!heap_string_view(vm, vm->stack[arg_base], &bytes, &len)) {
    vm_fail(vm, "char_code() expects a string");
  }
  int32_t index = builtin_int_arg(vm, arg_base, 1, "char_code");
  if (index < 0 || (uint32_t)index >= len) {
    return tj_make_int(-1);
  }
  return tj_make_int(bytes[index]);
}

static TjValue builtin_str_slice(VM *vm, uint32_t arg_base) {
  const uint8_t *bytes = NULL;
  uint32_t len = 0;
  if (!heap_string_view(vm, vm->stack[arg_base], &bytes, &len)) {
    vm_fail(vm, "str_slice() expects a string");
  }
  int32_t start = builtin_int_arg(vm, arg_base, 1, "str_slice");
  int32_t count = builtin_int_arg(vm, arg_base, 2, "str_slice");
  if (start < 0) start = 0;
  if ((uint32_t)start > len) start = (int32_t)len;
  if (count < 0) count = 0;
  if ((uint64_t)(uint32_t)start + (uint32_t)count > len) {
    count = (int32_t)(len - (uint32_t)start);
  }
  uint8_t small[256];
  uint8_t *tmp = small;
  if ((uint32_t)count > sizeof(small)) {
    tmp = malloc((size_t)count);
    if (!tmp) {
      vm_fail(vm, "out of memory in str_slice");
    }
  }
  if (count) {
    memcpy(tmp, bytes + start, (size_t)count);
  }
  TjValue result = heap_make_string(vm, tmp, (uint32_t)count);
  if (tmp != small) {
    free(tmp);
  }
  return result;
}

static TjValue builtin_str_find(VM *vm, uint32_t arg_base) {
  const uint8_t *hay = NULL;
  const uint8_t *needle = NULL;
  uint32_t hlen = 0;
  uint32_t nlen = 0;
  if (!heap_string_view(vm, vm->stack[arg_base], &hay, &hlen) ||
      !heap_string_view(vm, vm->stack[arg_base + 1u], &needle, &nlen)) {
    vm_fail(vm, "str_find() expects two strings");
  }
  int32_t start = builtin_int_arg(vm, arg_base, 2, "str_find");
  if (start < 0) start = 0;
  if ((uint32_t)start > hlen) {
    return tj_make_int(-1);
  }
  if (nlen == 0) {
    return tj_make_int(start);
  }
  uint32_t pos = (uint32_t)start;
  while (pos + nlen <= hlen) {
    if (memcmp(hay + pos, needle, nlen) == 0) {
      return tj_make_int((int32_t)pos);
    }
    pos++;
  }
  return tj_make_int(-1);
}

static TjValue builtin_str_count(VM *vm, uint32_t arg_base) {
  const uint8_t *hay = NULL;
  const uint8_t *needle = NULL;
  uint32_t hlen = 0;
  uint32_t nlen = 0;
  if (!heap_string_view(vm, vm->stack[arg_base], &hay, &hlen) ||
      !heap_string_view(vm, vm->stack[arg_base + 1u], &needle, &nlen)) {
    vm_fail(vm, "str_count() expects two strings");
  }
  if (nlen == 0 || nlen > hlen) {
    return tj_make_int(0);
  }
  uint32_t count = 0;
  uint32_t limit = hlen - nlen;
  for (uint32_t i = 0; i <= limit; i++) {
    if (memcmp(hay + i, needle, nlen) == 0) {
      count++;
    }
  }
  if (count <= (uint32_t)TJ_INT_MAX) {
    return tj_make_int((int32_t)count);
  }
  return heap_make_i32(vm, (int32_t)count);
}

static TjValue builtin_str_replace(VM *vm, uint32_t arg_base) {
  const uint8_t *hay = NULL;
  const uint8_t *from = NULL;
  const uint8_t *to = NULL;
  uint32_t hlen = 0;
  uint32_t flen = 0;
  uint32_t tlen = 0;
  if (!heap_string_view(vm, vm->stack[arg_base], &hay, &hlen) ||
      !heap_string_view(vm, vm->stack[arg_base + 1u], &from, &flen) ||
      !heap_string_view(vm, vm->stack[arg_base + 2u], &to, &tlen)) {
    vm_fail(vm, "str_replace() expects three strings");
  }
  if (flen == 0) {
    return vm->stack[arg_base];
  }
  uint32_t count = 0;
  for (uint32_t i = 0; i + flen <= hlen;) {
    if (memcmp(hay + i, from, flen) == 0) {
      count++;
      i += flen;
    } else {
      i++;
    }
  }
  if (count == 0) {
    return vm->stack[arg_base];
  }
  uint64_t new_len64 =
      (uint64_t)hlen - (uint64_t)count * flen + (uint64_t)count * tlen;
  if (new_len64 > HJ_DATA_MASK - 4u) {
    vm_fail(vm, "str_replace() result is too large");
  }
  uint32_t new_len = (uint32_t)new_len64;
  TjValue out = heap_make_string_uninit(vm, new_len);
  if (!heap_string_view(vm, vm->stack[arg_base], &hay, &hlen) ||
      !heap_string_view(vm, vm->stack[arg_base + 1u], &from, &flen) ||
      !heap_string_view(vm, vm->stack[arg_base + 2u], &to, &tlen)) {
    vm_fail(vm, "str_replace() input moved unexpectedly");
  }
  uint8_t *dst = (uint8_t *)(vm->heap + tj_heap_cell(out) + 1u);
  uint32_t di = 0;
  for (uint32_t i = 0; i < hlen;) {
    if (i + flen <= hlen && memcmp(hay + i, from, flen) == 0) {
      if (tlen) {
        memcpy(dst + di, to, tlen);
        di += tlen;
      }
      i += flen;
    } else {
      dst[di++] = hay[i++];
    }
  }
  return out;
}

static TjNumKind builtin_raw_kind_arg(VM *vm, uint32_t arg_base,
                                      uint32_t index, const char *what) {
  int32_t k = builtin_int_arg(vm, arg_base, index, what);
  if (k < (int32_t)NUM_INT29 || k > (int32_t)NUM_F64) {
    vm_fail(vm, "%s has an invalid element type", what);
  }
  return (TjNumKind)k;
}

static void *raw_map_alloc(size_t bytes) {
  void *mem =
      mmap(NULL, bytes, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) {
    return NULL;
  }
  pthread_mutex_lock(&g_raw_map_mu);
  if (g_raw_map_count == g_raw_map_cap) {
    uint32_t nc = g_raw_map_cap ? g_raw_map_cap * 2u : 4u;
    RawMapEntry *ne =
        realloc(g_raw_maps, (size_t)nc * sizeof(RawMapEntry));
    if (!ne) {
      pthread_mutex_unlock(&g_raw_map_mu);
      munmap(mem, bytes);
      return NULL;
    }
    g_raw_maps = ne;
    g_raw_map_cap = nc;
  }
  g_raw_maps[g_raw_map_count].ptr = mem;
  g_raw_maps[g_raw_map_count].bytes = bytes;
  g_raw_map_count++;
  pthread_mutex_unlock(&g_raw_map_mu);
  return mem;
}

static bool raw_map_free(void *addr) {
  if (!addr) {
    return false;
  }
  size_t bytes = 0;
  pthread_mutex_lock(&g_raw_map_mu);
  for (uint32_t i = 0; i < g_raw_map_count; i++) {
    if (g_raw_maps[i].ptr == addr) {
      bytes = g_raw_maps[i].bytes;
      g_raw_maps[i] = g_raw_maps[g_raw_map_count - 1u];
      g_raw_map_count--;
      if (g_raw_map_count == 0) {
        free(g_raw_maps);
        g_raw_maps = NULL;
        g_raw_map_cap = 0;
      }
      break;
    }
  }
  pthread_mutex_unlock(&g_raw_map_mu);
  if (bytes == 0) {
    return false;
  }
  (void)munmap(addr, bytes);
  return true;
}

static TjValue builtin_raw_alloc(VM *vm, uint32_t arg_base) {
  TjNumKind kind = builtin_raw_kind_arg(vm, arg_base, 0u, "raw_alloc");
  int32_t n = builtin_int_arg(vm, arg_base, 1u, "raw_alloc");
  if (n < 0) {
    vm_fail(vm, "raw_alloc count must be non-negative");
  }
  if ((uint32_t)n > HJ_DATA_MASK) {
    vm_fail(vm, "raw_alloc is too large");
  }
  uint32_t es = hj_typed_elem_size((uint32_t)kind);
  if (es == 0) {
    vm_fail(vm, "raw_alloc has an invalid element size");
  }
  TjValue out = heap_make_raw_slice(vm, kind, 0u, (uint32_t)n);
  size_t bytes = (size_t)(n ? (uint32_t)n : 1u) * es;
  void *mem;
  if (bytes >= RAW_MMAP_THRESHOLD) {
    mem = raw_map_alloc(bytes);
  } else {
    mem = calloc(1u, bytes);
  }
  if (!mem) {
    vm_fail(vm, "raw_alloc failed: %s", strerror(errno));
  }
  uint32_t cell = tj_heap_cell(out);
  uint64_t bits = (uint64_t)(uintptr_t)mem;
  vm->heap[cell + 2u] = (uint32_t)bits;
  vm->heap[cell + 3u] = (uint32_t)(bits >> 32);
  return out;
}

static TjValue builtin_raw_null(VM *vm, uint32_t arg_base) {
  TjNumKind kind = builtin_raw_kind_arg(vm, arg_base, 0u, "raw_null");
  return heap_make_raw_ptr(vm, kind, 0u);
}

static TjValue builtin_raw_ptr_of(VM *vm, uint32_t arg_base) {
  TjValue v = vm->stack[arg_base];
  TjNumKind kind = NUM_NONE;
  uintptr_t addr = 0;
  if (!heap_raw_slice_view(vm, v, &kind, &addr, NULL)) {
    vm_fail(vm, "raw_ptr_of expects a raw_slice");
  }
  return heap_make_raw_ptr(vm, kind, addr);
}

static TjValue builtin_raw_slice_of(VM *vm, uint32_t arg_base) {
  TjValue v = vm->stack[arg_base];
  TjNumKind kind = NUM_NONE;
  uintptr_t addr = 0;
  if (!heap_raw_ptr_view(vm, v, &kind, &addr)) {
    vm_fail(vm, "raw_slice_of expects a raw_ptr");
  }
  int32_t n = builtin_int_arg(vm, arg_base, 1u, "raw_slice_of");
  if (n < 0) {
    vm_fail(vm, "raw_slice_of length must be non-negative");
  }
  return heap_make_raw_slice(vm, kind, addr, (uint32_t)n);
}

static TjValue builtin_raw_free_memory(VM *vm, uint32_t arg_base) {
  TjValue v = vm->stack[arg_base];
  TjNumKind kind = NUM_NONE;
  uintptr_t addr = 0;
  bool is_slice = false;
  if (heap_raw_slice_view(vm, v, &kind, &addr, NULL)) {
    is_slice = true;
  } else if (!heap_raw_ptr_view(vm, v, &kind, &addr)) {
    vm_fail(vm, "raw_free_memory expects a raw_ptr or raw_slice");
  }
  if (addr != 0) {
    if (!raw_map_free((void *)addr)) {
      free((void *)addr);
    }
  }
  uint32_t cell = tj_heap_cell(v);
  vm->heap[cell + 2u] = 0;
  vm->heap[cell + 3u] = 0;
  if (is_slice) {
    vm->heap[cell] = ((uint32_t)HJ_TYPED_ARRAY << HJ_KIND_SHIFT) | 0u;
  }
  return TJ_NIL;
}

static TjValue builtin_raw_address(VM *vm, uint32_t arg_base) {
  TjValue v = vm->stack[arg_base];
  uintptr_t addr = 0;
  if (!heap_raw_ptr_view(vm, v, NULL, &addr) &&
      !heap_raw_slice_view(vm, v, NULL, &addr, NULL)) {
    vm_fail(vm, "raw_address expects a raw_ptr or raw_slice");
  }
  return heap_make_u64(vm, (uint64_t)addr);
}

static TjValue builtin_raw_ptr_from_address(VM *vm, uint32_t arg_base) {
  TjNumKind kind = builtin_raw_kind_arg(vm, arg_base, 0u,
                                        "raw_ptr_from_address");
  __int128 address =
      raw_integer_arg(vm, vm->stack[arg_base + 1u],
                      "raw_ptr_from_address address");
  if (address < 0 || address > (__int128)UINTPTR_MAX) {
    vm_fail(vm, "raw_ptr_from_address address is out of range");
  }
  return heap_make_raw_ptr(vm, kind, (uintptr_t)address);
}

static TjValue builtin_raw_slice_from_address(VM *vm, uint32_t arg_base) {
  TjNumKind kind = builtin_raw_kind_arg(vm, arg_base, 0u,
                                        "raw_slice_from_address");
  __int128 address =
      raw_integer_arg(vm, vm->stack[arg_base + 1u],
                      "raw_slice_from_address address");
  if (address < 0 || address > (__int128)UINTPTR_MAX) {
    vm_fail(vm, "raw_slice_from_address address is out of range");
  }
  int32_t n = builtin_int_arg(vm, arg_base, 2u,
                              "raw_slice_from_address");
  if (n < 0 || (uint32_t)n > HJ_DATA_MASK) {
    vm_fail(vm, "raw_slice_from_address length is out of range");
  }
  return heap_make_raw_slice(vm, kind, (uintptr_t)address, (uint32_t)n);
}

static TjValue builtin_seq_get(VM *vm, uint32_t arg_base) {
  TjValue seq = vm->stack[arg_base];
  TjValue idxv = vm->stack[arg_base + 1u];
  int kind = heap_kind_of(vm, seq);
  if (kind == HJ_ARRAY) {
    return tj_rt_getidx(vm, seq, idxv);
  }
  if (kind == HJ_TYPED_ARRAY) {
    if (heap_is_raw_value(vm, seq)) {
      TjNumKind rk = NUM_NONE;
      uint8_t *p = raw_mem_elem_ptr(vm, seq, idxv, &rk);
      return typed_data_make_value(vm, rk, p, 0u);
    }
    TjNumKind ek;
    uint32_t len = 0;
    uint8_t *data = NULL;
    heap_typed_array_view(vm, seq, &ek, &len, &data);
    int32_t idx = vm_to_i32(vm, idxv, "seq_get index");
    if (idx < 0 || (uint32_t)idx >= len) {
      vm_fail(vm, "seq_get index %d out of bounds (length %u)", idx, len);
    }
    return typed_data_make_value(vm, ek, data, (uint32_t)idx);
  }
  if (kind == HJ_STRING) {
    const uint8_t *bytes = NULL;
    uint32_t len = 0;
    heap_string_view(vm, seq, &bytes, &len);
    int32_t idx = vm_to_i32(vm, idxv, "seq_get index");
    if (idx < 0 || (uint32_t)idx >= len) {
      vm_fail(vm, "seq_get index %d out of bounds (length %u)", idx, len);
    }
    return heap_make_string(vm, bytes + idx, 1u);
  }
  if (kind == HJ_MAP) {
    uint32_t pairs = 0;
    TjValue *data = NULL;
    heap_map_view(vm, seq, &pairs, &data);
    int32_t idx = vm_to_i32(vm, idxv, "seq_get index");
    if (idx < 0 || (uint32_t)idx >= pairs) {
      vm_fail(vm, "seq_get index %d out of bounds (length %u)", idx, pairs);
    }
    return data[(uint32_t)idx * 2u];
  }
  vm_fail(vm, "seq_get expects an array or string");
}

static TjValue builtin_seq_get_opt(VM *vm, uint32_t arg_base) {
  TjValue seq = vm->stack[arg_base];
  TjValue idxv = vm->stack[arg_base + 1u];
  int32_t idx = vm_to_i32(vm, idxv, "seq_get_opt index");
  int kind = heap_kind_of(vm, seq);
  if (kind == HJ_ARRAY) {
    uint32_t len = heap_array_len(vm, seq);
    if (idx < 0 || (uint32_t)idx >= len) {
      return TJ_MISSING;
    }
    return heap_array_data(vm, seq)[idx];
  }
  if (kind == HJ_TYPED_ARRAY) {
    if (heap_is_raw_value(vm, seq)) {
      TjNumKind rk = NUM_NONE;
      uintptr_t addr = 0;
      uint32_t len = 0;
      if (heap_raw_slice_view(vm, seq, &rk, &addr, &len) &&
          (idx < 0 || (uint32_t)idx >= len)) {
        return TJ_MISSING;
      }
      uint8_t *p = raw_mem_elem_ptr(vm, seq, idxv, &rk);
      return typed_data_make_value(vm, rk, p, 0u);
    }
    TjNumKind ek;
    uint32_t len = 0;
    uint8_t *data = NULL;
    heap_typed_array_view(vm, seq, &ek, &len, &data);
    if (idx < 0 || (uint32_t)idx >= len) {
      return TJ_MISSING;
    }
    return typed_data_make_value(vm, ek, data, (uint32_t)idx);
  }
  if (kind == HJ_STRING) {
    const uint8_t *bytes = NULL;
    uint32_t len = 0;
    heap_string_view(vm, seq, &bytes, &len);
    if (idx < 0 || (uint32_t)idx >= len) {
      return TJ_MISSING;
    }
    return heap_make_string(vm, bytes + idx, 1u);
  }
  if (kind == HJ_MAP) {
    uint32_t pairs = 0;
    TjValue *data = NULL;
    heap_map_view(vm, seq, &pairs, &data);
    if (idx < 0 || (uint32_t)idx >= pairs) {
      return TJ_MISSING;
    }
    return data[(uint32_t)idx * 2u];
  }
  vm_fail(vm, "seq_get_opt expects an array or string");
}

static TjValue builtin_obj_get_opt(VM *vm, uint32_t arg_base) {
  TjValue obj = vm->stack[arg_base];
  int32_t key = builtin_int_arg(vm, arg_base, 1, "obj_get_opt");
  if (key < 0 || (uint32_t)key >= vm->prog->nkeys) {
    vm_fail(vm, "obj_get_opt internal key out of range");
  }
  TjKey *k = &vm->prog->keys[key];
  int kind = heap_kind_of(vm, obj);
  if (kind == HJ_OBJECT) {
    TjValue out = TJ_NIL;
    if (heap_object_get(vm, obj, (uint32_t)key, &out)) {
      return out;
    }
    return TJ_MISSING;
  }
  if (kind == HJ_MAP) {
    uint32_t pairs = 0;
    TjValue *data = NULL;
    heap_map_view(vm, obj, &pairs, &data);
    const uint8_t *name = (const uint8_t *)(vm->prog->names + k->off);
    for (uint32_t i = 0; i < pairs; i++) {
      const uint8_t *kb = NULL;
      uint32_t klen = 0;
      if (heap_string_view(vm, data[i * 2u], &kb, &klen) &&
          klen == k->len && (klen == 0 || memcmp(kb, name, klen) == 0)) {
        return data[i * 2u + 1u];
      }
    }
    return TJ_MISSING;
  }
  vm_fail(vm, "object destructuring expects an object");
}

static bool key_is_excluded(const uint16_t *keys, uint32_t count,
                            uint32_t key) {
  for (uint32_t i = 0; i < count; i++) {
    if (keys[i] == key) {
      return true;
    }
  }
  return false;
}

static TjValue builtin_obj_rest(VM *vm, uint32_t arg_base) {
  TjValue obj = vm->stack[arg_base];
  TjValue keyarr = vm->stack[arg_base + 1u];
  uint32_t nkeys = heap_array_len(vm, keyarr);
  uint16_t *excluded = nkeys ? malloc((size_t)nkeys * sizeof(uint16_t)) : NULL;
  if (nkeys && !excluded) {
    vm_fail(vm, "out of memory in obj_rest");
  }
  TjValue *kdata = heap_array_data(vm, keyarr);
  for (uint32_t i = 0; i < nkeys; i++) {
    int32_t kv = vm_to_i32(vm, kdata[i], "obj_rest key");
    if (kv < 0 || (uint32_t)kv >= vm->prog->nkeys || kv > 65535) {
      free(excluded);
      vm_fail(vm, "obj_rest internal key out of range");
    }
    excluded[i] = (uint16_t)kv;
  }
  int kind = heap_kind_of(vm, obj);
  uint32_t save = vm->sp;
  TjValue result;
  if (kind == HJ_OBJECT) {
    uint32_t count = heap_object_len(vm, obj);
    uint32_t remain = 0;
    for (uint32_t i = 0; i < count; i++) {
      uint32_t k = heap_object_key_at(vm, obj, i);
      if (!key_is_excluded(excluded, nkeys, k)) {
        remain++;
      }
    }
    vm_ensure_stack(vm, save + remain * 2u);
    vm->sp = save + remain * 2u;
    obj = vm->stack[arg_base];
    count = heap_object_len(vm, obj);
    TjValue *vals = heap_object_values(vm, obj, &count);
    uint32_t out = 0;
    for (uint32_t i = 0; i < count; i++) {
      uint32_t k = heap_object_key_at(vm, obj, i);
      if (!key_is_excluded(excluded, nkeys, k)) {
        vm->stack[save + out * 2u] = tj_make_int((int32_t)k);
        vm->stack[save + out * 2u + 1u] = vals[i];
        out++;
      }
    }
    result = heap_make_object_from_stack(vm, save, remain);
    vm->sp = save;
  } else if (kind == HJ_MAP) {
    uint32_t pairs = 0;
    TjValue *old = NULL;
    heap_map_view(vm, obj, &pairs, &old);
    const uint8_t *names = vm->prog->names;
    uint32_t remain = 0;
    for (uint32_t i = 0; i < pairs; i++) {
      const uint8_t *kb = NULL;
      uint32_t klen = 0;
      if (!heap_string_view(vm, old[i * 2u], &kb, &klen)) {
        free(excluded);
        vm_fail(vm, "obj_rest map key is not a string");
      }
      bool skip = false;
      for (uint32_t j = 0; j < nkeys; j++) {
        TjKey *tk = &vm->prog->keys[excluded[j]];
        if (tk->len == klen &&
            (klen == 0 || memcmp(names + tk->off, kb, klen) == 0)) {
          skip = true;
          break;
        }
      }
      if (!skip) {
        remain++;
      }
    }
    vm_ensure_stack(vm, save + remain * 2u);
    vm->sp = save + remain * 2u;
    obj = vm->stack[arg_base];
    heap_map_view(vm, obj, &pairs, &old);
    uint32_t out = 0;
    for (uint32_t i = 0; i < pairs; i++) {
      const uint8_t *kb = NULL;
      uint32_t klen = 0;
      heap_string_view(vm, old[i * 2u], &kb, &klen);
      bool skip = false;
      for (uint32_t j = 0; j < nkeys; j++) {
        TjKey *tk = &vm->prog->keys[excluded[j]];
        if (tk->len == klen &&
            (klen == 0 || memcmp(names + tk->off, kb, klen) == 0)) {
          skip = true;
          break;
        }
      }
      if (!skip) {
        vm->stack[save + out * 2u] = old[i * 2u];
        vm->stack[save + out * 2u + 1u] = old[i * 2u + 1u];
        out++;
      }
    }
    result = heap_make_map_from_stack(vm, save, remain);
    vm->sp = save;
  } else {
    free(excluded);
    vm_fail(vm, "object rest expects an object");
  }
  free(excluded);
  return result;
}

static TjValue builtin_object_merge(VM *vm, uint32_t arg_base) {
  TjValue a = vm->stack[arg_base];
  TjValue b = vm->stack[arg_base + 1u];
  int ka = heap_kind_of(vm, a);
  int kb = heap_kind_of(vm, b);
  if ((ka != HJ_OBJECT && ka != HJ_MAP) ||
      (kb != HJ_OBJECT && kb != HJ_MAP)) {
    vm_fail(vm, "object spread expects object or map values");
  }
  if (ka == HJ_MAP || kb == HJ_MAP) {
    uint32_t cap = 4;
    for (uint32_t s = 0; s < 2u; s++) {
      TjValue o = s == 0 ? a : b;
      if (heap_kind_of(vm, o) == HJ_OBJECT) {
        cap += heap_object_len(vm, o);
      } else {
        uint32_t pairs = 0;
        heap_map_view(vm, o, &pairs, NULL);
        cap += pairs;
      }
    }
    uint32_t save = vm->sp;
    vm_ensure_stack(vm, save + 5u);
    vm->stack[save] = a;
    vm->stack[save + 1u] = b;
    vm->stack[save + 2u] = TJ_NIL;
    vm->stack[save + 3u] = TJ_NIL;
    vm->stack[save + 4u] = TJ_NIL;
    vm->sp = save + 3u;
    vm->stack[save + 2u] = heap_make_map(vm, cap);
    for (uint32_t s = 0; s < 2u; s++) {
      int kind = heap_kind_of(vm, vm->stack[save + s]);
      if (kind == HJ_OBJECT) {
        uint32_t count = heap_object_len(vm, vm->stack[save + s]);
        for (uint32_t i = 0; i < count; i++) {
          TjValue obj = vm->stack[save + s];
          uint32_t n = heap_object_len(vm, obj);
          if (i >= n) {
            break;
          }
          uint32_t k = heap_object_key_at(vm, obj, i);
          TjKey *tk = &vm->prog->keys[k];
          const uint8_t *kb = (const uint8_t *)(vm->prog->names + tk->off);
          uint32_t klen = tk->len;
          TjValue keyv = heap_make_string(vm, kb, klen);
          vm->stack[save + 3u] = keyv;
          vm->sp = save + 4u;
          TjValue obj2 = vm->stack[save + s];
          TjValue val = TJ_NIL;
          if (!heap_object_get(vm, obj2, k, &val)) {
            val = TJ_NIL;
          }
          vm->stack[save + 4u] = val;
          vm->sp = save + 5u;
          heap_map_set(vm, vm->stack[save + 2u], vm->stack[save + 3u],
                       vm->stack[save + 4u]);
          vm->sp = save + 3u;
        }
      } else {
        uint32_t pairs = 0;
        heap_map_view(vm, vm->stack[save + s], &pairs, NULL);
        for (uint32_t i = 0; i < pairs; i++) {
          TjValue src = vm->stack[save + s];
          TjValue *data = NULL;
          heap_map_view(vm, src, &pairs, &data);
          if (i >= pairs) {
            break;
          }
          vm->stack[save + 3u] = data[i * 2u];
          vm->stack[save + 4u] = data[i * 2u + 1u];
          vm->sp = save + 5u;
          heap_map_set(vm, vm->stack[save + 2u], vm->stack[save + 3u],
                       vm->stack[save + 4u]);
          vm->sp = save + 3u;
        }
      }
    }
    TjValue result = vm->stack[save + 2u];
    vm->sp = save;
    return result;
  }
  uint32_t ca = heap_object_len(vm, a);
  uint32_t cb = heap_object_len(vm, b);
  uint32_t maxpairs = ca + cb;
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + maxpairs * 2u);
  vm->sp = save + maxpairs * 2u;
  a = vm->stack[arg_base];
  b = vm->stack[arg_base + 1u];
  uint32_t out = 0;
  for (uint32_t src_i = 0; src_i < 2u; src_i++) {
    TjValue obj = src_i == 0 ? a : b;
    uint32_t count = 0;
    TjValue *vals = heap_object_values(vm, obj, &count);
    for (uint32_t i = 0; i < count; i++) {
      uint32_t k = heap_object_key_at(vm, obj, i);
      uint32_t slot = out;
      for (uint32_t j = 0; j < out; j++) {
        if (tj_as_int(vm->stack[save + j * 2u]) == (int32_t)k) {
          slot = j;
          break;
        }
      }
      vm->stack[save + slot * 2u] = tj_make_int((int32_t)k);
      vm->stack[save + slot * 2u + 1u] = vals[i];
      if (slot == out) {
        out++;
      }
    }
  }
  TjValue result = heap_make_object_from_stack(vm, save, out);
  vm->sp = save;
  return result;
}

static TjValue builtin_object_put(VM *vm, uint32_t arg_base) {
  TjValue obj = vm->stack[arg_base];
  int32_t key = builtin_int_arg(vm, arg_base, 1, "object_put");
  TjValue val = vm->stack[arg_base + 2u];
  if (key < 0 || (uint32_t)key >= vm->prog->nkeys || key > 65535) {
    vm_fail(vm, "object_put internal key out of range");
  }
  if (heap_kind_of(vm, obj) == HJ_MAP) {
    TjKey *tk = &vm->prog->keys[key];
    uint32_t save = vm->sp;
    vm_ensure_stack(vm, save + 3u);
    vm->stack[save] = obj;
    vm->stack[save + 1u] = val;
    vm->stack[save + 2u] = TJ_NIL;
    vm->sp = save + 3u;
    vm->stack[save + 2u] =
        heap_make_string(vm, vm->prog->names + tk->off, tk->len);
    heap_map_set(vm, vm->stack[save], vm->stack[save + 2u],
                 vm->stack[save + 1u]);
    TjValue result = vm->stack[save];
    vm->sp = save;
    return result;
  }
  if (heap_kind_of(vm, obj) != HJ_OBJECT) {
    vm_fail(vm, "object field expects an object");
  }
  uint32_t ca = heap_object_len(vm, obj);
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + (ca + 1u) * 2u);
  vm->sp = save + (ca + 1u) * 2u;
  obj = vm->stack[arg_base];
  val = vm->stack[arg_base + 2u];
  uint32_t count = 0;
  TjValue *vals = heap_object_values(vm, obj, &count);
  uint32_t out = 0;
  bool replaced = false;
  for (uint32_t i = 0; i < count; i++) {
    uint32_t k = heap_object_key_at(vm, obj, i);
    vm->stack[save + out * 2u] = tj_make_int((int32_t)k);
    if ((int32_t)k == key) {
      vm->stack[save + out * 2u + 1u] = val;
      replaced = true;
    } else {
      vm->stack[save + out * 2u + 1u] = vals[i];
    }
    out++;
  }
  if (!replaced) {
    vm->stack[save + out * 2u] = tj_make_int(key);
    vm->stack[save + out * 2u + 1u] = val;
    out++;
  }
  TjValue result = heap_make_object_from_stack(vm, save, out);
  vm->sp = save;
  return result;
}

static TjValue builtin_map_new(VM *vm, uint32_t arg_base, uint32_t argc) {
  if ((argc & 1u) != 0u) {
    vm_fail(vm, "map() expects an even number of key/value arguments");
  }
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + 1u);
  TjValue map = heap_make_map(vm, argc / 2u);
  vm->stack[save] = map;
  vm->sp = save + 1u;
  for (uint32_t i = 0; i < argc; i += 2u) {
    heap_map_set(vm, vm->stack[save], vm->stack[arg_base + i],
                 vm->stack[arg_base + i + 1u]);
  }
  TjValue out = vm->stack[save];
  vm->sp = save;
  return out;
}

static TjValue builtin_map_set(VM *vm, uint32_t arg_base) {
  TjValue map = vm->stack[arg_base];
  if (heap_kind_of(vm, map) != HJ_MAP) {
    vm_fail(vm, "map_set expects a map");
  }
  heap_map_set(vm, map, vm->stack[arg_base + 1u],
               vm->stack[arg_base + 2u]);
  return vm->stack[arg_base];
}

static TjValue builtin_map_get(VM *vm, uint32_t arg_base) {
  TjValue map = vm->stack[arg_base];
  if (heap_kind_of(vm, map) != HJ_MAP) {
    vm_fail(vm, "map_get expects a map");
  }
  TjValue out = TJ_NIL;
  (void)heap_map_get(vm, map, vm->stack[arg_base + 1u], &out);
  return out;
}

static TjValue builtin_map_has(VM *vm, uint32_t arg_base) {
  TjValue map = vm->stack[arg_base];
  if (heap_kind_of(vm, map) != HJ_MAP) {
    vm_fail(vm, "map_has expects a map");
  }
  TjValue out = TJ_NIL;
  bool has = heap_map_get(vm, map, vm->stack[arg_base + 1u], &out);
  return has ? TJ_TRUE : TJ_FALSE;
}

static TjValue builtin_map_delete(VM *vm, uint32_t arg_base) {
  TjValue map = vm->stack[arg_base];
  if (heap_kind_of(vm, map) != HJ_MAP) {
    vm_fail(vm, "map_delete expects a map");
  }
  return heap_map_delete(vm, map, vm->stack[arg_base + 1u]) ? TJ_TRUE
                                                             : TJ_FALSE;
}

static TjValue builtin_map_keys_values(VM *vm, uint32_t arg_base,
                                       bool keys) {
  TjValue map = vm->stack[arg_base];
  uint32_t pairs = 0;
  TjValue *data = NULL;
  if (!heap_map_view(vm, map, &pairs, &data)) {
    vm_fail(vm, "map_keys/map_values expects a map");
  }
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + pairs);
  map = vm->stack[arg_base];
  heap_map_view(vm, map, &pairs, &data);
  for (uint32_t i = 0; i < pairs; i++) {
    vm->stack[save + i] = data[i * 2u + (keys ? 0u : 1u)];
  }
  vm->sp = save + pairs;
  TjValue arr = heap_make_array_from_stack(vm, save, pairs);
  vm->sp = save;
  return arr;
}

static TjValue builtin_nested_set(VM *vm, uint32_t arg_base) {
  TjValue obj = vm->stack[arg_base];
  int32_t key1 = vm_to_i32(vm, vm->stack[arg_base + 1u], "nested_set");
  int32_t key2 = vm_to_i32(vm, vm->stack[arg_base + 2u], "nested_set");
  TjValue val = vm->stack[arg_base + 3u];
  if (key1 < 0 || key2 < 0 ||
      (uint32_t)key1 >= vm->prog->nkeys ||
      (uint32_t)key2 >= vm->prog->nkeys) {
    vm_fail(vm, "nested_set internal key out of range");
  }
  if (heap_kind_of(vm, obj) == HJ_CSTRUCT) {
    if (ffi_cstruct_set_nested(vm, obj, (uint32_t)key1,
                               (uint32_t)key2, val)) {
      return val;
    }
  }
  TjValue mid = tj_rt_getprop(vm, obj, (uint32_t)key1);
  (void)tj_rt_setprop(vm, mid, val, (uint32_t)key2);
  return val;
}

static TjValue builtin_array_concat(VM *vm, uint32_t arg_base) {
  TjValue a0 = vm->stack[arg_base];
  TjValue b0 = vm->stack[arg_base + 1u];
  if (heap_is_raw_value(vm, a0) || heap_is_raw_value(vm, b0)) {
    vm_fail(vm, "array_concat does not support raw memory");
  }
  uint32_t la = 0;
  uint32_t lb = 0;
  int ka = heap_kind_of(vm, a0);
  int kb = heap_kind_of(vm, b0);
  if (ka == HJ_ARRAY) {
    la = hj_count(vm->heap[tj_heap_cell(a0)]);
  } else if (ka == HJ_TYPED_ARRAY) {
    heap_typed_array_view(vm, a0, NULL, &la, NULL);
  } else if (ka == HJ_STRING) {
    heap_string_view(vm, a0, NULL, &la);
  } else {
    vm_fail(vm, "array_concat expects arrays or strings");
  }
  if (kb == HJ_ARRAY) {
    lb = hj_count(vm->heap[tj_heap_cell(b0)]);
  } else if (kb == HJ_TYPED_ARRAY) {
    heap_typed_array_view(vm, b0, NULL, &lb, NULL);
  } else if (kb == HJ_STRING) {
    heap_string_view(vm, b0, NULL, &lb);
  } else {
    vm_fail(vm, "array_concat expects arrays or strings");
  }
  uint64_t total64 = (uint64_t)la + lb;
  if (total64 > HJ_DATA_MASK - 1u) {
    vm_fail(vm, "concatenated array is too large");
  }
  uint32_t total = (uint32_t)total64;
  if (ka == HJ_ARRAY && kb == HJ_ARRAY) {
    uint32_t cell = heap_alloc_words(vm, hj_array_words(total));
    TjValue a = vm->stack[arg_base];
    TjValue b = vm->stack[arg_base + 1u];
    vm->heap[cell] = ((uint32_t)HJ_ARRAY << HJ_KIND_SHIFT) | total;
    TjValue *dst = vm->heap + cell + 1u;
    if (la) {
      memcpy(dst, heap_array_data(vm, a), (size_t)la * sizeof(TjValue));
    }
    if (lb) {
      memcpy(dst + la, heap_array_data(vm, b), (size_t)lb * sizeof(TjValue));
    }
    return tj_make_heap_ref(cell);
  }

  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + 1u);
  vm->stack[save] = TJ_NIL;
  vm->sp = save + 1u;
  uint32_t cell = heap_alloc_words(vm, hj_array_words(total));
  TjValue out = tj_make_heap_ref(cell);
  vm->stack[save] = out;
  vm->heap[cell] = ((uint32_t)HJ_ARRAY << HJ_KIND_SHIFT) | total;
  uint32_t out_idx = 0;
  for (uint32_t side = 0; side < 2u; side++) {
    uint32_t len = side == 0 ? la : lb;
    for (uint32_t i = 0; i < len; i++) {
      TjValue src = vm->stack[arg_base + side];
      int sk = heap_kind_of(vm, src);
      TjValue elem;
      if (sk == HJ_ARRAY) {
        elem = heap_array_data(vm, src)[i];
      } else if (sk == HJ_TYPED_ARRAY) {
        TjNumKind ek;
        uint32_t sc = 0;
        uint8_t *data = NULL;
        heap_typed_array_view(vm, src, &ek, &sc, &data);
        elem = typed_data_make_value(vm, ek, data, i);
      } else {
        const uint8_t *bytes = NULL;
        uint32_t slen = 0;
        heap_string_view(vm, src, &bytes, &slen);
        uint8_t one = bytes[i];
        elem = heap_make_string(vm, &one, 1u);
      }
      TjValue out_now = vm->stack[save];
      heap_array_data(vm, out_now)[out_idx++] = elem;
    }
  }
  out = vm->stack[save];
  vm->sp = save;
  return out;
}

static TjValue builtin_seq_slice(VM *vm, uint32_t arg_base) {
  TjValue seq = vm->stack[arg_base];
  int32_t start = vm_to_i32(vm, vm->stack[arg_base + 1u], "seq_slice start");
  int kind = heap_kind_of(vm, seq);
  if (kind == HJ_TYPED_ARRAY) {
    if (heap_is_raw_value(vm, seq)) {
      vm_fail(vm, "seq_slice does not support raw memory");
    }
    TjNumKind ek;
    uint32_t len = 0;
    heap_typed_array_view(vm, seq, &ek, &len, NULL);
    if (start < 0) start = 0;
    if ((uint32_t)start > len) {
      start = (int32_t)len;
    }
    uint32_t count = len - (uint32_t)start;
    TjValue out = heap_make_typed_array(vm, ek, count);
    TjNumKind sk;
    uint32_t slen = 0;
    uint8_t *src_data = NULL;
    TjNumKind dk;
    uint32_t dlen = 0;
    uint8_t *dst_data = NULL;
    heap_typed_array_view(vm, vm->stack[arg_base], &sk, &slen, &src_data);
    heap_typed_array_view(vm, out, &dk, &dlen, &dst_data);
    uint32_t es = hj_typed_elem_size((uint32_t)sk);
    if (count) {
      memcpy(dst_data, src_data + (size_t)(uint32_t)start * es,
             (size_t)count * es);
    }
    return out;
  }
  if (kind == HJ_ARRAY) {
    uint32_t len = heap_array_len(vm, seq);
    if (start < 0) start = 0;
    if ((uint32_t)start > len) {
      start = (int32_t)len;
    }
    uint32_t count = len - (uint32_t)start;
    uint32_t cell = heap_alloc_words(vm, hj_array_words(count));
    TjValue arr = vm->stack[arg_base];
    vm->heap[cell] = ((uint32_t)HJ_ARRAY << HJ_KIND_SHIFT) | count;
    if (count) {
      TjValue *src = heap_array_data(vm, arr);
      memcpy(vm->heap + cell + 1u, src + (uint32_t)start,
             (size_t)count * sizeof(TjValue));
    }
    return tj_make_heap_ref(cell);
  }
  if (kind == HJ_STRING) {
    const uint8_t *bytes = NULL;
    uint32_t len = 0;
    heap_string_view(vm, seq, &bytes, &len);
    if (start < 0) start = 0;
    if ((uint32_t)start > len) {
      start = (int32_t)len;
    }
    uint32_t count = len - (uint32_t)start;
    TjValue out = heap_make_string_uninit(vm, count);
    heap_string_view(vm, vm->stack[arg_base], &bytes, &len);
    if (count) {
      memcpy((uint8_t *)(vm->heap + tj_heap_cell(out) + 1u),
             bytes + (uint32_t)start, count);
    }
    return out;
  }
  vm_fail(vm, "seq_slice expects an array or string");
}

static uint32_t random_next(VM *vm) {
  if (vm->rng_state == 0) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    vm->rng_state =
        (uint32_t)(ts.tv_nsec ^ (long)getpid() ^ (uintptr_t)vm) | 1u;
  }
  uint32_t x = vm->rng_state;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  vm->rng_state = x;
  return x;
}

static TjValue builtin_random(VM *vm, uint32_t arg_base, uint32_t argc) {
  if (argc == 0u) {
    uint64_t hi = (uint64_t)(random_next(vm) >> 5) << 26;
    uint64_t lo = (uint64_t)(random_next(vm) >> 6);
    double d = (double)(hi | lo) / 9007199254740992.0;
    return heap_make_f64(vm, d);
  }
  int32_t bound = builtin_int_arg(vm, arg_base, 0, "random");
  if (bound <= 0) {
    return tj_make_int(0);
  }
  uint32_t value = random_next(vm) % (uint32_t)bound;
  if (bound <= TJ_INT_MAX + 1) {
    return tj_make_int((int32_t)value);
  }
  return heap_make_i32(vm, (int32_t)value);
}

static int proc_status_code(int status) {
  if (WIFEXITED(status)) {
    return WEXITSTATUS(status);
  }
  if (WIFSIGNALED(status)) {
    return 128 + WTERMSIG(status);
  }
  return 255;
}

static TjValue builtin_proc_spawn(VM *vm, TjValue command) {
  const uint8_t *bytes = NULL;
  uint32_t len = 0;
  if (!heap_string_view(vm, command, &bytes, &len)) {
    vm_fail(vm, "proc_spawn() expects a command string");
  }
  char *cmd = malloc((size_t)len + 1u);
  if (!cmd) {
    vm_fail(vm, "out of memory in proc_spawn");
  }
  if (len) {
    memcpy(cmd, bytes, len);
  }
  cmd[len] = '\0';
  fflush(NULL);
  pid_t pid = fork();
  if (pid < 0) {
    free(cmd);
    return tj_make_int(-1);
  }
  if (pid == 0) {
    execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
    _exit(127);
  }
  free(cmd);
  if (pid <= TJ_INT_MAX) {
    return tj_make_int((int32_t)pid);
  }
  return heap_make_i32(vm, (int32_t)pid);
}

static TjValue builtin_proc_wait(VM *vm, uint32_t arg_base, bool nohang) {
  const char *name = nohang ? "proc_try_wait" : "proc_wait";
  int32_t pid = builtin_int_arg(vm, arg_base, 0, name);
  if (pid <= 0) {
    vm_fail(vm, "%s expects a positive pid", name);
  }
  int status = 0;
  bool async = !nohang && tj_vm_async_context(vm);
  for (;;) {
    pid_t r;
    do {
      r = waitpid((pid_t)pid, &status, (nohang || async) ? WNOHANG : 0);
    } while (r < 0 && errno == EINTR);
    if (r < 0) {
      return tj_make_int(-1);
    }
    if (r == pid) {
      return tj_make_int(proc_status_code(status));
    }
    if (r == 0) {
      if (nohang) {
        return TJ_NIL;
      }
      /*
       * In an async task, wait on a pidfd (Linux) or EVFILT_PROC
       * (macOS), falling back to a cooperative timer only when the
       * platform cannot provide an exit notification.
       */
      if (async) {
        bool timed_out = false;
        if (tj_os_async_wait_pid(vm, pid, 0, false, &timed_out)) {
          continue;
        }
        if (tj_vm_async_sleep_task(vm, 5u)) {
          continue;
        }
      }
      do {
        r = waitpid((pid_t)pid, &status, 0);
      } while (r < 0 && errno == EINTR);
      if (r < 0) {
        return tj_make_int(-1);
      }
      if (r == 0) {
        return TJ_NIL;
      }
      return tj_make_int(proc_status_code(status));
    }
    return TJ_NIL;
  }
}

static TjValue builtin_proc_kill(VM *vm, uint32_t arg_base) {
  int32_t pid = builtin_int_arg(vm, arg_base, 0, "proc_kill");
  int32_t sig = builtin_int_arg(vm, arg_base, 1, "proc_kill");
  if (pid <= 0 || sig < 0) {
    return tj_make_int(-1);
  }
  if (kill((pid_t)pid, sig) != 0) {
    return tj_make_int(-1);
  }
  return tj_make_int(0);
}

typedef double (*MathUnaryD)(double);
typedef float (*MathUnaryF)(float);
typedef double (*MathBinaryD)(double, double);
typedef float (*MathBinaryF)(float, float);

static int math_kind(VM *vm, TjValue value, const char *name) {
  int kind = value_num_kind(vm, value);
  if (kind == NUM_NONE) {
    vm_fail(vm, "%s() expects a number (0x%08x)", name, value);
  }
  return kind;
}

static double math_double(VM *vm, TjValue value, const char *name) {
  int kind = math_kind(vm, value, name);
  return numeric_get_double(vm, value, kind);
}

static TjValue math_unary_float(VM *vm, TjValue value, const char *name,
                                MathUnaryD fn_d, MathUnaryF fn_f) {
  int kind = math_kind(vm, value, name);
  if (kind == NUM_F32) {
    float v = (float)numeric_get_double(vm, value, kind);
    return heap_make_f32(vm, fn_f(v));
  }
  return heap_make_f64(vm, fn_d(numeric_get_double(vm, value, kind)));
}

static TjValue math_binary_float(VM *vm, TjValue a, TjValue b,
                                 const char *name, MathBinaryD fn_d,
                                 MathBinaryF fn_f) {
  int ka = math_kind(vm, a, name);
  int kb = math_kind(vm, b, name);
  bool use_f32 = (ka == NUM_F32 || kb == NUM_F32) &&
                 ka != NUM_F64 && kb != NUM_F64;
  if (use_f32) {
    float fa = (float)numeric_get_double(vm, a, ka);
    float fb = (float)numeric_get_double(vm, b, kb);
    return heap_make_f32(vm, fn_f(fa, fb));
  }
  double da = numeric_get_double(vm, a, ka);
  double db = numeric_get_double(vm, b, kb);
  return heap_make_f64(vm, fn_d(da, db));
}

static double math_round_d(double x) {
  if (!isfinite(x) || x == 0.0 || fabs(x) >= 4503599627370496.0) {
    return x;
  }
  if (x > 0.0 && x < 0.5) {
    return 0.0;
  }
  if (x < 0.0 && x >= -0.5) {
    return -0.0;
  }
  return floor(x + 0.5);
}

static float math_round_f(float x) {
  return (float)math_round_d((double)x);
}

static TjValue math_rounding(VM *vm, TjValue value, const char *name,
                             MathUnaryD fn_d, MathUnaryF fn_f) {
  int kind = math_kind(vm, value, name);
  if (!num_is_float(kind)) {
    return value;
  }
  if (kind == NUM_F32) {
    float v = (float)numeric_get_double(vm, value, kind);
    return heap_make_f32(vm, fn_f(v));
  }
  return heap_make_f64(vm, fn_d(numeric_get_double(vm, value, kind)));
}

static TjValue builtin_abs(VM *vm, TjValue value) {
  int kind = math_kind(vm, value, "abs");
  if (kind == NUM_F32) {
    float v = (float)numeric_get_double(vm, value, kind);
    return heap_make_f32(vm, fabsf(v));
  }
  if (kind == NUM_F64) {
    return heap_make_f64(vm, fabs(numeric_get_double(vm, value, kind)));
  }
  __int128 iv = numeric_get_int(vm, value, kind);
  if (num_is_unsigned(kind) || iv >= 0) {
    return value;
  }
  return numeric_make_int(vm, kind, -iv);
}

static TjValue builtin_fabs(VM *vm, TjValue value) {
  int kind = math_kind(vm, value, "fabs");
  if (kind == NUM_F32) {
    float v = (float)numeric_get_double(vm, value, kind);
    return heap_make_f32(vm, fabsf(v));
  }
  return heap_make_f64(vm, fabs(numeric_get_double(vm, value, kind)));
}

static TjValue builtin_sign(VM *vm, TjValue value) {
  int kind = math_kind(vm, value, "sign");
  if (kind == NUM_F32) {
    float v = (float)numeric_get_double(vm, value, kind);
    float r = isnan(v) || v == 0.0f ? v : (v > 0.0f ? 1.0f : -1.0f);
    return heap_make_f32(vm, r);
  }
  if (kind == NUM_F64) {
    double v = numeric_get_double(vm, value, kind);
    double r = isnan(v) || v == 0.0 ? v : (v > 0.0 ? 1.0 : -1.0);
    return heap_make_f64(vm, r);
  }
  __int128 iv = numeric_get_int(vm, value, kind);
  int s = iv > 0 ? 1 : (iv < 0 ? -1 : 0);
  return numeric_make_int(vm, kind, s);
}

static TjValue builtin_degrees(VM *vm, TjValue value) {
  int kind = math_kind(vm, value, "degrees");
  const double factor = 180.0 / TJ_PI;
  if (kind == NUM_F32) {
    float v = (float)numeric_get_double(vm, value, kind);
    return heap_make_f32(vm, (float)((double)v * factor));
  }
  return heap_make_f64(vm, numeric_get_double(vm, value, kind) * factor);
}

static TjValue builtin_radians(VM *vm, TjValue value) {
  int kind = math_kind(vm, value, "radians");
  const double factor = TJ_PI / 180.0;
  if (kind == NUM_F32) {
    float v = (float)numeric_get_double(vm, value, kind);
    return heap_make_f32(vm, (float)((double)v * factor));
  }
  return heap_make_f64(vm, numeric_get_double(vm, value, kind) * factor);
}

static int math_compare(VM *vm, TjValue a, TjValue b) {
  if (tj_rt_binop(vm, OP_LT, a, b) == TJ_TRUE) {
    return -1;
  }
  if (tj_rt_binop(vm, OP_GT, a, b) == TJ_TRUE) {
    return 1;
  }
  return 0;
}

static bool math_value_is_nan(VM *vm, TjValue value, int kind) {
  if (kind == NUM_F32 || kind == NUM_F64) {
    return isnan(numeric_get_double(vm, value, kind));
  }
  return false;
}

static bool math_value_is_negative_zero(VM *vm, TjValue value) {
  int kind = value_num_kind(vm, value);
  if (kind != NUM_F32 && kind != NUM_F64) {
    return false;
  }
  double d = numeric_get_double(vm, value, kind);
  return d == 0.0 && signbit(d) != 0;
}

static TjValue math_make_unsigned_int(VM *vm, unsigned __int128 value) {
  if (value <= (unsigned __int128)TJ_INT_MAX) {
    return tj_make_int((int32_t)value);
  }
  if (value <= (unsigned __int128)INT64_MAX) {
    return heap_make_i64(vm, (int64_t)value);
  }
  if (value <= (unsigned __int128)UINT64_MAX) {
    return heap_make_u64(vm, (uint64_t)value);
  }
  vm_fail(vm, "integer overflow in math result");
}

static TjValue math_make_pair(VM *vm, TjValue first, TjValue second) {
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + 2u);
  vm->stack[save] = first;
  vm->stack[save + 1u] = second;
  vm->sp = save + 2u;
  TjValue out = heap_make_array_from_stack(vm, save, 2u);
  vm->sp = save;
  return out;
}

static TjValue builtin_frexp(VM *vm, TjValue value) {
  int kind = math_kind(vm, value, "frexp");
  int exp = 0;
  if (kind == NUM_F32) {
    float f = (float)numeric_get_double(vm, value, kind);
    float m = frexpf(f, &exp);
    return math_make_pair(vm, heap_make_f32(vm, m), tj_make_int(exp));
  }
  double d = numeric_get_double(vm, value, kind);
  double m = frexp(d, &exp);
  return math_make_pair(vm, heap_make_f64(vm, m), tj_make_int(exp));
}

static TjValue builtin_modf(VM *vm, TjValue value) {
  int kind = math_kind(vm, value, "modf");
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + 2u);
  vm->stack[save] = TJ_NIL;
  vm->stack[save + 1u] = TJ_NIL;
  vm->sp = save + 2u;
  if (kind == NUM_F32) {
    float f = (float)numeric_get_double(vm, value, kind);
    float ip = 0.0f;
    float fp = modff(f, &ip);
    vm->stack[save] = heap_make_f32(vm, fp);
    vm->stack[save + 1u] = heap_make_f32(vm, ip);
  } else {
    double d = numeric_get_double(vm, value, kind);
    double ip = 0.0;
    double fp = modf(d, &ip);
    vm->stack[save] = heap_make_f64(vm, fp);
    vm->stack[save + 1u] = heap_make_f64(vm, ip);
  }
  TjValue out = heap_make_array_from_stack(vm, save, 2u);
  vm->sp = save;
  return out;
}

static uint32_t math_to_u32(VM *vm, TjValue value, const char *name) {
  int kind = math_kind(vm, value, name);
  if (!num_is_float(kind)) {
    __int128 iv = numeric_get_int(vm, value, kind);
    return (uint32_t)(uint64_t)(unsigned __int128)iv;
  }
  double d = numeric_get_double(vm, value, kind);
  if (!isfinite(d) || d == 0.0) {
    return 0;
  }
  double m = fmod(trunc(d), 4294967296.0);
  if (m < 0.0) {
    m += 4294967296.0;
  }
  if (m >= 4294967296.0) {
    m -= 4294967296.0;
  }
  return (uint32_t)m;
}

static TjValue builtin_clz32(VM *vm, TjValue value) {
  uint32_t u = math_to_u32(vm, value, "clz32");
  int n = u == 0u ? 32 : __builtin_clz((unsigned)u);
  return tj_make_int(n);
}

static TjValue builtin_imul(VM *vm, TjValue a, TjValue b) {
  uint32_t ua = math_to_u32(vm, a, "imul");
  uint32_t ub = math_to_u32(vm, b, "imul");
  uint32_t ur = ua * ub;
  int32_t sr = 0;
  memcpy(&sr, &ur, sizeof(sr));
  if (sr >= TJ_INT_MIN && sr <= TJ_INT_MAX) {
    return tj_make_int(sr);
  }
  return heap_make_i32(vm, sr);
}

static TjValue builtin_math_predicate(VM *vm, uint32_t bid, const char *name,
                                      TjValue value) {
  int kind = math_kind(vm, value, name);
  double d = 0.0;
  if (kind == NUM_F32 || kind == NUM_F64) {
    d = numeric_get_double(vm, value, kind);
  }
  bool result = false;
  switch (bid) {
    case BI_ISNAN:
      result = (kind == NUM_F32 || kind == NUM_F64) && isnan(d);
      break;
    case BI_ISINF:
      result = (kind == NUM_F32 || kind == NUM_F64) && isinf(d) != 0;
      break;
    case BI_ISFINITE:
      result = !(kind == NUM_F32 || kind == NUM_F64) || isfinite(d) != 0;
      break;
    case BI_SIGNBIT:
      if (kind == NUM_F32 || kind == NUM_F64) {
        result = signbit(d) != 0;
      } else {
        __int128 iv = numeric_get_int(vm, value, kind);
        result = !num_is_unsigned(kind) && iv < 0;
      }
      break;
    default:
      vm_fail(vm, "internal error: bad math predicate %u", bid);
  }
  return bool_value(result);
}

static unsigned __int128 math_int_abs_u128(VM *vm, TjValue value,
                                           const char *name) {
  int kind = math_kind(vm, value, name);
  if (num_is_float(kind)) {
    vm_fail(vm, "%s() expects integer arguments", name);
  }
  __int128 iv = numeric_get_int(vm, value, kind);
  if (iv < 0) {
    iv = -iv;
  }
  return (unsigned __int128)iv;
}

static unsigned __int128 math_gcd_u128(unsigned __int128 a,
                                       unsigned __int128 b) {
  while (b != 0) {
    unsigned __int128 t = a % b;
    a = b;
    b = t;
  }
  return a;
}

static TjValue builtin_gcd(VM *vm, uint32_t arg_base, uint32_t argc) {
  unsigned __int128 g = 0;
  for (uint32_t i = 0; i < argc; i++) {
    unsigned __int128 u =
        math_int_abs_u128(vm, vm->stack[arg_base + i], "gcd");
    g = math_gcd_u128(g, u);
  }
  return math_make_unsigned_int(vm, g);
}

static TjValue builtin_lcm(VM *vm, uint32_t arg_base, uint32_t argc) {
  unsigned __int128 l = 1;
  for (uint32_t i = 0; i < argc; i++) {
    unsigned __int128 u =
        math_int_abs_u128(vm, vm->stack[arg_base + i], "lcm");
    if (u == 0) {
      l = 0;
      continue;
    }
    if (l == 0) {
      continue;
    }
    unsigned __int128 g = math_gcd_u128(l, u);
    l = (l / g) * u;
    if (l > (unsigned __int128)UINT64_MAX) {
      vm_fail(vm, "lcm() integer overflow");
    }
  }
  return math_make_unsigned_int(vm, l);
}

static TjValue builtin_isqrt(VM *vm, TjValue value) {
  int kind = math_kind(vm, value, "isqrt");
  if (num_is_float(kind)) {
    vm_fail(vm, "isqrt() expects an integer");
  }
  __int128 iv = numeric_get_int(vm, value, kind);
  if (iv < 0) {
    vm_fail(vm, "isqrt() expects a non-negative integer");
  }
  uint64_t n = (uint64_t)iv;
  uint64_t r = (uint64_t)sqrt((double)n);
  while ((unsigned __int128)(r + 1u) * (r + 1u) <= (unsigned __int128)n) {
    r++;
  }
  while ((unsigned __int128)r * r > (unsigned __int128)n) {
    r--;
  }
  return math_make_unsigned_int(vm, (unsigned __int128)r);
}

static TjValue builtin_fma(VM *vm, uint32_t arg_base) {
  TjValue x = vm->stack[arg_base];
  TjValue y = vm->stack[arg_base + 1u];
  TjValue z = vm->stack[arg_base + 2u];
  int kx = math_kind(vm, x, "fma");
  int ky = math_kind(vm, y, "fma");
  int kz = math_kind(vm, z, "fma");
  bool use_f32 = (kx == NUM_F32 || ky == NUM_F32 || kz == NUM_F32) &&
                 kx != NUM_F64 && ky != NUM_F64 && kz != NUM_F64;
  if (use_f32) {
    float fx = (float)numeric_get_double(vm, x, kx);
    float fy = (float)numeric_get_double(vm, y, ky);
    float fz = (float)numeric_get_double(vm, z, kz);
    return heap_make_f32(vm, fmaf(fx, fy, fz));
  }
  double dx = numeric_get_double(vm, x, kx);
  double dy = numeric_get_double(vm, y, ky);
  double dz = numeric_get_double(vm, z, kz);
  return heap_make_f64(vm, fma(dx, dy, dz));
}

static TjValue builtin_ldexp_like(VM *vm, TjValue x, TjValue exp_value,
                                  const char *name, bool use_scalbn) {
  int kx = math_kind(vm, x, name);
  int32_t exp = vm_to_i32(vm, exp_value, name);
  if (kx == NUM_F32) {
    float f = (float)numeric_get_double(vm, x, kx);
    return heap_make_f32(vm, use_scalbn ? scalbnf(f, exp) : ldexpf(f, exp));
  }
  double d = numeric_get_double(vm, x, kx);
  return heap_make_f64(vm, use_scalbn ? scalbn(d, exp) : ldexp(d, exp));
}

static TjValue builtin_hypot(VM *vm, uint32_t arg_base, uint32_t argc) {
  if (argc == 0u) {
    return heap_make_f64(vm, 0.0);
  }
  bool any_f32 = false;
  bool any_f64 = false;
  bool any_nan = false;
  bool any_inf = false;
  double max_abs = 0.0;
  for (uint32_t i = 0; i < argc; i++) {
    TjValue v = vm->stack[arg_base + i];
    int kind = math_kind(vm, v, "hypot");
    if (kind == NUM_F32) {
      any_f32 = true;
    } else if (kind == NUM_F64) {
      any_f64 = true;
    }
    double d = numeric_get_double(vm, v, kind);
    if (isnan(d)) {
      any_nan = true;
    }
    if (isinf(d)) {
      any_inf = true;
    }
    double a = fabs(d);
    if (a > max_abs) {
      max_abs = a;
    }
  }
  bool use_f32 = any_f32 && !any_f64;
  if (any_inf) {
    return use_f32 ? heap_make_f32(vm, (float)INFINITY)
                   : heap_make_f64(vm, (double)INFINITY);
  }
  if (any_nan) {
    return use_f32 ? heap_make_f32(vm, (float)NAN)
                   : heap_make_f64(vm, (double)NAN);
  }
  if (max_abs == 0.0) {
    return use_f32 ? heap_make_f32(vm, 0.0f) : heap_make_f64(vm, 0.0);
  }
  double sum = 0.0;
  for (uint32_t i = 0; i < argc; i++) {
    TjValue v = vm->stack[arg_base + i];
    double d = math_double(vm, v, "hypot");
    double q = d / max_abs;
    sum += q * q;
  }
  double result = max_abs * sqrt(sum);
  if (use_f32) {
    return heap_make_f32(vm, (float)result);
  }
  return heap_make_f64(vm, result);
}

static TjValue builtin_minmax(VM *vm, uint32_t arg_base, uint32_t argc,
                              bool is_max) {
  const char *name = is_max ? "max" : "min";
  if (argc == 0u) {
    return heap_make_f64(vm, is_max ? -(double)INFINITY : (double)INFINITY);
  }
  bool has_nan = false;
  TjValue first_nan = TJ_NIL;
  for (uint32_t i = 0; i < argc; i++) {
    TjValue v = vm->stack[arg_base + i];
    int kind = math_kind(vm, v, name);
    if (!has_nan && math_value_is_nan(vm, v, kind)) {
      has_nan = true;
      first_nan = v;
    }
  }
  if (has_nan) {
    return first_nan;
  }
  TjValue best = vm->stack[arg_base];
  for (uint32_t i = 1u; i < argc; i++) {
    TjValue cand = vm->stack[arg_base + i];
    int cmp = math_compare(vm, cand, best);
    if (is_max ? (cmp > 0) : (cmp < 0)) {
      best = cand;
    } else if (cmp == 0) {
      bool cand_neg_zero = math_value_is_negative_zero(vm, cand);
      bool best_neg_zero = math_value_is_negative_zero(vm, best);
      if (is_max ? (best_neg_zero && !cand_neg_zero)
                 : (cand_neg_zero && !best_neg_zero)) {
        best = cand;
      }
    }
  }
  return best;
}

static TjValue builtin_clamp(VM *vm, uint32_t arg_base) {
  TjValue x = vm->stack[arg_base];
  TjValue lo = vm->stack[arg_base + 1u];
  TjValue hi = vm->stack[arg_base + 2u];
  (void)math_kind(vm, x, "clamp");
  (void)math_kind(vm, lo, "clamp");
  (void)math_kind(vm, hi, "clamp");
  if (math_compare(vm, lo, hi) > 0) {
    vm_fail(vm, "clamp() requires min <= max");
  }
  if (math_compare(vm, x, lo) < 0) {
    return lo;
  }
  if (math_compare(vm, x, hi) > 0) {
    return hi;
  }
  return x;
}

static TjValue builtin_isclose(VM *vm, uint32_t arg_base, uint32_t argc) {
  double a = math_double(vm, vm->stack[arg_base], "isclose");
  double b = math_double(vm, vm->stack[arg_base + 1u], "isclose");
  double rel_tol = 1e-9;
  double abs_tol = 0.0;
  if (argc >= 3u) {
    rel_tol = math_double(vm, vm->stack[arg_base + 2u], "isclose");
  }
  if (argc >= 4u) {
    abs_tol = math_double(vm, vm->stack[arg_base + 3u], "isclose");
  }
  if (rel_tol < 0.0 || abs_tol < 0.0) {
    vm_fail(vm, "isclose() tolerances must be non-negative");
  }
  if (isnan(a) || isnan(b)) {
    return TJ_FALSE;
  }
  if (a == b) {
    return TJ_TRUE;
  }
  if (isinf(a) || isinf(b)) {
    return TJ_FALSE;
  }
  double diff = fabs(a - b);
  double tol = fmax(rel_tol * fmax(fabs(a), fabs(b)), abs_tol);
  return bool_value(diff <= tol);
}

static TjValue builtin_math_unary(VM *vm, uint32_t bid, TjValue value) {
  switch (bid) {
    case BI_ABS:
      return builtin_abs(vm, value);
    case BI_FABS:
      return builtin_fabs(vm, value);
    case BI_FLOOR:
      return math_rounding(vm, value, "floor", floor, floorf);
    case BI_CEIL:
      return math_rounding(vm, value, "ceil", ceil, ceilf);
    case BI_ROUND:
      return math_rounding(vm, value, "round", math_round_d, math_round_f);
    case BI_TRUNC:
      return math_rounding(vm, value, "trunc", trunc, truncf);
    case BI_SIGN:
      return builtin_sign(vm, value);
    case BI_CBRT:
      return math_unary_float(vm, value, "cbrt", cbrt, cbrtf);
    case BI_EXP:
      return math_unary_float(vm, value, "exp", exp, expf);
    case BI_EXP2:
      return math_unary_float(vm, value, "exp2", exp2, exp2f);
    case BI_EXPM1:
      return math_unary_float(vm, value, "expm1", expm1, expm1f);
    case BI_LOG:
      return math_unary_float(vm, value, "log", log, logf);
    case BI_LOG2:
      return math_unary_float(vm, value, "log2", log2, log2f);
    case BI_LOG10:
      return math_unary_float(vm, value, "log10", log10, log10f);
    case BI_LOG1P:
      return math_unary_float(vm, value, "log1p", log1p, log1pf);
    case BI_SIN:
      return math_unary_float(vm, value, "sin", sin, sinf);
    case BI_COS:
      return math_unary_float(vm, value, "cos", cos, cosf);
    case BI_TAN:
      return math_unary_float(vm, value, "tan", tan, tanf);
    case BI_ASIN:
      return math_unary_float(vm, value, "asin", asin, asinf);
    case BI_ACOS:
      return math_unary_float(vm, value, "acos", acos, acosf);
    case BI_ATAN:
      return math_unary_float(vm, value, "atan", atan, atanf);
    case BI_SINH:
      return math_unary_float(vm, value, "sinh", sinh, sinhf);
    case BI_COSH:
      return math_unary_float(vm, value, "cosh", cosh, coshf);
    case BI_TANH:
      return math_unary_float(vm, value, "tanh", tanh, tanhf);
    case BI_ASINH:
      return math_unary_float(vm, value, "asinh", asinh, asinhf);
    case BI_ACOSH:
      return math_unary_float(vm, value, "acosh", acosh, acoshf);
    case BI_ATANH:
      return math_unary_float(vm, value, "atanh", atanh, atanhf);
    case BI_FREXP:
      return builtin_frexp(vm, value);
    case BI_MODF:
      return builtin_modf(vm, value);
    case BI_DEGREES:
    case BI_DEG:
      return builtin_degrees(vm, value);
    case BI_RADIANS:
    case BI_RAD:
      return builtin_radians(vm, value);
    case BI_ISNAN:
      return builtin_math_predicate(vm, bid, "isnan", value);
    case BI_ISINF:
      return builtin_math_predicate(vm, bid, "isinf", value);
    case BI_ISFINITE:
      return builtin_math_predicate(vm, bid, "isfinite", value);
    case BI_SIGNBIT:
      return builtin_math_predicate(vm, bid, "signbit", value);
    case BI_ERF:
      return math_unary_float(vm, value, "erf", erf, erff);
    case BI_ERFC:
      return math_unary_float(vm, value, "erfc", erfc, erfcf);
    case BI_GAMMA:
      return math_unary_float(vm, value, "gamma", tgamma, tgammaf);
    case BI_LGAMMA:
      return math_unary_float(vm, value, "lgamma", lgamma, lgammaf);
    case BI_FROUND:
      return heap_make_f32(vm, (float)math_double(vm, value, "fround"));
    case BI_CLZ32:
      return builtin_clz32(vm, value);
    case BI_ISQRT:
      return builtin_isqrt(vm, value);
    default:
      vm_fail(vm, "internal error: bad unary math builtin %u", bid);
  }
}

static TjValue builtin_math_call(VM *vm, uint32_t bid, uint32_t arg_base,
                                 uint32_t argc) {
  TjValue a = argc ? vm->stack[arg_base] : TJ_NIL;
  switch (bid) {
    case BI_LOG:
      if (argc == 1u) {
        return builtin_math_unary(vm, bid, a);
      }
      {
        TjValue b = vm->stack[arg_base + 1u];
        int ka = math_kind(vm, a, "log");
        int kb = math_kind(vm, b, "log");
        bool use_f32 = (ka == NUM_F32 || kb == NUM_F32) &&
                       ka != NUM_F64 && kb != NUM_F64;
        if (use_f32) {
          float fa = (float)numeric_get_double(vm, a, ka);
          float fb = (float)numeric_get_double(vm, b, kb);
          return heap_make_f32(vm, logf(fa) / logf(fb));
        }
        double da = numeric_get_double(vm, a, ka);
        double db = numeric_get_double(vm, b, kb);
        return heap_make_f64(vm, log(da) / log(db));
      }
    case BI_ATAN2:
      return math_binary_float(vm, a, vm->stack[arg_base + 1u], "atan2",
                               atan2, atan2f);
    case BI_POW:
      return math_binary_float(vm, a, vm->stack[arg_base + 1u], "pow",
                               pow, powf);
    case BI_FMOD:
      return math_binary_float(vm, a, vm->stack[arg_base + 1u], "fmod",
                               fmod, fmodf);
    case BI_REMAINDER:
      return math_binary_float(vm, a, vm->stack[arg_base + 1u],
                               "remainder", remainder, remainderf);
    case BI_COPYSIGN:
      return math_binary_float(vm, a, vm->stack[arg_base + 1u],
                               "copysign", copysign, copysignf);
    case BI_NEXTAFTER:
      return math_binary_float(vm, a, vm->stack[arg_base + 1u],
                               "nextafter", nextafter, nextafterf);
    case BI_FMA:
      return builtin_fma(vm, arg_base);
    case BI_LDEXP:
      return builtin_ldexp_like(vm, a, vm->stack[arg_base + 1u], "ldexp",
                                false);
    case BI_SCALBN:
      return builtin_ldexp_like(vm, a, vm->stack[arg_base + 1u], "scalbn",
                                true);
    case BI_HYPOT:
      return builtin_hypot(vm, arg_base, argc);
    case BI_MIN:
      return builtin_minmax(vm, arg_base, argc, false);
    case BI_MAX:
      return builtin_minmax(vm, arg_base, argc, true);
    case BI_CLAMP:
      return builtin_clamp(vm, arg_base);
    case BI_IMUL:
      return builtin_imul(vm, a, vm->stack[arg_base + 1u]);
    case BI_ISCLOSE:
      return builtin_isclose(vm, arg_base, argc);
    case BI_GCD:
      return builtin_gcd(vm, arg_base, argc);
    case BI_LCM:
      return builtin_lcm(vm, arg_base, argc);
    default:
      return builtin_math_unary(vm, bid, a);
  }
}

static TjValue builtin_sqrt(VM *vm, TjValue value) {
  int kind = value_num_kind(vm, value);
  if (kind == NUM_NONE) {
    vm_fail(vm, "sqrt() expects a number (0x%08x)", value);
  }
  if (kind == NUM_F32) {
    float v = (float)numeric_get_double(vm, value, kind);
    return heap_make_f32(vm, sqrtf(v));
  }
  double v = numeric_get_double(vm, value, kind);
  return heap_make_f64(vm, sqrt(v));
}

TjValue tj_rt_sqrt(VM *vm, TjValue value) {
  return builtin_sqrt(vm, value);
}

TjValue tj_rt_make_number_raw(VM *vm, uint32_t kind, uint64_t bits) {
  return heap_make_number_raw(vm, kind, bits);
}

TjValue tj_rt_asm_result(VM *vm, uint64_t bits) {
  return heap_make_i64(vm, (int64_t)bits);
}

static bool slice_eq(const uint8_t *s, uint32_t len, const char *lit) {
  size_t n = strlen(lit);
  return len == n && (len == 0 || memcmp(s, lit, len) == 0);
}

static bool class_type_matches(const uint8_t *t, uint32_t tlen,
                               const uint8_t *c, uint32_t clen) {
  const uint8_t *base = t;
  uint32_t blen = tlen;
  for (uint32_t i = tlen; i-- > 0;) {
    if (t[i] == '.') {
      base = t + i + 1u;
      blen = tlen - i - 1u;
      break;
    }
  }
  return blen == clen && (blen == 0 || memcmp(base, c, clen) == 0);
}

static bool typed_array_type_match(TjNumKind ek, const uint8_t *p,
                                   uint32_t len) {
  if (slice_eq(p, len, "byte_array") ||
      slice_eq(p, len, "u8_array") ||
      slice_eq(p, len, "uint8_array")) {
    return ek == NUM_U8;
  }
  if (slice_eq(p, len, "int_array")) {
    return ek == NUM_INT29;
  }
  if (slice_eq(p, len, "uint_array") ||
      slice_eq(p, len, "uint32_array") ||
      slice_eq(p, len, "u32_array")) {
    return ek == NUM_U32;
  }
  if (slice_eq(p, len, "float_array") ||
      slice_eq(p, len, "double_array") ||
      slice_eq(p, len, "float64_array") ||
      slice_eq(p, len, "f64_array")) {
    return ek == NUM_F64;
  }
  static const struct {
    const char *name;
    TjNumKind kind;
  } names[] = {
      {"i8_array", NUM_I8},     {"int8_array", NUM_I8},
      {"i16_array", NUM_I16},   {"int16_array", NUM_I16},
      {"i32_array", NUM_I32},   {"int32_array", NUM_I32},
      {"i64_array", NUM_I64},   {"int64_array", NUM_I64},
      {"u16_array", NUM_U16},   {"uint16_array", NUM_U16},
      {"u64_array", NUM_U64},   {"uint64_array", NUM_U64},
      {"f32_array", NUM_F32},   {"float32_array", NUM_F32}};
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    if (slice_eq(p, len, names[i].name)) {
      return ek == names[i].kind;
    }
  }
  return false;
}

static bool is_known_typed_array_type(const uint8_t *p, uint32_t len) {
  return typed_array_type_match(NUM_INT29, p, len) ||
         typed_array_type_match(NUM_I8, p, len) ||
         typed_array_type_match(NUM_I16, p, len) ||
         typed_array_type_match(NUM_I32, p, len) ||
         typed_array_type_match(NUM_I64, p, len) ||
         typed_array_type_match(NUM_U8, p, len) ||
         typed_array_type_match(NUM_U16, p, len) ||
         typed_array_type_match(NUM_U32, p, len) ||
         typed_array_type_match(NUM_U64, p, len) ||
         typed_array_type_match(NUM_F32, p, len) ||
         typed_array_type_match(NUM_F64, p, len);
}

static bool raw_type_elem_matches(const uint8_t *p, uint32_t len,
                                  TjNumKind ek) {
  if (slice_eq(p, len, "any") || slice_eq(p, len, "number")) {
    return true;
  }
  if (slice_eq(p, len, "float")) {
    return ek == NUM_F32 || ek == NUM_F64;
  }
  if (slice_eq(p, len, "int")) {
    return ek == NUM_INT29;
  }
  static const struct {
    const char *name;
    TjNumKind kind;
  } names[] = {
      {"i8", NUM_I8}, {"i16", NUM_I16}, {"i32", NUM_I32},
      {"i64", NUM_I64}, {"u8", NUM_U8}, {"u16", NUM_U16},
      {"u32", NUM_U32}, {"u64", NUM_U64}, {"f32", NUM_F32},
      {"f64", NUM_F64}};
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    if (slice_eq(p, len, names[i].name)) {
      return ek == names[i].kind;
    }
  }
  return false;
}

static bool raw_type_match_value(VM *vm, TjValue value, bool want_slice,
                                 const uint8_t *p, uint32_t len) {
  TjNumKind ek = NUM_NONE;
  bool ok = want_slice
                ? heap_raw_slice_view(vm, value, &ek, NULL, NULL)
                : heap_raw_ptr_view(vm, value, &ek, NULL);
  if (!ok) {
    return false;
  }
  return raw_type_elem_matches(p, len, ek);
}

static bool type_match_value(VM *vm, TjValue value, const uint8_t *s,
                             uint32_t start, uint32_t end, int depth) {
  if (depth > 32) {
    vm_fail(vm, "type check nesting is too deep");
  }
  uint32_t len = end - start;
  const uint8_t *p = s + start;
  if (len >= 6u && memcmp(p, "task<", 5u) == 0 && p[len - 1u] == '>') {
    return heap_kind_of(vm, value) == HJ_FIBER;
  }
  if (len >= 11u && memcmp(p, "coroutine<", 10u) == 0 &&
      p[len - 1u] == '>') {
    return heap_kind_of(vm, value) == HJ_FIBER;
  }
  if (len >= 10u && memcmp(p, "raw_ptr<", 8u) == 0 &&
      p[len - 1u] == '>') {
    return raw_type_match_value(vm, value, false, p + 8u, len - 9u);
  }
  if (len >= 12u && memcmp(p, "raw_slice<", 10u) == 0 &&
      p[len - 1u] == '>') {
    return raw_type_match_value(vm, value, true, p + 10u, len - 11u);
  }
  if (len > 8u && memcmp(p, "optional<", 9u) == 0 && p[len - 1u] == '>') {
    if (value == TJ_NIL) {
      return true;
    }
    return type_match_value(vm, value, s, start + 9u, end - 1u, depth + 1);
  }
  if (len > 6u && memcmp(p, "array<", 6u) == 0 && p[len - 1u] == '>') {
    int hk = heap_kind_of(vm, value);
    if (hk == HJ_TYPED_ARRAY) {
      TjNumKind ek = NUM_NONE;
      if (!heap_typed_array_view(vm, value, &ek, NULL, NULL)) {
        return false;
      }
      const uint8_t *ip = s + start + 6u;
      uint32_t ilen = len - 7u;
      if (slice_eq(ip, ilen, "any") ||
          slice_eq(ip, ilen, "number")) {
        return true;
      }
      if (slice_eq(ip, ilen, "float")) {
        return ek == NUM_F32 || ek == NUM_F64;
      }
      if (slice_eq(ip, ilen, "int")) {
        return ek == NUM_INT29;
      }
      static const struct {
        const char *name;
        TjNumKind kind;
      } num_types[] = {
          {"i8", NUM_I8},   {"i16", NUM_I16}, {"i32", NUM_I32},
          {"i64", NUM_I64}, {"u8", NUM_U8},   {"u16", NUM_U16},
          {"u32", NUM_U32}, {"u64", NUM_U64}, {"f32", NUM_F32},
          {"f64", NUM_F64}};
      for (size_t i = 0; i < sizeof(num_types) / sizeof(num_types[0]); i++) {
        if (slice_eq(ip, ilen, num_types[i].name)) {
          return ek == num_types[i].kind;
        }
      }
      return false;
    }
    if (hk != HJ_ARRAY) {
      return false;
    }
    uint32_t count = heap_array_len(vm, value);
    TjValue *items = heap_array_data(vm, value);
    for (uint32_t i = 0; i < count; i++) {
      if (!type_match_value(vm, items[i], s, start + 6u, end - 1u,
                            depth + 1)) {
        return false;
      }
    }
    return true;
  }
  if (slice_eq(p, len, "any")) {
    return true;
  }
  if (slice_eq(p, len, "number")) {
    return value_num_kind(vm, value) != NUM_NONE;
  }
  if (slice_eq(p, len, "float")) {
    int k = value_num_kind(vm, value);
    return k == NUM_F32 || k == NUM_F64;
  }
  if (slice_eq(p, len, "bool")) {
    return value == TJ_TRUE || value == TJ_FALSE;
  }
  if (slice_eq(p, len, "string")) {
    return heap_kind_of(vm, value) == HJ_STRING;
  }
  if (slice_eq(p, len, "array")) {
    int hk = heap_kind_of(vm, value);
    if (hk == HJ_ARRAY) {
      return true;
    }
    return hk == HJ_TYPED_ARRAY &&
           heap_typed_array_view(vm, value, NULL, NULL, NULL);
  }
  if (slice_eq(p, len, "object")) {
    int k = heap_kind_of(vm, value);
    return k == HJ_OBJECT || k == HJ_MAP;
  }
  if (slice_eq(p, len, "map")) {
    return heap_kind_of(vm, value) == HJ_MAP;
  }
  if (slice_eq(p, len, "function")) {
    return heap_kind_of(vm, value) == HJ_CLOSURE;
  }
  if (slice_eq(p, len, "task") || slice_eq(p, len, "coroutine")) {
    return heap_kind_of(vm, value) == HJ_FIBER;
  }
  if (slice_eq(p, len, "raw_ptr")) {
    return heap_raw_ptr_view(vm, value, NULL, NULL);
  }
  if (slice_eq(p, len, "raw_slice")) {
    return heap_raw_slice_view(vm, value, NULL, NULL, NULL);
  }
  if (slice_eq(p, len, "nil")) {
    return value == TJ_NIL;
  }
  if (slice_eq(p, len, "int")) {
    return value_num_kind(vm, value) == NUM_INT29;
  }
  {
    int nk = value_num_kind(vm, value);
    static const struct {
      const char *name;
      int kind;
    } nums[] = {{"i8", NUM_I8},   {"i16", NUM_I16}, {"i32", NUM_I32},
                {"i64", NUM_I64}, {"u8", NUM_U8},   {"u16", NUM_U16},
                {"u32", NUM_U32}, {"u64", NUM_U64}, {"f32", NUM_F32},
                {"f64", NUM_F64}};
    for (size_t i = 0; i < sizeof(nums) / sizeof(nums[0]); i++) {
      if (slice_eq(p, len, nums[i].name)) {
        return nk == nums[i].kind;
      }
    }
  }
  if (is_known_typed_array_type(p, len)) {
    if (heap_kind_of(vm, value) != HJ_TYPED_ARRAY) {
      return false;
    }
    TjNumKind ek = NUM_NONE;
    if (!heap_typed_array_view(vm, value, &ek, NULL, NULL)) {
      return false;
    }
    return typed_array_type_match(ek, p, len);
  }
  /* Class / struct annotation: compare the hidden __class field. */
  int kind = heap_kind_of(vm, value);
  if (kind == HJ_CSTRUCT) {
    uint32_t sid = hj_count(vm->heap[tj_heap_cell(value)]);
    const char *sn = NULL;
    uint32_t snlen = 0;
    if (ffi_struct_name(vm, sid, &sn, &snlen)) {
      return class_type_matches(p, len, (const uint8_t *)sn, snlen);
    }
    return false;
  }
  uint32_t class_key = UINT32_MAX;
  for (uint32_t i = 0; i < vm->prog->nkeys; i++) {
    TjKey *k = &vm->prog->keys[i];
    if (slice_eq((const uint8_t *)(vm->prog->names + k->off), k->len,
                 "__class")) {
      class_key = i;
      break;
    }
  }
  if (class_key == UINT32_MAX) {
    return false;
  }
  if (kind == HJ_OBJECT) {
    TjValue cv = TJ_NIL;
    if (!heap_object_get(vm, value, class_key, &cv)) {
      return false;
    }
    const uint8_t *cb = NULL;
    uint32_t clen = 0;
    return heap_string_view(vm, cv, &cb, &clen) &&
           class_type_matches(p, len, cb, clen);
  }
  if (kind == HJ_MAP) {
    uint32_t pairs = 0;
    TjValue *data = NULL;
    heap_map_view(vm, value, &pairs, &data);
    for (uint32_t i = 0; i < pairs; i++) {
      const uint8_t *kb = NULL;
      uint32_t klen = 0;
      if (heap_string_view(vm, data[i * 2u], &kb, &klen) &&
          slice_eq(kb, klen, "__class")) {
        const uint8_t *cb = NULL;
        uint32_t clen = 0;
        return heap_string_view(vm, data[i * 2u + 1u], &cb, &clen) &&
               class_type_matches(p, len, cb, clen);
      }
    }
  }
  return false;
}

static TjValue builtin_type_check(VM *vm, uint32_t arg_base) {
  TjValue value = vm->stack[arg_base];
  const uint8_t *tb = NULL;
  uint32_t tlen = 0;
  if (!heap_string_view(vm, vm->stack[arg_base + 1u], &tb, &tlen)) {
    vm_fail(vm, "type_check expects a type string");
  }
  if (!type_match_value(vm, value, tb, 0, tlen, 0)) {
    vm_fail(vm, "type error: value does not match type '%.*s'", (int)tlen,
            (const char *)tb);
  }
  return value;
}

static uint32_t regex_parse_flags(VM *vm, TjValue flags_val) {
  if (flags_val == TJ_NIL) {
    return 0;
  }
  const uint8_t *fb = NULL;
  uint32_t flen = 0;
  if (!heap_string_view(vm, flags_val, &fb, &flen)) {
    vm_fail(vm, "regex flags must be a string");
  }
  uint32_t flags = 0;
  for (uint32_t i = 0; i < flen; i++) {
    switch (fb[i]) {
      case 'i': flags |= 1u; break;
      case 'g': flags |= 2u; break;
      case 'm': flags |= 4u; break;
      default:
        vm_fail(vm, "unsupported regex flag '%c'", (char)fb[i]);
    }
  }
  return flags;
}

static TjValue builtin_regex_new(VM *vm, uint32_t arg_base, uint32_t argc) {
  if (heap_kind_of(vm, vm->stack[arg_base]) == HJ_REGEX) {
    return vm->stack[arg_base];
  }
  const uint8_t *pat = NULL;
  uint32_t plen = 0;
  if (!heap_string_view(vm, vm->stack[arg_base], &pat, &plen)) {
    vm_fail(vm, "regex() expects a pattern string");
  }
  uint32_t flags = argc >= 2u
                       ? regex_parse_flags(vm, vm->stack[arg_base + 1u])
                       : 0u;
  if (plen && memchr(pat, '\0', plen)) {
    vm_fail(vm, "regex pattern contains NUL byte");
  }
  char *copy = malloc((size_t)plen + 1u);
  if (!copy) {
    vm_fail(vm, "out of memory in regex()");
  }
  if (plen) {
    memcpy(copy, pat, plen);
  }
  copy[plen] = '\0';
  regex_t re;
  int cflags = REG_EXTENDED | ((flags & 1u) ? REG_ICASE : 0) |
               ((flags & 4u) ? REG_NEWLINE : 0);
  int rc = regcomp(&re, copy, cflags);
  if (rc != 0) {
    char msg[128];
    regerror(rc, &re, msg, sizeof(msg));
    free(copy);
    vm_fail(vm, "invalid regex: %s", msg);
  }
  regfree(&re);
  TjValue result = heap_make_regex(vm, (const uint8_t *)copy, plen, flags);
  free(copy);
  return result;
}

static void regex_get_pattern(VM *vm, TjValue value, const uint8_t **pat,
                              uint32_t *plen, uint32_t *flags) {
  if (heap_regex_view(vm, value, pat, plen, flags)) {
    return;
  }
  if (heap_string_view(vm, value, pat, plen)) {
    *flags = 0;
    return;
  }
  vm_fail(vm, "regex operation expects a regex literal or pattern string");
}

static void regex_compile(VM *vm, const uint8_t *pat, uint32_t plen,
                          uint32_t flags, regex_t *re) {
  if (plen && memchr(pat, '\0', plen)) {
    vm_fail(vm, "regex pattern contains NUL byte");
  }
  char *copy = malloc((size_t)plen + 1u);
  if (!copy) {
    vm_fail(vm, "out of memory compiling regex");
  }
  if (plen) {
    memcpy(copy, pat, plen);
  }
  copy[plen] = '\0';
  int cflags = REG_EXTENDED | ((flags & 1u) ? REG_ICASE : 0) |
               ((flags & 4u) ? REG_NEWLINE : 0);
  int rc = regcomp(re, copy, cflags);
  if (rc != 0) {
    char msg[128];
    regerror(rc, re, msg, sizeof(msg));
    free(copy);
    vm_fail(vm, "invalid regex: %s", msg);
  }
  free(copy);
}

static TjValue regex_substring(VM *vm, TjValue text_val, uint32_t start,
                               uint32_t len) {
  TjValue out = heap_make_string_uninit(vm, len);
  const uint8_t *tb = NULL;
  uint32_t tlen = 0;
  heap_string_view(vm, text_val, &tb, &tlen);
  if (len) {
    memcpy((uint8_t *)(vm->heap + tj_heap_cell(out) + 1u), tb + start, len);
  }
  return out;
}

static TjValue builtin_regex_simple(VM *vm, uint32_t bid, uint32_t arg_base) {
  const uint8_t *pat = NULL;
  uint32_t plen = 0;
  uint32_t flags = 0;
  regex_get_pattern(vm, vm->stack[arg_base], &pat, &plen, &flags);
  const uint8_t *text = NULL;
  uint32_t tlen = 0;
  if (!heap_string_view(vm, vm->stack[arg_base + 1u], &text, &tlen)) {
    vm_fail(vm, "regex operation expects a text string");
  }
  if (tlen && memchr(text, '\0', tlen)) {
    /* POSIX regex cannot see through NUL; reject for deterministic results. */
    vm_fail(vm, "regex input contains NUL byte");
  }
  regex_t re;
  regex_compile(vm, pat, plen, flags, &re);
  regmatch_t rm;
  int rc = regexec(&re, (const char *)text, 1, &rm, 0);
  if (bid == BI_REGEX_MATCH) {
    regfree(&re);
    return bool_value(rc == 0 && rm.rm_so == 0 &&
                      (uint32_t)rm.rm_eo == tlen);
  }
  if (bid == BI_REGEX_SEARCH) {
    regfree(&re);
    return bool_value(rc == 0);
  }
  if (bid == BI_REGEX_INDEX) {
    regfree(&re);
    if (rc != 0) {
      return tj_make_int(-1);
    }
    if (rm.rm_so < 0 || rm.rm_so > TJ_INT_MAX) {
      vm_fail(vm, "regex match index out of range");
    }
    return tj_make_int((int32_t)rm.rm_so);
  }
  /* BI_REGEX_FIND */
  regfree(&re);
  if (rc != 0) {
    return TJ_NIL;
  }
  return regex_substring(vm, vm->stack[arg_base + 1u], (uint32_t)rm.rm_so,
                         (uint32_t)(rm.rm_eo - rm.rm_so));
}

static void append_bytes(VM *vm, char **buf, size_t *len, size_t *cap,
                         const uint8_t *src, size_t n) {
  if (*len + n + 1u > *cap) {
    size_t nc = *cap ? *cap : 64u;
    while (nc < *len + n + 1u) {
      nc *= 2u;
    }
    char *nb = realloc(*buf, nc);
    if (!nb) {
      vm_fail(vm, "out of memory");
    }
    *buf = nb;
    *cap = nc;
  }
  if (n) {
    memcpy(*buf + *len, src, n);
    *len += n;
  }
}

static TjValue builtin_regex_replace(VM *vm, uint32_t arg_base) {
  const uint8_t *pat = NULL;
  uint32_t plen = 0;
  uint32_t flags = 0;
  regex_get_pattern(vm, vm->stack[arg_base], &pat, &plen, &flags);
  const uint8_t *text = NULL;
  uint32_t tlen = 0;
  const uint8_t *repl = NULL;
  uint32_t rlen = 0;
  if (!heap_string_view(vm, vm->stack[arg_base + 1u], &text, &tlen) ||
      !heap_string_view(vm, vm->stack[arg_base + 2u], &repl, &rlen)) {
    vm_fail(vm, "regex_replace expects strings");
  }
  if ((tlen && memchr(text, '\0', tlen)) ||
      (rlen && memchr(repl, '\0', rlen))) {
    vm_fail(vm, "regex_replace does not accept NUL bytes");
  }
  uint8_t *tc = malloc((size_t)tlen + 1u);
  uint8_t *rcopy = malloc((size_t)rlen + 1u);
  if (!tc || !rcopy) {
    free(tc);
    free(rcopy);
    vm_fail(vm, "out of memory in regex_replace");
  }
  if (tlen) memcpy(tc, text, tlen);
  tc[tlen] = 0;
  if (rlen) memcpy(rcopy, repl, rlen);
  rcopy[rlen] = 0;
  regex_t re;
  regex_compile(vm, pat, plen, flags, &re);
  char *out = NULL;
  size_t olen = 0;
  size_t ocap = 0;
  uint32_t pos = 0;
  uint32_t last = 0;
  bool global = (flags & 2u) != 0;
  regmatch_t pm[10];
  for (;;) {
    if (pos > tlen) {
      break;
    }
    int eflags = pos > 0 ? REG_NOTBOL : 0;
    int rc = regexec(&re, (const char *)(tc + pos), 10, pm, eflags);
    if (rc != 0) {
      break;
    }
    uint32_t ms = pos + (uint32_t)pm[0].rm_so;
    uint32_t me = pos + (uint32_t)pm[0].rm_eo;
    append_bytes(vm, &out, &olen, &ocap, tc + last, ms - last);
    for (uint32_t i = 0; i < rlen; i++) {
      if ((rcopy[i] == '$' || rcopy[i] == '\\') && i + 1u < rlen &&
          rcopy[i + 1u] >= '0' && rcopy[i + 1u] <= '9') {
        uint32_t gi = (uint32_t)(rcopy[i + 1u] - '0');
        i++;
        if (gi < 10u && pm[gi].rm_so >= 0) {
          uint32_t gs = pos + (uint32_t)pm[gi].rm_so;
          uint32_t ge = pos + (uint32_t)pm[gi].rm_eo;
          append_bytes(vm, &out, &olen, &ocap, tc + gs, ge - gs);
        }
      } else {
        append_bytes(vm, &out, &olen, &ocap, &rcopy[i], 1u);
      }
    }
    last = me;
    if (!global) {
      break;
    }
    if (me == ms) {
      if (me >= tlen) {
        break;
      }
      append_bytes(vm, &out, &olen, &ocap, tc + me, 1u);
      last = me + 1u;
      pos = me + 1u;
    } else {
      pos = me;
    }
  }
  if (last < tlen) {
    append_bytes(vm, &out, &olen, &ocap, tc + last, tlen - last);
  }
  regfree(&re);
  free(tc);
  free(rcopy);
  TjValue result =
      heap_make_string(vm, (const uint8_t *)(out ? out : ""), (uint32_t)olen);
  free(out);
  return result;
}

static TjValue builtin_regex_split(VM *vm, uint32_t arg_base) {
  const uint8_t *pat = NULL;
  uint32_t plen = 0;
  uint32_t flags = 0;
  regex_get_pattern(vm, vm->stack[arg_base], &pat, &plen, &flags);
  const uint8_t *text = NULL;
  uint32_t tlen = 0;
  if (!heap_string_view(vm, vm->stack[arg_base + 1u], &text, &tlen)) {
    vm_fail(vm, "regex_split expects a text string");
  }
  if (tlen && memchr(text, '\0', tlen)) {
    vm_fail(vm, "regex_split does not accept NUL bytes");
  }
  uint8_t *tc = malloc((size_t)tlen + 1u);
  if (!tc) {
    vm_fail(vm, "out of memory in regex_split");
  }
  if (tlen) memcpy(tc, text, tlen);
  tc[tlen] = 0;
  regex_t re;
  regex_compile(vm, pat, plen, flags, &re);
  uint32_t cap = 8u;
  uint32_t count = 0;
  uint32_t *starts = malloc((size_t)cap * sizeof(uint32_t));
  uint32_t *lens = malloc((size_t)cap * sizeof(uint32_t));
  if (!starts || !lens) {
    free(starts);
    free(lens);
    free(tc);
    regfree(&re);
    vm_fail(vm, "out of memory in regex_split");
  }
  uint32_t pos = 0;
  uint32_t last = 0;
  for (;;) {
    if (pos > tlen) {
      break;
    }
    int eflags = pos > 0 ? REG_NOTBOL : 0;
    regmatch_t rm;
    int rc = regexec(&re, (const char *)(tc + pos), 1, &rm, eflags);
    if (rc != 0) {
      break;
    }
    uint32_t ms = pos + (uint32_t)rm.rm_so;
    uint32_t me = pos + (uint32_t)rm.rm_eo;
    if (count == cap) {
      cap *= 2u;
      uint32_t *ns = realloc(starts, (size_t)cap * sizeof(uint32_t));
      uint32_t *nl = realloc(lens, (size_t)cap * sizeof(uint32_t));
      if (!ns || !nl) {
        free(ns ? ns : starts);
        free(nl ? nl : lens);
        free(tc);
        regfree(&re);
        vm_fail(vm, "out of memory in regex_split");
      }
      starts = ns;
      lens = nl;
    }
    starts[count] = last;
    lens[count] = ms - last;
    count++;
    last = me;
    if (me == ms) {
      if (me >= tlen) {
        break;
      }
      pos = me + 1u;
    } else {
      pos = me;
    }
  }
  starts[count] = last;
  lens[count] = tlen - last;
  count++;
  regfree(&re);
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + count);
  for (uint32_t i = 0; i < count; i++) {
    vm->stack[save + i] = TJ_NIL;
  }
  vm->sp = save + count;
  for (uint32_t i = 0; i < count; i++) {
    vm->stack[save + i] =
        heap_make_string(vm, tc + starts[i], lens[i]);
  }
  TjValue arr = heap_make_array_from_stack(vm, save, count);
  vm->sp = save;
  free(starts);
  free(lens);
  free(tc);
  return arr;
}

static TjValue vm_builtin_call(VM *vm, uint32_t bid, uint32_t arg_base,
                               uint32_t argc) {
  vm->builtin_calls++;
  if (bid >= BI_COUNT || !tj_builtin_arity_ok(bid, argc)) {
    vm_fail(vm, "wrong number of arguments for builtin %u", bid);
  }
  if (bid >= BI_INT_ARRAY && bid <= BI_FLOAT64_ARRAY) {
    return builtin_typed_array(vm, bid, arg_base, argc);
  }
  switch (bid) {
    case BI_PRINT:
      tj_io_lock();
      for (uint32_t i = 0; i < argc; i++) {
        if (i) {
          fputc(' ', vm->out);
        }
        vm_print_value(vm->out, vm, vm->stack[arg_base + i], false, 0);
      }
      fputc('\n', vm->out);
      tj_io_unlock();
      return TJ_NIL;
    case BI_LEN: {
      TjValue v = vm->stack[arg_base];
      int kind = heap_kind_of(vm, v);
      if (kind == HJ_STRING) {
        uint32_t len = 0;
        heap_string_view(vm, v, NULL, &len);
        return tj_make_int((int32_t)len);
      }
      if (kind == HJ_ARRAY) {
        return tj_make_int((int32_t)hj_count(vm->heap[tj_heap_cell(v)]));
      }
      if (kind == HJ_TYPED_ARRAY) {
        uint32_t rlen = 0;
        if (heap_raw_slice_view(vm, v, NULL, NULL, &rlen)) {
          return tj_make_int((int32_t)rlen);
        }
        if (heap_raw_ptr_view(vm, v, NULL, NULL)) {
          vm_fail(vm, "len() is not defined for raw_ptr");
        }
        uint32_t len = 0;
        heap_typed_array_view(vm, v, NULL, &len, NULL);
        return tj_make_int((int32_t)len);
      }
      if (kind == HJ_OBJECT) {
        return tj_make_int((int32_t)heap_object_len(vm, v));
      }
      if (kind == HJ_MAP) {
        uint32_t pairs = 0;
        heap_map_view(vm, v, &pairs, NULL);
        return tj_make_int((int32_t)pairs);
      }
      vm_fail(vm,
              "len() expects a string, array, raw_slice, object, or map");
    }
    case BI_APPEND:
      return builtin_append(vm, arg_base);
    case BI_TYPEOF: {
      TjValue tv = vm->stack[arg_base];
      if (heap_kind_of(vm, tv) == HJ_CSTRUCT) {
        uint32_t sid = hj_count(vm->heap[tj_heap_cell(tv)]);
        const char *sn = NULL;
        uint32_t snlen = 0;
        if (ffi_struct_name(vm, sid, &sn, &snlen)) {
          return heap_make_string(vm, (const uint8_t *)sn, snlen);
        }
        return heap_make_string(vm, (const uint8_t *)"struct", 6u);
      }
      const char *name = value_type_cstr(vm, vm->stack[arg_base]);
      return heap_make_string(vm, (const uint8_t *)name,
                              (uint32_t)strlen(name));
    }
    case BI_STR:
      return builtin_str(vm, vm->stack[arg_base]);
    case BI_ASSERT:
      if (tj_is_falsey(vm->stack[arg_base])) {
        vm_fail(vm, "assertion failed");
      }
      return TJ_NIL;
    case BI_ARRAY:
      return builtin_array(vm, arg_base);
    case BI_CHAR_CODE:
      return builtin_char_code(vm, arg_base);
    case BI_STR_SLICE:
      return builtin_str_slice(vm, arg_base);
    case BI_STR_FIND:
      return builtin_str_find(vm, arg_base);
    case BI_STR_REPLACE:
      return builtin_str_replace(vm, arg_base);
    case BI_STR_COUNT:
      return builtin_str_count(vm, arg_base);
    case BI_SEQ_GET:
      return builtin_seq_get(vm, arg_base);
    case BI_ARRAY_CONCAT:
      return builtin_array_concat(vm, arg_base);
    case BI_SEQ_SLICE:
      return builtin_seq_slice(vm, arg_base);
    case BI_SEQ_GET_OPT:
      return builtin_seq_get_opt(vm, arg_base);
    case BI_OBJ_GET_OPT:
      return builtin_obj_get_opt(vm, arg_base);
    case BI_OBJ_REST:
      return builtin_obj_rest(vm, arg_base);
    case BI_OBJECT_MERGE:
      return builtin_object_merge(vm, arg_base);
    case BI_OBJECT_PUT:
      return builtin_object_put(vm, arg_base);
    case BI_MAP_NEW:
      return builtin_map_new(vm, arg_base, argc);
    case BI_MAP_SET:
      return builtin_map_set(vm, arg_base);
    case BI_MAP_GET:
      return builtin_map_get(vm, arg_base);
    case BI_MAP_HAS:
      return builtin_map_has(vm, arg_base);
    case BI_MAP_DELETE:
      return builtin_map_delete(vm, arg_base);
    case BI_MAP_KEYS:
      return builtin_map_keys_values(vm, arg_base, true);
    case BI_MAP_VALUES:
      return builtin_map_keys_values(vm, arg_base, false);
    case BI_NESTED_SET:
      return builtin_nested_set(vm, arg_base);
    case BI_TYPE_CHECK:
      return builtin_type_check(vm, arg_base);
    case BI_REGEX_NEW:
      return builtin_regex_new(vm, arg_base, argc);
    case BI_REGEX_MATCH:
    case BI_REGEX_SEARCH:
    case BI_REGEX_FIND:
    case BI_REGEX_INDEX:
      return builtin_regex_simple(vm, bid, arg_base);
    case BI_REGEX_REPLACE:
      return builtin_regex_replace(vm, arg_base);
    case BI_REGEX_SPLIT:
      return builtin_regex_split(vm, arg_base);
    case BI_AWAIT:
    case BI_JOIN:
      return builtin_await(vm, arg_base);
    case BI_YIELD:
      return builtin_yield(vm, arg_base);
    case BI_SPAWN:
      return builtin_spawn(vm, arg_base);
    case BI_RESUME:
      return builtin_resume(vm, arg_base, argc);
    case BI_SEND:
      return builtin_resume(vm, arg_base, 2u);
    case BI_COROUTINE_DONE: {
      TjFiber *f = fiber_from_handle(vm, vm->stack[arg_base]);
      return bool_value(f->state == TJ_FIBER_DONE ||
                        f->state == TJ_FIBER_DEAD);
    }
    case BI_TASK_DONE:
      return builtin_task_done(vm, arg_base);
    case BI_TASK_CANCEL:
      return builtin_task_cancel(vm, arg_base);
    case BI_AWAIT_ALL:
      return builtin_await_all(vm, arg_base);
    case BI_AWAIT_ANY:
      return builtin_await_any(vm, arg_base);
    case BI_AWAIT_TIMEOUT:
      return builtin_await_timeout(vm, arg_base);
    case BI_RUN_EVENT_LOOP:
      return builtin_run_event_loop(vm, arg_base, argc);
    case BI_SLEEP_ASYNC:
      return builtin_sleep_async(vm, arg_base);
    case BI_ASYNC_PENDING:
      return builtin_async_pending(vm);
    case BI_RANDOM:
      return builtin_random(vm, arg_base, argc);
    case BI_ARG:
      if (argc == 0u) {
        return vm->cfg.nargs ? tj_make_int(vm->cfg.args[0]) : TJ_NIL;
      } else {
        int32_t idx = builtin_int_arg(vm, arg_base, 0, "arg");
        if (idx < 0 || (uint32_t)idx >= vm->cfg.nargs) {
          return TJ_NIL;
        }
        return tj_make_int(vm->cfg.args[idx]);
      }
    case BI_INT:
      return numeric_convert(vm, NUM_INT29, vm->stack[arg_base]);
    case BI_I8:
      return numeric_convert(vm, NUM_I8, vm->stack[arg_base]);
    case BI_I16:
      return numeric_convert(vm, NUM_I16, vm->stack[arg_base]);
    case BI_I32:
      return numeric_convert(vm, NUM_I32, vm->stack[arg_base]);
    case BI_I64:
      return numeric_convert(vm, NUM_I64, vm->stack[arg_base]);
    case BI_U8:
      return numeric_convert(vm, NUM_U8, vm->stack[arg_base]);
    case BI_U16:
      return numeric_convert(vm, NUM_U16, vm->stack[arg_base]);
    case BI_U32:
      return numeric_convert(vm, NUM_U32, vm->stack[arg_base]);
    case BI_U64:
      return numeric_convert(vm, NUM_U64, vm->stack[arg_base]);
    case BI_F32:
      return numeric_convert(vm, NUM_F32, vm->stack[arg_base]);
    case BI_F64:
      return numeric_convert(vm, NUM_F64, vm->stack[arg_base]);
    case BI_SQRT:
      return builtin_sqrt(vm, vm->stack[arg_base]);
    case BI_ABS:
    case BI_FABS:
    case BI_FLOOR:
    case BI_CEIL:
    case BI_ROUND:
    case BI_TRUNC:
    case BI_SIGN:
    case BI_CBRT:
    case BI_EXP:
    case BI_EXP2:
    case BI_EXPM1:
    case BI_LOG:
    case BI_LOG2:
    case BI_LOG10:
    case BI_LOG1P:
    case BI_SIN:
    case BI_COS:
    case BI_TAN:
    case BI_ASIN:
    case BI_ACOS:
    case BI_ATAN:
    case BI_ATAN2:
    case BI_SINH:
    case BI_COSH:
    case BI_TANH:
    case BI_ASINH:
    case BI_ACOSH:
    case BI_ATANH:
    case BI_POW:
    case BI_HYPOT:
    case BI_FMOD:
    case BI_REMAINDER:
    case BI_COPYSIGN:
    case BI_FMA:
    case BI_LDEXP:
    case BI_SCALBN:
    case BI_FREXP:
    case BI_MODF:
    case BI_DEGREES:
    case BI_DEG:
    case BI_RADIANS:
    case BI_RAD:
    case BI_ISNAN:
    case BI_ISINF:
    case BI_ISFINITE:
    case BI_SIGNBIT:
    case BI_ERF:
    case BI_ERFC:
    case BI_GAMMA:
    case BI_LGAMMA:
    case BI_FROUND:
    case BI_CLZ32:
    case BI_IMUL:
    case BI_NEXTAFTER:
    case BI_ISCLOSE:
    case BI_GCD:
    case BI_LCM:
    case BI_ISQRT:
    case BI_CLAMP:
    case BI_MIN:
    case BI_MAX:
      return builtin_math_call(vm, bid, arg_base, argc);
    case BI_PROC_SPAWN:
      return builtin_proc_spawn(vm, vm->stack[arg_base]);
    case BI_PROC_WAIT:
      return builtin_proc_wait(vm, arg_base, false);
    case BI_PROC_TRY_WAIT:
      return builtin_proc_wait(vm, arg_base, true);
    case BI_PROC_KILL:
      return builtin_proc_kill(vm, arg_base);
    case BI_STR_ARG:
      if (!vm->cfg.has_str_arg || !vm->cfg.str_arg) {
        return TJ_NIL;
      }
      return heap_make_string(vm, (const uint8_t *)vm->cfg.str_arg,
                              (uint32_t)strlen(vm->cfg.str_arg));
    case BI_READ_FILE:
      return json_read_file(vm, vm->stack[arg_base]);
    case BI_MD5_HEX:
      return json_md5_hex(vm, vm->stack[arg_base]);
    case BI_JSON_PARSE:
      return json_parse_value(vm, vm->stack[arg_base]);
    case BI_JSON_STRINGIFY:
      return json_stringify_value(vm, vm->stack[arg_base]);
    case BI_RAW_ALLOC:
      return builtin_raw_alloc(vm, arg_base);
    case BI_RAW_NULL:
      return builtin_raw_null(vm, arg_base);
    case BI_RAW_PTR_OF:
      return builtin_raw_ptr_of(vm, arg_base);
    case BI_RAW_SLICE_OF:
      return builtin_raw_slice_of(vm, arg_base);
    case BI_RAW_FREE_MEMORY:
      return builtin_raw_free_memory(vm, arg_base);
    case BI_RAW_ADDRESS:
      return builtin_raw_address(vm, arg_base);
    case BI_RAW_PTR_FROM_ADDRESS:
      return builtin_raw_ptr_from_address(vm, arg_base);
    case BI_RAW_SLICE_FROM_ADDRESS:
      return builtin_raw_slice_from_address(vm, arg_base);
    default:
      {
        TjValue pthread_result = TJ_NIL;
        if (pthread_builtin_call(vm, bid, arg_base, argc,
                                 &pthread_result)) {
          return pthread_result;
        }
        TjValue os_result = TJ_NIL;
        if (os_builtin_call(vm, bid, arg_base, argc, &os_result)) {
          return os_result;
        }
        TjValue net_result = TJ_NIL;
        if (net_builtin_call(vm, bid, arg_base, argc, &net_result)) {
          return net_result;
        }
        vm_fail(vm, "unknown builtin %u", bid);
      }
  }
}

TjValue tj_rt_builtin(VM *vm, uint32_t bid, uint32_t base, uint32_t argc) {
  if (bid >= BI_COUNT) {
    vm_fail(vm, "unknown builtin %u", bid);
  }
  return vm_builtin_call(vm, bid, base, argc);
}

/* ========================================================================= */
/* Call dispatch                                                             */
/* ========================================================================= */

static TjValue vm_call(VM *vm, uint32_t fid, uint32_t arg_base, uint32_t argc);
static TjValue vm_call_env(VM *vm, uint32_t fid, uint32_t arg_base,
                           uint32_t argc, TjValue closure_env);
static TjValue interp_exec(VM *vm, uint32_t fid, uint32_t frame_base);
static TjValue interp_exec_at(VM *vm, uint32_t fid, uint32_t frame_base,
                              uint32_t start_pc);

TjFuncRuntime *vm_func_rt(VM *vm, uint32_t fid) {
  if (!vm || fid >= vm->prog->nfuncs) {
    return NULL;
  }
  if (!vm->func_rt) {
    uint32_t n = vm->prog->nfuncs ? vm->prog->nfuncs : 1u;
    vm->func_rt_map = calloc(n, sizeof(uint32_t));
    uint32_t cap = n + 1u;
    if (cap > 16u) {
      cap = 16u;
    }
    vm->func_rt = calloc(cap, sizeof(TjFuncRuntime));
    if (!vm->func_rt_map || !vm->func_rt) {
      free(vm->func_rt_map);
      free(vm->func_rt);
      vm->func_rt_map = NULL;
      vm->func_rt = NULL;
      vm_fail(vm, "out of memory allocating JIT function state");
    }
    vm->func_rt_cap = cap;
    vm->func_rt_count = 1u; /* slot 0 unused; map stores byte offsets */
  }
  uint32_t off = vm->func_rt_map[fid];
  if (!off) {
    if (vm->func_rt_count == vm->func_rt_cap) {
      uint32_t max_cap = vm->prog->nfuncs + 1u;
      uint32_t next = vm->func_rt_cap * 2u;
      if (next > max_cap) {
        next = max_cap;
      }
      TjFuncRuntime *grown =
          realloc(vm->func_rt, (size_t)next * sizeof(TjFuncRuntime));
      if (!grown) {
        vm_fail(vm, "out of memory growing JIT function state");
      }
      vm->func_rt = grown;
      vm->func_rt_cap = next;
    }
    uint32_t slot = vm->func_rt_count++;
    memset(&vm->func_rt[slot], 0, sizeof(TjFuncRuntime));
    off = slot * (uint32_t)sizeof(TjFuncRuntime);
    vm->func_rt_map[fid] = off;
    return &vm->func_rt[slot];
  }
  return &vm->func_rt[off / (uint32_t)sizeof(TjFuncRuntime)];
}

const TjFuncRuntime *vm_func_rt_const(const VM *vm, uint32_t fid) {
  if (!vm || !vm->func_rt || !vm->func_rt_map ||
      fid >= vm->prog->nfuncs) {
    return NULL;
  }
  uint32_t off = vm->func_rt_map[fid];
  if (!off) {
    return NULL;
  }
  return &vm->func_rt[off / (uint32_t)sizeof(TjFuncRuntime)];
}

uint8_t *tj_vm_feedback(VM *vm, uint32_t fid, bool create) {
  if (!vm->func_feedback_map) {
    if (!create || fid >= vm->prog->nfuncs) {
      return NULL;
    }
    vm->func_feedback_map = calloc(vm->prog->nfuncs ? vm->prog->nfuncs : 1u,
                                   sizeof(uint32_t));
    if (!vm->func_feedback_map) {
      return NULL;
    }
    vm->func_feedback_n = vm->prog->nfuncs;
  }
  if (fid >= vm->func_feedback_n) {
    return NULL;
  }
  uint32_t idx = vm->func_feedback_map[fid];
  if (!idx) {
    if (!create) {
      return NULL;
    }
    uint32_t len = vm->prog->funcs[fid].code_len;
    uint8_t *buf = calloc(len ? len : 1u, 1u);
    if (!buf) {
      return NULL;
    }
    if (vm->feedback_count == vm->feedback_cap) {
      uint32_t next = vm->feedback_cap ? vm->feedback_cap * 2u : 8u;
      uint8_t **grown =
          realloc(vm->feedback_bufs, (size_t)next * sizeof(uint8_t *));
      if (!grown) {
        free(buf);
        return NULL;
      }
      vm->feedback_bufs = grown;
      vm->feedback_cap = next;
    }
    vm->feedback_bufs[vm->feedback_count] = buf;
    vm->func_feedback_map[fid] = vm->feedback_count + 1u;
    vm->feedback_count++;
    vm->feedback_bytes += len;
    return buf;
  }
  return vm->feedback_bufs[idx - 1u];
}

static inline void feedback_note(VM *vm, uint32_t fid, uint32_t pc_rel,
                                 uint8_t v) {
  if (!vm->func_feedback_map || fid >= vm->func_feedback_n) {
    return;
  }
  uint32_t idx = vm->func_feedback_map[fid];
  if (!idx) {
    return;
  }
  uint8_t *fb = vm->feedback_bufs[idx - 1u];
  if (!fb || pc_rel >= vm->prog->funcs[fid].code_len) {
    return;
  }
  uint8_t old = fb[pc_rel];
  if (old == TJ_FB_UNKNOWN) {
    fb[pc_rel] = v;
  } else if (old != v) {
    fb[pc_rel] = TJ_FB_POLY;
  }
}

static uint8_t feedback_container_byte(VM *vm, TjValue v) {
  if (!tj_is_heap(v)) {
    return TJ_FB_UNKNOWN;
  }
  int k = heap_kind_of(vm, v);
  if (k == HJ_ARRAY) {
    return TJ_FB_ARRAY;
  }
  if (k == HJ_TYPED_ARRAY) {
    TjNumKind ek = NUM_NONE;
    uint32_t len = 0;
    if (heap_typed_array_view(vm, v, &ek, &len, NULL)) {
      (void)len;
      return (uint8_t)(TJ_FB_TYPED_BASE | ((uint8_t)ek & 0x0Fu));
    }
    uintptr_t addr = 0;
    if (heap_raw_ptr_view(vm, v, &ek, &addr)) {
      (void)addr;
      return (uint8_t)(TJ_FB_RAW_PTR_BASE | ((uint8_t)ek & 0x0Fu));
    }
    if (heap_raw_slice_view(vm, v, &ek, &addr, &len)) {
      (void)addr;
      (void)len;
      return (uint8_t)(TJ_FB_RAW_SLICE_BASE | ((uint8_t)ek & 0x0Fu));
    }
  }
  if (k == HJ_OBJECT) {
    uint32_t count = heap_object_len(vm, v);
    if (count <= 15u) {
      return (uint8_t)(TJ_FB_OBJECT_BASE | count);
    }
  }
  return TJ_FB_OTHER;
}

TjValue tj_rt_call(VM *vm, uint32_t fid, uint32_t base, uint32_t argc) {
  return vm_call(vm, fid, base, argc);
}

static TjValue vm_call(VM *vm, uint32_t fid, uint32_t arg_base, uint32_t argc) {
  return vm_call_env(vm, fid, arg_base, argc, TJ_NIL);
}

static TjValue vm_call_value_array(VM *vm, TjValue fn, TjValue args_array) {
  uint32_t argc = heap_array_len(vm, args_array);
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + argc);
  TjValue *args = heap_array_data(vm, args_array);
  if (argc) {
    memcpy(vm->stack + save, args, (size_t)argc * sizeof(TjValue));
  }
  vm->sp = save + argc;
  uint32_t fid = 0;
  uint32_t count = 0;
  TjValue *env = NULL;
  if (!heap_closure_view(vm, fn, &fid, &count, &env)) {
    vm->sp = save;
    vm_fail(vm, "attempt to call a non-function value");
  }
  (void)count;
  (void)env;
  TjValue r;
  if (fid >= TJ_BUILTIN_BASE) {
    uint32_t bid = fid & 0x7FFFu;
    if (bid >= BI_COUNT) {
      vm->sp = save;
      vm_fail(vm, "unknown builtin %u", bid);
    }
    r = vm_builtin_call(vm, bid, save, argc);
  } else {
    r = vm_call_env(vm, fid, save, argc, fn);
  }
  vm->sp = save;
  return r;
}

TjValue tj_rt_callv(VM *vm, TjValue fn, uint32_t arg_base, uint32_t argc) {
  uint32_t fid = 0;
  uint32_t env_count = 0;
  TjValue *env = NULL;
  if (!heap_closure_view(vm, fn, &fid, &env_count, &env)) {
    vm_fail(vm, "attempt to call a non-function value");
  }
  (void)env_count;
  (void)env;
  if (fid >= TJ_BUILTIN_BASE) {
    uint32_t bid = fid & 0x7FFFu;
    if (bid >= BI_COUNT) {
      vm_fail(vm, "unknown builtin %u", bid);
    }
    return vm_builtin_call(vm, bid, arg_base, argc);
  }
  return vm_call_env(vm, fid, arg_base, argc, fn);
}

TjValue tj_rt_callva(VM *vm, TjValue fn, TjValue args_array) {
  return vm_call_value_array(vm, fn, args_array);
}

static TjValue vm_call_env(VM *vm, uint32_t fid, uint32_t arg_base,
                           uint32_t argc, TjValue closure_env) {
  if (fid >= vm->prog->nfuncs) {
    vm_fail(vm, "call to invalid function id %u", fid);
  }
  /*
   * force_direct_call is a one-shot marker used by fiber_entry so only the
   * fiber's root function runs on the freshly created fiber stack. Nested
   * calls inside the body must still create child tasks/threads normally.
   */
  bool direct_call = vm->force_direct_call;
  vm->force_direct_call = false;
  TjFunc *fn = &vm->prog->funcs[fid];
  /*
   * Program.funcs is immutable (and may live in a shared read-only artifact).
   * All mutable per-function JIT state lives in this VM's side table, which
   * is allocated lazily only when JIT is actually available and enabled.
   */
  TjFuncRuntime *fn_rt = NULL;
  if (vm->cfg.enable_jit && vm->jit_available) {
    fn_rt = vm_func_rt(vm, fid);
  }
  if (argc < fn->min_arity ||
      (!fn->variadic && argc > fn->arity)) {
    if (fn->min_arity == fn->arity && !fn->variadic) {
      vm_fail(vm, "function '%.*s' expects %u argument%s, got %u",
              (int)fn->name_len, func_name(vm, fid), fn->arity,
              fn->arity == 1u ? "" : "s", argc);
    }
    vm_fail(vm, "function '%.*s' expects %u..%u arguments, got %u",
            (int)fn->name_len, func_name(vm, fid), fn->min_arity,
            fn->variadic ? 255u : (uint32_t)fn->arity, argc);
  }
  if ((fn->reserved & TJ_FUNC_PTHREAD) != 0 && !direct_call) {
    if (vm->pthread_force_once && vm->pthread_force_fid == fid) {
      vm->pthread_force_once = false;
    } else {
      return pthread_spawn_call(vm, fid, closure_env, arg_base, argc);
    }
  }
  if ((fn->reserved & TJ_FUNC_META_FFI_CTOR) != 0) {
    return ffi_construct(vm, fn->reserved2, arg_base, argc);
  }
  if ((fn->reserved & TJ_FUNC_META_FFI_FN) != 0) {
    return ffi_call_extern(vm, fn->reserved2, arg_base, argc);
  }
  if ((fn->flags & F_COROUTINE) && !direct_call) {
    bool is_async = (fn->reserved & 1u) != 0;
    return vm_new_fiber(vm, fid, closure_env, argc, vm->stack + arg_base,
                        is_async);
  }

  uint32_t frame_base = vm->sp;
  uint32_t reg_off = (fn->flags & F_CLOSURE) ? 1u : 0u;
  vm_ensure_stack(vm, frame_base + fn->nregs);
  for (uint32_t i = 0; i < fn->nregs; i++) {
    vm->stack[frame_base + i] = TJ_NIL;
  }
  if (reg_off) {
    vm->stack[frame_base] = closure_env;
  }
  uint32_t fixed = fn->variadic ? (uint32_t)fn->arity - 1u : fn->arity;
  uint32_t copy_n = argc < fixed ? argc : fixed;
  for (uint32_t i = 0; i < copy_n; i++) {
    vm->stack[frame_base + reg_off + i] = vm->stack[arg_base + i];
  }
  for (uint32_t i = copy_n; i < fixed; i++) {
    vm->stack[frame_base + reg_off + i] =
        (fn->flags & F_DEFAULT_ARGS) ? TJ_MISSING : TJ_NIL;
  }
  vm->sp = frame_base + fn->nregs;
  if (vm->sp > vm->stack_peak) {
    vm->stack_peak = vm->sp;
  }
  if (fn->variadic) {
    uint32_t extra = argc > fixed ? argc - fixed : 0;
    TjValue rest = heap_make_array_from_stack(vm, arg_base + fixed, extra);
    vm->stack[frame_base + reg_off + fixed] = rest;
  }
  if (vm->depth == UINT32_MAX) {
    vm_fail(vm, "call depth limit exceeded");
  }
  vm->depth++;
  if (vm->depth > vm->depth_peak) {
    vm->depth_peak = vm->depth;
  }

  uint32_t prev_fn = vm->cur_fn;
  vm->cur_fn = fid;

  if (fn_rt &&
      !((fn->flags | fn_rt->flags) & (F_COMPILED | F_JIT_DISABLED)) &&
      vm->cfg.enable_jit && vm->jit_available) {
    if (fn_rt->hot < 65535u) {
      fn_rt->hot++;
    }
    uint32_t threshold = vm->cfg.jit_threshold ? vm->cfg.jit_threshold : 1u;
    if (fn_rt->hot >= threshold) {
      tj_jit_compile(vm, fid, -1);
    } else if (fn_rt->hot >= (threshold > 1u ? threshold / 2u : 1u)) {
      (void)tj_vm_feedback(vm, fid, true);
    }
  }

  TjValue result;
  if (fn_rt && (fn_rt->flags & F_COMPILED)) {
    vm->jit_calls++;
    vm->jit_depth++;
    if (vm->jit_depth > vm->jit_depth_peak) {
      vm->jit_depth_peak = vm->jit_depth;
    }
    typedef TjValue (*JitEntry)(VM *, uint32_t *);
    JitEntry entry = (JitEntry)fn_rt->jit_code;
    result = entry(vm, vm->stack + frame_base);
    vm->jit_depth--;
  } else {
    vm->interp_calls++;
    result = interp_exec(vm, fid, frame_base);
  }

  vm->cur_fn = prev_fn;
  vm->sp = frame_base;
  vm->depth--;
  return result;
}

/* ========================================================================= */
/* Interpreter                                                               */
/* ========================================================================= */

typedef TjValue (*JitEntryFn)(VM *, uint32_t *);

static void vm_ensure_globals(VM *vm) {
  if (vm->globals) {
    return;
  }
  uint32_t cap = vm->prog->nkeys ? vm->prog->nkeys : 1u;
  vm->globals = malloc((size_t)cap * sizeof(TjValue));
  if (!vm->globals) {
    vm_fail(vm, "out of memory creating module globals");
  }
  for (uint32_t i = 0; i < cap; i++) {
    vm->globals[i] = TJ_NIL;
  }
  vm->globals_cap = cap;
}

TjValue tj_rt_getglobal(VM *vm, uint32_t key) {
  vm_ensure_globals(vm);
  if (key >= vm->globals_cap) {
    vm_fail(vm, "internal error: bad module global index");
  }
  return vm->globals[key];
}

TjValue tj_rt_setglobal(VM *vm, uint32_t key, TjValue value) {
  vm_ensure_globals(vm);
  if (key >= vm->globals_cap) {
    vm_fail(vm, "internal error: bad module global index");
  }
  vm->globals[key] = value;
  return value;
}

static bool interp_try_osr(VM *vm, uint32_t fid, uint32_t frame_base,
                           uint32_t target_rel, uint32_t backedges,
                           TjValue *out) {
  if (!vm->cfg.enable_jit || !vm->jit_available) {
    return false;
  }
  TjFunc *fn = &vm->prog->funcs[fid];
  TjFuncRuntime *fn_rt = vm_func_rt(vm, fid);
  if (((fn->flags | fn_rt->flags) &
       (F_COMPILED | F_JIT_DISABLED | F_COMPILING)) ||
      !vm->cfg.enable_jit || !vm->jit_available) {
    return false;
  }
  uint32_t threshold = vm->cfg.jit_threshold ? vm->cfg.jit_threshold : 1u;
  /*
   * Give a loop enough interpreted backedges to populate feedback for every
   * site in that loop before compiling.  Short first loops (KMP prefix build
   * is <= 48 iterations for short loops) no longer trigger an early
   * OSR compile before the function's later scan loop has executed; those
   * functions instead compile at the normal call entry with complete
   * feedback.  Long single-call loops still enter through OSR after 64
   * backedges, which is negligible for a hot loop.
   */
  uint32_t half = threshold > 1u ? threshold / 2u : 1u;
  if (backedges >= half) {
    (void)tj_vm_feedback(vm, fid, true);
  }
  uint32_t osr_threshold = threshold < 64u ? 64u : threshold;
  if (backedges < threshold) {
    return false;
  }
  if (backedges < osr_threshold) {
    const TjFunc *fn = &vm->prog->funcs[fid];
    const uint8_t *code = vm->prog->code + fn->code_off;
    uint8_t *fb = tj_vm_feedback(vm, fid, false);
    bool incomplete = fb == NULL;
    if (!incomplete) {
      for (uint32_t pc = 0; pc < fn->code_len;) {
        const uint8_t *c = code + pc;
        int len = 0;
        switch ((TjOp)c[0]) {
          case OP_CONST:
          case OP_KEY:
          case OP_ADD:
          case OP_SUB:
          case OP_MUL:
          case OP_DIV:
          case OP_MOD:
          case OP_EQ:
          case OP_NE:
          case OP_LT:
          case OP_LE:
          case OP_GT:
          case OP_GE:
          case OP_JZ:
          case OP_JNZ:
          case OP_ARRAY:
          case OP_OBJ:
          case OP_GETIDX:
          case OP_SETIDX:
          case OP_GETGLOBAL:
          case OP_SETGLOBAL:
          case OP_CALLVA:
            len = 4;
            break;
          case OP_MOV:
          case OP_NEG:
          case OP_NOT:
          case OP_JMP:
          case OP_TRY:
          case OP_GETCAP:
          case OP_SETCAP:
            len = 3;
            break;
          case OP_CALL:
          case OP_CLOSURE:
          case OP_ASM:
            len = 6;
            break;
          case OP_GETPROP:
          case OP_SETPROP:
          case OP_CALLV:
            len = 5;
            break;
          case OP_RET:
          case OP_THROW:
          case OP_GETEXC:
            len = 2;
            break;
          case OP_RETNIL:
          case OP_TRY_END:
            len = 1;
            break;
          default:
            len = 0;
            break;
        }
        if (len <= 0 || pc + (uint32_t)len > fn->code_len) {
          break;
        }
        uint8_t op = c[0];
        if ((op >= OP_ADD && op <= OP_GE) || op == OP_GETIDX ||
            op == OP_SETIDX || op == OP_GETPROP || op == OP_SETPROP) {
          if (fb[pc] == TJ_FB_UNKNOWN) {
            incomplete = true;
            break;
          }
        }
        pc += (uint32_t)len;
      }
    }
    if (incomplete) {
      return false;
    }
  }
  if (!tj_jit_compile(vm, fid, (int32_t)target_rel)) {
    return false;
  }
  if (!(fn_rt->flags & F_COMPILED) || fn_rt->osr_off == 0) {
    return false;
  }

  JitEntryFn entry =
      (JitEntryFn)((uint8_t *)fn_rt->jit_code + fn_rt->osr_off);
  vm->jit_calls++;
  vm->jit_depth++;
  if (vm->jit_depth > vm->jit_depth_peak) {
    vm->jit_depth_peak = vm->jit_depth;
  }
  *out = entry(vm, vm->stack + frame_base);
  vm->jit_depth--;
  return true;
}

static TjValue interp_exec_at(VM *vm, uint32_t fid, uint32_t frame_base,
                              volatile uint32_t start_pc) {
  const Program *p = vm->prog;
  const TjFunc *fn = &p->funcs[fid];
  const uint8_t *code = p->code;
  uint32_t pc = start_pc;
  const uint32_t end = fn->code_off + fn->code_len;
  volatile uint32_t osr_backedges = 0;

  while (pc < end) {
    const uint32_t *regs = vm->stack + frame_base;
    const uint8_t *c = code + pc;
    uint8_t op = c[0];
    switch ((TjOp)op) {
      case OP_CONST: {
        uint16_t ci = rd_u16(c + 2);
        if (ci >= p->nconsts) {
          vm_fail(vm, "internal error: bad constant index");
        }
        vm->stack[frame_base + c[1]] = vm->const_vals[ci];
        pc += 4;
        break;
      }
      case OP_KEY:
        vm->stack[frame_base + c[1]] = tj_make_int((int32_t)rd_u16(c + 2));
        pc += 4;
        break;
      case OP_MOV:
        vm->stack[frame_base + c[1]] = regs[c[2]];
        pc += 3;
        break;
      case OP_ADD:
      case OP_SUB:
      case OP_MUL:
      case OP_DIV:
      case OP_MOD:
      case OP_EQ:
      case OP_NE:
      case OP_LT:
      case OP_LE:
      case OP_GT:
      case OP_GE: {
        TjValue a = regs[c[2]];
        TjValue b = regs[c[3]];
        if (vm->func_feedback_map) {
          uint8_t fv = TJ_FB_OTHER;
          TjNumKind rk = NUM_NONE;
          uintptr_t raddr = 0;
          bool raw_arith = false;
          if ((op == OP_ADD || op == OP_SUB) &&
              heap_raw_ptr_view(vm, a, &rk, &raddr)) {
            int kb = value_num_kind(vm, b);
            if (kb != NUM_NONE && !num_is_float(kb)) {
              fv = (uint8_t)(TJ_FB_RAW_PTR_BASE | ((uint8_t)rk & 0x0Fu));
              raw_arith = true;
            }
          } else if (op == OP_ADD &&
                     heap_raw_ptr_view(vm, b, &rk, &raddr)) {
            int ka = value_num_kind(vm, a);
            if (ka != NUM_NONE && !num_is_float(ka)) {
              fv = (uint8_t)(TJ_FB_RAW_PTR_BASE | ((uint8_t)rk & 0x0Fu));
              raw_arith = true;
            }
          }
          (void)raddr;
          bool int_a = tj_is_int(a);
          bool int_b = tj_is_int(b);
          if (raw_arith) {
            /* recorded above */
          } else if (int_a && int_b) {
            fv = TJ_FB_INT;
          } else if ((int_a || tj_is_small_int(a)) &&
                     (int_b || tj_is_small_int(b))) {
            fv = TJ_FB_SMALL;
          } else if (tj_is_heap(a) && tj_is_heap(b)) {
            int ka = heap_kind_of(vm, a);
            int kb = heap_kind_of(vm, b);
            if (hj_is_number_kind((uint32_t)ka) &&
                hj_is_number_kind((uint32_t)kb)) {
              fv = TJ_FB_NUM;
            }
          }
          feedback_note(vm, fid, pc - fn->code_off, fv);
        }
        TjValue r = value_binop(vm, op, a, b);
        vm->stack[frame_base + c[1]] = r;
        pc += 4;
        break;
      }
      case OP_NEG:
      case OP_NOT: {
        TjValue a = regs[c[2]];
        TjValue r = (op == OP_NEG) ? tj_rt_neg(vm, a) : tj_rt_not(a);
        vm->stack[frame_base + c[1]] = r;
        pc += 3;
        break;
      }
      case OP_JMP: {
        int32_t rel = rd_i16(c + 1);
        uint32_t target = (uint32_t)((int64_t)pc + 3 + rel);
        if (rel < 0) {
          osr_backedges++;
          TjValue osr_result;
          uint32_t target_rel = target - fn->code_off;
          if (interp_try_osr(vm, fid, frame_base, target_rel,
                             (uint32_t)osr_backedges, &osr_result)) {
            return osr_result;
          }
        }
        pc = target;
        break;
      }
      case OP_JZ:
      case OP_JNZ: {
        bool falsey = tj_is_falsey(regs[c[1]]);
        bool take = (op == OP_JZ) ? falsey : !falsey;
        int32_t rel = rd_i16(c + 2);
        uint32_t target = (uint32_t)((int64_t)pc + 4 + rel);
        if (take && rel < 0) {
          osr_backedges++;
          TjValue osr_result;
          uint32_t target_rel = target - fn->code_off;
          if (interp_try_osr(vm, fid, frame_base, target_rel,
                             (uint32_t)osr_backedges, &osr_result)) {
            return osr_result;
          }
        }
        pc = take ? target : pc + 4;
        break;
      }
      case OP_CALL: {
        uint8_t dst = c[1];
        uint32_t arg_base = frame_base + c[2];
        uint32_t argc = c[3];
        uint16_t callee = rd_u16(c + 4);
        TjValue r;
        if (callee >= TJ_BUILTIN_BASE) {
          r = vm_builtin_call(vm, callee & 0x7FFFu, arg_base, argc);
        } else {
          r = vm_call(vm, callee, arg_base, argc);
        }
        vm->stack[frame_base + dst] = r;
        pc += 6;
        break;
      }
      case OP_RET:
        return regs[c[1]];
      case OP_RETNIL:
        return TJ_NIL;
      case OP_ARRAY: {
        uint32_t arg_base = frame_base + c[2];
        TjValue r = heap_make_array_from_stack(vm, arg_base, c[3]);
        vm->stack[frame_base + c[1]] = r;
        pc += 4;
        break;
      }
      case OP_OBJ: {
        uint32_t pair_base = frame_base + c[2];
        TjValue r = heap_make_object_from_stack(vm, pair_base, c[3]);
        vm->stack[frame_base + c[1]] = r;
        pc += 4;
        break;
      }
      case OP_GETIDX: {
        TjValue a = regs[c[2]];
        TjValue i = regs[c[3]];
        if (vm->func_feedback_map) {
          feedback_note(vm, fid, pc - fn->code_off,
                        feedback_container_byte(vm, a));
        }
        TjValue r = tj_rt_getidx(vm, a, i);
        vm->stack[frame_base + c[1]] = r;
        pc += 4;
        break;
      }
      case OP_SETIDX: {
        TjValue a = regs[c[1]];
        TjValue i = regs[c[2]];
        TjValue v = regs[c[3]];
        if (vm->func_feedback_map) {
          feedback_note(vm, fid, pc - fn->code_off,
                        feedback_container_byte(vm, a));
        }
        (void)tj_rt_setidx(vm, a, i, v);
        pc += 4;
        break;
      }
      case OP_GETPROP: {
        TjValue o = regs[c[2]];
        if (vm->func_feedback_map) {
          feedback_note(vm, fid, pc - fn->code_off,
                        feedback_container_byte(vm, o));
        }
        TjValue r = tj_rt_getprop(vm, o, rd_u16(c + 3));
        vm->stack[frame_base + c[1]] = r;
        pc += 5;
        break;
      }
      case OP_SETPROP: {
        TjValue o = regs[c[1]];
        TjValue v = regs[c[2]];
        if (vm->func_feedback_map) {
          feedback_note(vm, fid, pc - fn->code_off,
                        feedback_container_byte(vm, o));
        }
        (void)tj_rt_setprop(vm, o, v, rd_u16(c + 3));
        pc += 5;
        break;
      }
      case OP_CLOSURE: {
        uint32_t dst = c[1];
        uint32_t env_base = frame_base + c[2];
        uint32_t env_count = c[3];
        uint32_t fid = rd_u16(c + 4);
        TjValue r = heap_make_closure_from_stack(vm, fid, env_base,
                                                 env_count);
        vm->stack[frame_base + dst] = r;
        pc += 6;
        break;
      }
      case OP_GETCAP: {
        uint32_t dst = c[1];
        uint32_t idx = c[2];
        uint32_t fid = 0;
        uint32_t count = 0;
        TjValue *env = NULL;
        if (!heap_closure_view(vm, vm->stack[frame_base], &fid, &count,
                               &env) ||
            idx >= count) {
          vm_fail(vm, "invalid closure capture read");
        }
        vm->stack[frame_base + dst] = env[idx];
        pc += 3;
        break;
      }
      case OP_SETCAP: {
        uint32_t idx = c[1];
        uint32_t src = c[2];
        uint32_t fid = 0;
        uint32_t count = 0;
        TjValue *env = NULL;
        if (!heap_closure_view(vm, vm->stack[frame_base], &fid, &count,
                               &env) ||
            idx >= count) {
          vm_fail(vm, "invalid closure capture write");
        }
        env[idx] = vm->stack[frame_base + src];
        pc += 3;
        break;
      }
      case OP_CALLV: {
        uint32_t dst = c[1];
        uint32_t fn_reg = c[2];
        uint32_t arg_base = frame_base + c[3];
        uint32_t argc = c[4];
        TjValue fn = vm->stack[frame_base + fn_reg];
        uint32_t fid = 0;
        uint32_t count = 0;
        TjValue *env = NULL;
        if (!heap_closure_view(vm, fn, &fid, &count, &env)) {
          vm_fail(vm, "attempt to call a non-function value");
        }
        (void)env;
        (void)count;
        TjValue r;
        if (fid >= TJ_BUILTIN_BASE) {
          uint32_t bid = fid & 0x7FFFu;
          if (bid >= BI_COUNT) {
            vm_fail(vm, "unknown builtin %u", bid);
          }
          r = vm_builtin_call(vm, bid, arg_base, argc);
        } else {
          r = vm_call_env(vm, fid, arg_base, argc, fn);
        }
        vm->stack[frame_base + dst] = r;
        pc += 5;
        break;
      }
      case OP_CALLVA: {
        uint32_t dst = c[1];
        uint32_t fn_reg = c[2];
        uint32_t arr_reg = c[3];
        TjValue fn = vm->stack[frame_base + fn_reg];
        TjValue args = vm->stack[frame_base + arr_reg];
        TjValue r = vm_call_value_array(vm, fn, args);
        vm->stack[frame_base + dst] = r;
        pc += 4;
        break;
      }
      case OP_GETGLOBAL: {
        uint32_t dst = c[1];
        uint16_t key = rd_u16(c + 2);
        vm_ensure_globals(vm);
        if (key >= vm->globals_cap) {
          vm_fail(vm, "internal error: bad module global index");
        }
        vm->stack[frame_base + dst] = vm->globals[key];
        pc += 4;
        break;
      }
      case OP_SETGLOBAL: {
        uint16_t key = rd_u16(c + 1);
        uint32_t src = c[3];
        vm_ensure_globals(vm);
        if (key >= vm->globals_cap) {
          vm_fail(vm, "internal error: bad module global index");
        }
        vm->globals[key] = vm->stack[frame_base + src];
        pc += 4;
        break;
      }
      case OP_TRY: {
        int32_t rel = rd_i16(c + 1);
        uint32_t target = (uint32_t)((int64_t)pc + 3 + rel);
        if (!vm->exc_handlers) {
          vm->exc_handlers =
              calloc(TJ_MAX_HANDLERS, sizeof(TjExcHandler));
          if (!vm->exc_handlers) {
            vm_fail(vm, "out of memory creating exception handler");
          }
        }
        if (vm->exc_depth >= TJ_MAX_HANDLERS) {
          vm_fail(vm, "try nesting is too deep");
        }
        TjExcHandler *h = &vm->exc_handlers[vm->exc_depth];
        h->target_pc = target;
        h->saved_sp = vm->sp;
        h->saved_depth = vm->depth;
        h->saved_cur_fn = vm->cur_fn;
        h->saved_jit_depth = vm->jit_depth;
        if (setjmp(h->env) == 0) {
          vm->exc_depth++;
          pc += 3;
          break;
        }
        TjExcHandler *hh = &vm->exc_handlers[vm->exc_depth - 1u];
        vm->exc_depth--;
        pc = hh->target_pc;
        break;
      }
      case OP_TRY_END:
        if (vm->exc_depth == 0) {
          vm_fail(vm, "internal error: exception handler underflow");
        }
        vm->exc_depth--;
        pc += 1;
        break;
      case OP_THROW: {
        TjValue val = vm->stack[frame_base + c[1]];
        vm_throw_value(vm, val);
        break;
      }
      case OP_GETEXC: {
        uint32_t dst = c[1];
        TjValue val = vm->thrown_value;
        vm->thrown_value = TJ_NIL;
        vm->stack[frame_base + dst] = val;
        pc += 2;
        break;
      }
      case OP_ASM: {
        uint32_t dst = c[1];
        uint32_t arg_base = c[2];
        uint32_t argc = c[3];
        uint16_t snip = rd_u16(c + 4);
        if (snip >= vm->prog->nasm) {
          vm_fail(vm, "internal error: bad asm snippet index");
        }
        TjAsmSnippet *s = &vm->prog->asm_snips[snip];
        uint64_t aregs[TJ_ASM_REGS];
        memset(aregs, 0, sizeof(aregs));
        for (uint32_t i = 0; i < argc; i++) {
          TjValue v = vm->stack[frame_base + arg_base + i];
          if (!tj_is_heap(v) || heap_kind_of(vm, v) != HJ_I64) {
            vm_fail(vm, "inline asm argument is not i64");
          }
          uint32_t cell = tj_heap_cell(v);
          uint64_t lo = vm->heap[cell + 1u];
          uint64_t hi = vm->heap[cell + 2u];
          aregs[i] = lo | (hi << 32);
        }
        char aerr[128];
        if (!tj_asm_exec(vm->prog->asm_words + s->off, s->count,
                         aregs, aerr, sizeof(aerr))) {
          vm_fail(vm, "inline asm: %s", aerr);
        }
        TjValue result = heap_make_i64(vm, (int64_t)aregs[0]);
        vm->stack[frame_base + dst] = result;
        pc += 6;
        break;
      }
      default:
        vm_fail(vm, "internal error: bad opcode %u", op);
    }
  }
  return TJ_NIL;
}

static TjValue interp_exec(VM *vm, uint32_t fid, uint32_t frame_base) {
  return interp_exec_at(vm, fid, frame_base,
                        vm->prog->funcs[fid].code_off);
}

TjValue tj_rt_deopt(VM *vm, uint32_t fid, uint32_t pc_rel,
                    uint32_t frame_base) {
  if (fid >= vm->prog->nfuncs) {
    vm_fail(vm, "deopt: invalid function id %u", fid);
  }
  const TjFunc *fn = &vm->prog->funcs[fid];
  if (pc_rel > fn->code_len) {
    vm_fail(vm, "deopt: invalid bytecode pc %u", pc_rel);
  }
  vm->jit_deopts++;
  uint32_t prev_fn = vm->cur_fn;
  vm->cur_fn = fid;
  TjValue result =
      interp_exec_at(vm, fid, frame_base, fn->code_off + pc_rel);
  vm->cur_fn = prev_fn;
  return result;
}

/*
 * Materialize a VM frame for a native-fast recursive function that has
 * deoptimized at pc_rel.  Its locals live in a native stack array; the only
 * heap value that can appear there is a (possibly stale) copy of the raw
 * wrapper, identified by its heap tag and replaced with the fresh wrapper
 * held in the boundary root slot at vm->stack[root_idx].
 */
TjValue tj_rt_fast_deopt(VM *vm, uint32_t fid, uint32_t pc_rel,
                         TjValue *native_slots, uint32_t nregs,
                         uint32_t root_idx) {
  if (fid >= vm->prog->nfuncs) {
    vm_fail(vm, "fast deopt: invalid function id %u", fid);
  }
  const TjFunc *fn = &vm->prog->funcs[fid];
  if (pc_rel > fn->code_len) {
    vm_fail(vm, "fast deopt: invalid bytecode pc %u", pc_rel);
  }
  if (nregs > fn->nregs) {
    nregs = fn->nregs;
  }
  if (root_idx >= vm->stack_cap) {
    vm_fail(vm, "fast deopt: invalid root slot %u", root_idx);
  }
  vm_ensure_stack(vm, root_idx + nregs);
  TjValue wrapper = vm->stack[root_idx];
  for (uint32_t i = 0; i < nregs; i++) {
    TjValue v = native_slots[i];
    if (tj_is_heap(v)) {
      v = wrapper;
    }
    vm->stack[root_idx + i] = v;
  }
  vm->sp = root_idx + nregs;
  if (vm->sp > vm->stack_peak) {
    vm->stack_peak = vm->sp;
  }
  vm->jit_deopts++;
  uint32_t prev_fn = vm->cur_fn;
  vm->cur_fn = fid;
  TjValue result =
      interp_exec_at(vm, fid, root_idx, fn->code_off + pc_rel);
  vm->cur_fn = prev_fn;
  return result;
}

TjValue tj_rt_fast_deopt_unboxed(VM *vm, uint32_t fid, uint32_t pc_rel,
                                 int32_t *native_slots, uint32_t nregs,
                                 uint32_t root_idx, uint64_t wrapper_mask,
                                 uint64_t bool_mask) {
  if (fid >= vm->prog->nfuncs) {
    vm_fail(vm, "fast deopt: invalid function id %u", fid);
  }
  const TjFunc *fn = &vm->prog->funcs[fid];
  if (pc_rel > fn->code_len) {
    vm_fail(vm, "fast deopt: invalid bytecode pc %u", pc_rel);
  }
  if (nregs > fn->nregs) {
    nregs = fn->nregs;
  }
  if (nregs > 64u) {
    vm_fail(vm, "fast deopt: native frame too wide");
  }
  if (root_idx >= vm->stack_cap) {
    vm_fail(vm, "fast deopt: invalid root slot %u", root_idx);
  }
  vm_ensure_stack(vm, root_idx + nregs);
  TjValue wrapper = vm->stack[root_idx];
  for (uint32_t i = 0; i < nregs; i++) {
    TjValue v;
    if ((wrapper_mask >> i) & 1u) {
      v = wrapper;
    } else if ((bool_mask >> i) & 1u) {
      v = native_slots[i] ? TJ_TRUE : TJ_FALSE;
    } else {
      v = tj_make_int(native_slots[i]);
    }
    vm->stack[root_idx + i] = v;
  }
  vm->sp = root_idx + nregs;
  if (vm->sp > vm->stack_peak) {
    vm->stack_peak = vm->sp;
  }
  vm->jit_deopts++;
  uint32_t prev_fn = vm->cur_fn;
  vm->cur_fn = fid;
  TjValue result =
      interp_exec_at(vm, fid, root_idx, fn->code_off + pc_rel);
  vm->cur_fn = prev_fn;
  /*
   * Unboxed native-fast callers keep integer results sign-extended in the
   * native slot representation and re-box only at the outer boundary.
   */
  if (tj_is_int(result)) {
    return (TjValue)(uint32_t)tj_as_int(result);
  }
  return result;
}

uint32_t tj_rt_fast_push_root(VM *vm, TjValue wrapper) {
  uint32_t root = vm->sp;
  vm_ensure_stack(vm, root + 1u);
  vm->stack[root] = wrapper;
  vm->sp = root + 1u;
  if (vm->sp > vm->stack_peak) {
    vm->stack_peak = vm->sp;
  }
  return root;
}

/* ========================================================================= */
/* VM lifecycle                                                              */
/* ========================================================================= */

VM *tj_vm_new(Program *program, TjConfig cfg, FILE *out) {
  VM *vm = calloc(1, sizeof(*vm));
  if (!vm) {
    return NULL;
  }
  vm->prog = program;
  vm->cfg = cfg;
  if (cfg.jit_threshold == 0) {
    vm->cfg.jit_threshold = 64;
  }
  vm->out = out ? out : stdout;
  vm->cur_fn = UINT32_MAX;
  vm->net_backend = -1;
  vm->async_backend = -1;
  tj_jit_init_vm(vm);

  vm->stack_cap = VM_INITIAL_STACK;
  vm->stack = calloc((size_t)vm->stack_cap, sizeof(TjValue));
  if (!vm->stack) {
    free(vm);
    return NULL;
  }
  vm->sp = 0;

  if (program->nconsts) {
    vm->const_vals = malloc((size_t)program->nconsts * sizeof(TjValue));
    if (!vm->const_vals) {
      free(vm->stack);
      free(vm);
      return NULL;
    }
    for (uint32_t i = 0; i < program->nconsts; i++) {
      vm->const_vals[i] = TJ_NIL;
    }
  }

#if defined(__aarch64__)
  vm->jit_available = true;
#else
  vm->jit_available = false;
#endif
  heap_init(vm);
  TjFiber *main_fiber = calloc(1, sizeof(*main_fiber));
  if (!main_fiber) {
    heap_destroy(vm);
    free(vm->const_vals);
    free(vm->stack);
    free(vm);
    return NULL;
  }
  main_fiber->vm = vm;
  main_fiber->ctx = tj_ctx_empty();
  main_fiber->stack = vm->stack;
  main_fiber->stack_cap = vm->stack_cap;
  main_fiber->sp = 0;
  main_fiber->cur_fn = UINT32_MAX;
  main_fiber->state = TJ_FIBER_RUNNING;
  main_fiber->is_main = true;
  main_fiber->result = TJ_NIL;
  main_fiber->yielded = TJ_NIL;
  main_fiber->sent = TJ_NIL;
  main_fiber->start_env = TJ_NIL;
  main_fiber->thrown_value = TJ_NIL;
  main_fiber->error_value = TJ_NIL;
  main_fiber->uncaught_value = TJ_NIL;
  main_fiber->wait_fd = -1;
  main_fiber->restore_fd = -1;
  main_fiber->restore_flags = -1;
  vm->fibers = malloc(sizeof(TjFiber *));
  if (!main_fiber->ctx || !vm->fibers) {
    if (main_fiber->ctx) {
      tj_ctx_destroy(main_fiber->ctx);
    }
    free(main_fiber);
    free(vm->fibers);
    heap_destroy(vm);
    free(vm->const_vals);
    free(vm->stack);
    free(vm);
    return NULL;
  }
  vm->fibers[0] = main_fiber;
  vm->nfibers = 1;
  vm->cap_fibers = 1;
  vm->current = main_fiber;
  return vm;
}

void tj_release_allocator_pages(void) {
#if defined(__APPLE__)
  malloc_zone_pressure_relief(malloc_default_zone(), 0);
#elif defined(__GLIBC__)
  malloc_trim(0);
#endif
}

void tj_vm_free(VM *vm) {
  if (!vm) {
    return;
  }
  tj_vm_async_destroy(vm);
  if (vm->fibers) {
    for (uint32_t i = 0; i < vm->nfibers; i++) {
      TjFiber *f = vm->fibers[i];
      if (f) {
        fiber_run_cleanup(vm, f);
      }
    }
  }
  pthread_vm_destroy(vm);
  net_destroy(vm);
  os_vm_destroy(vm);
  ffi_vm_destroy(vm);
  tj_jit_free(vm);
  json_cache_destroy(vm);
  heap_destroy(vm);
  if (vm->current) {
    vm->current->stack = vm->stack;
    vm->current->stack_cap = vm->stack_cap;
  }
  if (vm->fibers) {
    for (uint32_t i = 0; i < vm->nfibers; i++) {
      TjFiber *f = vm->fibers[i];
      if (!f) {
        continue;
      }
      free(f->stack);
      f->stack = NULL;
      fiber_cstack_release(vm, f->cstack);
      if (!f->is_main) {
        free(f->exc_handlers);
      }
      f->exc_handlers = NULL;
      free(f->wait_targets);
      f->wait_targets = NULL;
      free(f->wait_evlist);
      f->wait_evlist = NULL;
      if (f->ctx) {
        tj_ctx_destroy(f->ctx);
      }
      free(f);
    }
    free(vm->fibers);
  }
  while (vm->fiber_cstack_pool_count > 0) {
    free(vm->fiber_cstack_pool[--vm->fiber_cstack_pool_count]);
  }
  free(vm->const_vals);
  free(vm->globals);
  free(vm->exc_handlers);
  free(vm->func_rt);
  free(vm->func_rt_map);
  if (vm->feedback_bufs) {
    for (uint32_t i = 0; i < vm->feedback_count; i++) {
      free(vm->feedback_bufs[i]);
    }
    free(vm->feedback_bufs);
  }
  free(vm->func_feedback_map);
  free(vm);
}

static uint64_t read_le64(const uint8_t *p) {
  return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
         ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32) |
         ((uint64_t)p[5] << 40) | ((uint64_t)p[6] << 48) |
         ((uint64_t)p[7] << 56);
}

static void materialize_constants(VM *vm) {
  const Program *p = vm->prog;
  for (uint32_t i = 0; i < p->nconsts; i++) {
    uint32_t a = p->consts[i * 2u];
    uint32_t b = p->consts[i * 2u + 1u];
    if (b == UINT32_MAX) {
      vm->const_vals[i] = a;
    } else if (b & TJ_CONST_NUM_FLAG) {
      TjNumKind kind =
          (TjNumKind)((b >> TJ_CONST_NUM_KIND_SHIFT) & TJ_CONST_NUM_KIND_MASK);
      switch (kind) {
        case NUM_I32: {
          int32_t v;
          uint32_t bits = a;
          memcpy(&v, &bits, sizeof(v));
          vm->const_vals[i] = heap_make_i32(vm, v);
          break;
        }
        case NUM_U32:
          vm->const_vals[i] = heap_make_u32(vm, a);
          break;
        case NUM_F32: {
          float v;
          uint32_t bits = a;
          memcpy(&v, &bits, sizeof(v));
          vm->const_vals[i] = heap_make_f32(vm, v);
          break;
        }
        case NUM_I64:
        case NUM_U64:
        case NUM_F64: {
          if (!p->strings || a > p->strings_len ||
              p->strings_len - a < 8u) {
            vm_fail(vm, "corrupt wide numeric constant");
          }
          uint64_t bits = read_le64(p->strings + a);
          if (kind == NUM_I64) {
            int64_t v;
            memcpy(&v, &bits, sizeof(v));
            vm->const_vals[i] = heap_make_i64(vm, v);
          } else if (kind == NUM_U64) {
            vm->const_vals[i] = heap_make_u64(vm, bits);
          } else {
            double v;
            memcpy(&v, &bits, sizeof(v));
            vm->const_vals[i] = heap_make_f64(vm, v);
          }
          break;
        }
        default:
          vm_fail(vm, "corrupt numeric constant kind %d", (int)kind);
      }
    } else {
      const uint8_t *bytes = p->strings ? p->strings + a
                                        : (const uint8_t *)"";
      vm->const_vals[i] = heap_make_string(vm, bytes, b);
    }
  }
  vm->consts_ready = true;
}

bool tj_vm_run(VM *vm) {
  vm->failed = false;
  vm->error[0] = '\0';
  vm->sp = 0;
  vm->depth = 0;
  vm->jit_depth = 0;
  vm->cur_fn = UINT32_MAX;
  vm->running = true;

  if (setjmp(vm->err_jmp) != 0) {
    vm->running = false;
    vm->sp = 0;
    vm->depth = 0;
    vm->jit_depth = 0;
    vm->cur_fn = UINT32_MAX;
    return false;
  }

  if (!vm->consts_ready) {
    materialize_constants(vm);
  }
  if (vm->cfg.enable_jit && vm->cfg.jit_warmup && vm->jit_available) {
    for (uint32_t fid = 0; fid < vm->prog->nfuncs; fid++) {
      TjFunc *wf = &vm->prog->funcs[fid];
      if ((wf->flags | wf->reserved) & (F_COROUTINE | F_JIT_DISABLED)) {
        continue;
      }
      if (wf->reserved & (TJ_FUNC_PTHREAD | TJ_FUNC_META_FFI_CTOR |
                          TJ_FUNC_META_FFI_FN)) {
        continue;
      }
      (void)tj_jit_compile(vm, fid, -1);
    }
  }
  (void)vm_call(vm, vm->prog->entry_fn, 0, 0);
  (void)tj_vm_async_drain(vm, false, 0);

  vm->running = false;
  vm->cur_fn = UINT32_MAX;
  return true;
}

bool tj_vm_call_closure_rooted(VM *vm, uint32_t closure_slot,
                               uint32_t arg_base, uint32_t argc,
                               TjValue *out) {
  vm->failed = false;
  vm->error[0] = '\0';
  vm->depth = 0;
  vm->jit_depth = 0;
  vm->cur_fn = UINT32_MAX;
  vm->running = true;
  vm->pthread_force_once = false;

  if (setjmp(vm->err_jmp) != 0) {
    vm->running = false;
    vm->pthread_force_once = false;
    vm->sp = 0;
    vm->depth = 0;
    vm->jit_depth = 0;
    vm->cur_fn = UINT32_MAX;
    return false;
  }

  if (!vm->consts_ready) {
    materialize_constants(vm);
  }
  TjValue closure = vm->stack[closure_slot];
  uint32_t fid = 0;
  uint32_t env_count = 0;
  TjValue *env = NULL;
  if (!heap_closure_view(vm, closure, &fid, &env_count, &env) ||
      fid >= TJ_BUILTIN_BASE || fid >= vm->prog->nfuncs) {
    vm_fail(vm, "pthread target is not a valid function");
  }
  (void)env_count;
  (void)env;
  vm->pthread_force_once = true;
  vm->pthread_force_fid = fid;
  TjValue result = vm_call_env(vm, fid, arg_base, argc, closure);
  (void)tj_vm_async_drain(vm, false, 0);
  vm->pthread_force_once = false;
  vm->running = false;
  vm->sp = 0;
  vm->cur_fn = UINT32_MAX;
  if (out) {
    *out = result;
  }
  return true;
}

bool tj_vm_call_named(VM *vm, const char *name, uint32_t name_len,
                      uint32_t arg_base, uint32_t argc, TjValue *out) {
  if (!vm || !vm->prog || !name) {
    return false;
  }
  uint32_t fid = UINT32_MAX;
  const Program *p = vm->prog;
  for (uint32_t i = 0; i < p->nfuncs; i++) {
    const TjFunc *f = &p->funcs[i];
    if (f->name_len != name_len ||
        (name_len && memcmp(p->names + f->name_off, name, name_len) != 0)) {
      continue;
    }
    fid = i;
    break;
  }
  if (fid == UINT32_MAX) {
    snprintf(vm->error, sizeof(vm->error),
             "function '%.*s' not found", (int)name_len, name);
    vm->failed = true;
    return false;
  }
  if (arg_base > VM_MAX_STACK_SLOTS ||
      argc > VM_MAX_STACK_SLOTS - arg_base) {
    snprintf(vm->error, sizeof(vm->error),
             "zygote task arguments exceed value stack limit");
    vm->failed = true;
    return false;
  }
  vm->failed = false;
  vm->error[0] = '\0';
  vm->sp = arg_base + argc;
  vm->depth = 0;
  vm->jit_depth = 0;
  vm->cur_fn = UINT32_MAX;
  vm->running = true;
  vm->thrown_value = TJ_NIL;
  vm->pthread_force_once = false;

  if (setjmp(vm->err_jmp) != 0) {
    vm->running = false;
    vm->sp = 0;
    vm->depth = 0;
    vm->jit_depth = 0;
    vm->cur_fn = UINT32_MAX;
    vm->pthread_force_once = false;
    return false;
  }
  if (!vm->consts_ready) {
    materialize_constants(vm);
  }
  TjValue result = vm_call(vm, fid, arg_base, argc);
  (void)tj_vm_async_drain(vm, false, 0);
  vm->running = false;
  vm->sp = 0;
  vm->depth = 0;
  vm->jit_depth = 0;
  vm->cur_fn = UINT32_MAX;
  vm->thrown_value = TJ_NIL;
  if (out) {
    *out = result;
  }
  return true;
}

void tj_vm_after_fork(VM *vm) {
  if (!vm) {
    return;
  }
  vm->failed = false;
  vm->error[0] = '\0';
  vm->running = false;
  vm->sp = 0;
  vm->depth = 0;
  vm->jit_depth = 0;
  vm->cur_fn = UINT32_MAX;
  vm->thrown_value = TJ_NIL;
  if (vm->exc_handlers) {
    vm->exc_depth = 0;
  }
  vm->pthread_force_once = false;
  vm->pthread_force_fid = 0;
  vm->force_direct_call = false;
  vm->gc_temp_fiber = NULL;
  if (vm->fibers && vm->nfibers > 0 && vm->fibers[0]) {
    TjFiber *mainf = vm->fibers[0];
    mainf->stack = vm->stack;
    mainf->stack_cap = vm->stack_cap;
    mainf->sp = 0;
    mainf->cur_fn = UINT32_MAX;
    mainf->depth = 0;
    mainf->jit_depth = 0;
    mainf->exc_depth = 0;
    mainf->thrown_value = TJ_NIL;
    mainf->result = TJ_NIL;
    mainf->yielded = TJ_NIL;
    mainf->sent = TJ_NIL;
    mainf->error_value = TJ_NIL;
    mainf->uncaught_value = TJ_NIL;
    mainf->has_uncaught_value = false;
    mainf->has_error_value = false;
    mainf->failed = false;
    mainf->cancelled = false;
    mainf->cancel_requested = false;
    mainf->wait_has_deadline = false;
    mainf->wait_fd = -1;
    mainf->restore_fd = -1;
    mainf->restore_flags = -1;
    mainf->wait_targets = NULL;
    mainf->wait_ntargets = 0;
    mainf->state = TJ_FIBER_RUNNING;
    vm->current = mainf;
  }
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  vm->rng_state =
      (uint32_t)(ts.tv_nsec ^ (long)getpid() ^ (uintptr_t)vm) | 1u;
  net_destroy(vm);
  tj_vm_async_after_fork(vm);
  pthread_vm_after_fork(vm);
  tj_jit_after_fork(vm);
}

void tj_vm_collect(VM *vm) {
  heap_gc(vm);
}

const char *tj_vm_error(const VM *vm) {
  return vm->error;
}

void tj_vm_get_stats(VM *vm, TjStats *s) {
  memset(s, 0, sizeof(*s));
  const Program *p = vm->prog;
  s->stack_cap = vm->stack_cap;
  s->stack_peak_slots = vm->stack_peak;
  s->depth_peak = vm->depth_peak;
  s->jit_depth_peak = vm->jit_depth_peak;
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    TjFiber *f = vm->fibers[i];
    if (!f || f->state == TJ_FIBER_DEAD || f->is_main) {
      continue;
    }
    s->fibers_live++;
    if (f->cstack) {
      s->fiber_cstack_bytes += f->cstack_size;
    }
    if (f == vm->current) {
      s->fiber_value_stack_bytes += (uint64_t)vm->stack_cap * 4u;
    } else if (f->stack) {
      s->fiber_value_stack_bytes += (uint64_t)f->stack_cap * 4u;
    }
  }

  s->heap_cap_words = vm->heap_cap;
  s->heap_used_words = vm->heap_used;
  s->heap_peak_used_words = vm->heap_peak_used;
  s->heap_peak_cap_words = vm->heap_peak_cap;
  s->heap_live_words = vm->gc_count ? vm->gc_last_live : vm->heap_used;
  s->heap_objects = heap_object_count(vm);
  s->heap_allocs = vm->heap_allocs;
  s->gc_count = vm->gc_count;
  s->gc_minor_count = vm->gc_minor_count;
  s->gc_aux_peak_bytes = vm->gc_aux_peak_words * 4u;
  s->scalarized_objects = p->scalarized_objects;

  s->funcs_total = p->nfuncs;
  for (uint32_t i = 1; i < vm->func_rt_count; i++) {
    if (vm->func_rt[i].flags & F_COMPILED) {
      s->funcs_jit++;
    }
  }
  s->jit_available = vm->jit_available;

  s->bytecode_bytes = p->code_len;
  s->const_desc_bytes = (uint64_t)p->nconsts * 8u;
  s->string_literal_bytes = p->strings_len;
  s->name_blob_bytes = p->names_len;
  s->key_table_bytes = (uint64_t)p->nkeys * sizeof(TjKey);
  s->function_meta_bytes = (uint64_t)p->nfuncs * sizeof(TjFunc);
  s->const_slots_bytes = (uint64_t)p->nconsts * sizeof(TjValue);
  uint64_t asm_used = (uint64_t)p->asm_len * sizeof(uint32_t) +
                      (uint64_t)p->nasm * sizeof(TjAsmSnippet);
  uint64_t ffi_fields = 0;
  for (uint32_t i = 0; i < p->nffi_structs; i++) {
    ffi_fields += (uint64_t)p->ffi_structs[i].nfields * sizeof(TjFfiField);
  }
  uint64_t ffi_used = (uint64_t)p->nexterns * sizeof(TjExtern) +
                      (uint64_t)p->nffi_structs * sizeof(TjFfiStruct) +
                      ffi_fields;
  s->program_used_bytes =
      s->bytecode_bytes + s->const_desc_bytes + s->string_literal_bytes +
      s->name_blob_bytes + s->key_table_bytes + s->function_meta_bytes +
      s->const_slots_bytes + asm_used + ffi_used;
  s->program_capacity_bytes =
      (uint64_t)p->code_cap + (uint64_t)p->const_cap * sizeof(uint32_t) +
      (uint64_t)p->strings_cap + (uint64_t)p->names_cap +
      (uint64_t)p->key_cap * sizeof(TjKey) +
      (uint64_t)p->func_cap * sizeof(TjFunc) + s->const_slots_bytes +
      (uint64_t)p->asm_cap * sizeof(uint32_t) +
      (uint64_t)p->asm_snip_cap * sizeof(TjAsmSnippet) +
      (uint64_t)p->extern_cap * sizeof(TjExtern) +
      (uint64_t)p->ffi_struct_cap * sizeof(TjFfiStruct) + ffi_fields;

  s->jit_code_bytes = vm->jit_code_bytes;
  s->jit_arena_used_bytes = vm->jit_arena_used_bytes;
  s->jit_mapped_bytes = vm->jit_mapped_bytes;
  for (JitChunk *c = vm->jit_chunks; c; c = c->next) {
    s->jit_chunks++;
  }
  s->jit_chunk_meta_bytes = (uint64_t)s->jit_chunks * sizeof(JitChunk);
  s->jit_calls = vm->jit_calls;
  s->interp_calls = vm->interp_calls;
  s->builtin_calls = vm->builtin_calls;
  s->feedback_bytes = vm->feedback_bytes;
  s->feedback_funcs = vm->feedback_count;
  s->loop_specs = vm->jit_loop_specs;
  s->jit_deopts = vm->jit_deopts;
  s->jit_ir_funcs = vm->jit_ir_funcs;
  s->jit_ir_values = vm->jit_ir_values;
  s->jit_fast_funcs = vm->jit_fast_funcs;
  s->jit_shared_bytes = vm->jit_shared_bytes;
  s->jit_cache_hits = vm->jit_cache_hits;
  s->jit_cache_misses = vm->jit_cache_misses;
  s->jit_cache_puts = vm->jit_cache_puts;
  s->vm_struct_bytes = sizeof(VM);
  if (vm->func_rt_map) {
    s->vm_struct_bytes += (uint64_t)p->nfuncs * sizeof(uint32_t);
  }
  if (vm->func_rt) {
    s->vm_struct_bytes +=
        (uint64_t)vm->func_rt_cap * sizeof(TjFuncRuntime);
  }
  if (vm->func_feedback_map) {
    s->vm_struct_bytes +=
        (uint64_t)vm->func_feedback_n * sizeof(uint32_t);
  }
  if (vm->feedback_bufs) {
    s->vm_struct_bytes +=
        (uint64_t)vm->feedback_cap * sizeof(uint8_t *);
  }
}
