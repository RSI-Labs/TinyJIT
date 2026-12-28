#include "ffi.h"

#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------- */
/* Native ABI thunk                                                          */
/* ------------------------------------------------------------------------- */

#if defined(__aarch64__)
#if defined(__APPLE__)
#define TJ_FFI_ARM64_SYM "_tj_ffi_call_arm64"
#else
#define TJ_FFI_ARM64_SYM "tj_ffi_call_arm64"
#endif
extern void tj_ffi_call_arm64(void *fn, const uint64_t *gp,
                              const uint64_t *fp, uint64_t *ret_gp,
                              uint64_t *ret_fp);
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl " TJ_FFI_ARM64_SYM "\n"
    TJ_FFI_ARM64_SYM ":\n"
    "stp x29, x30, [sp, #-32]!\n"
    "stp x19, x20, [sp, #16]\n"
    "mov x29, sp\n"
    "mov x16, x0\n"
    "mov x9, x1\n"
    "mov x10, x2\n"
    "mov x19, x3\n"
    "mov x20, x4\n"
    "ldp x0, x1, [x9]\n"
    "ldp x2, x3, [x9, #16]\n"
    "ldp x4, x5, [x9, #32]\n"
    "ldp x6, x7, [x9, #48]\n"
    "ldp d0, d1, [x10]\n"
    "ldp d2, d3, [x10, #16]\n"
    "ldp d4, d5, [x10, #32]\n"
    "ldp d6, d7, [x10, #48]\n"
    "blr x16\n"
    "str x0, [x19]\n"
    "str d0, [x20]\n"
    "ldp x19, x20, [sp, #16]\n"
    "ldp x29, x30, [sp], #32\n"
    "ret\n");
#endif

/* ------------------------------------------------------------------------- */
/* Dynamic loader cache                                                      */
/* ------------------------------------------------------------------------- */

typedef struct {
  void **syms;
  void **handles;
  uint32_t nhandles;
  uint32_t cap_handles;
} FfiVmState;

static FfiVmState *ffi_vm_state(VM *vm, bool create) {
  FfiVmState *st = (FfiVmState *)vm->ffi_state;
  if (!st && create) {
    st = calloc(1, sizeof(*st));
    if (!st) {
      vm_fail(vm, "out of memory creating FFI state");
    }
    vm->ffi_state = st;
  }
  return st;
}

static void ffi_track_handle(VM *vm, void *handle) {
  if (!handle || handle == RTLD_DEFAULT) {
    return;
  }
  FfiVmState *st = ffi_vm_state(vm, true);
  if (st->nhandles == st->cap_handles) {
    uint32_t ncapa = st->cap_handles ? st->cap_handles * 2u : 4u;
    void **nh = realloc(st->handles, (size_t)ncapa * sizeof(void *));
    if (!nh) {
      dlclose(handle);
      vm_fail(vm, "out of memory tracking FFI libraries");
    }
    st->handles = nh;
    st->cap_handles = ncapa;
  }
  st->handles[st->nhandles++] = handle;
}

static void *ffi_open_library(VM *vm, const char *name, const char *what) {
  if (name[0] == '\0' || strcmp(name, "c") == 0 ||
      strcmp(name, "C") == 0 || strcmp(name, "libc") == 0 ||
      strcmp(name, "process") == 0) {
    return RTLD_DEFAULT;
  }
  if (strcmp(name, "m") == 0 || strcmp(name, "libm") == 0) {
    const char *cands[] = {
#if defined(__APPLE__)
        "libm.dylib",
#else
        "libm.so.6", "libm.so",
#endif
        NULL};
    for (int i = 0; cands[i]; i++) {
      void *h = dlopen(cands[i], RTLD_NOW | RTLD_GLOBAL);
      if (h) {
        ffi_track_handle(vm, h);
        return h;
      }
    }
    return RTLD_DEFAULT;
  }
  char with_dot[4096];
  char with_lib[4096];
  const char *cands[4];
  int nc = 0;
  cands[nc++] = name;
  if (name[0] != '/' && strchr(name, '/') == NULL) {
    if (snprintf(with_dot, sizeof(with_dot), "./%s", name) <
        (int)sizeof(with_dot)) {
      cands[nc++] = with_dot;
    }
    if (strchr(name, '.') == NULL) {
#if defined(__APPLE__)
      const char *suffix = ".dylib";
#else
      const char *suffix = ".so";
#endif
      if (snprintf(with_lib, sizeof(with_lib), "./lib%s%s", name, suffix) <
          (int)sizeof(with_lib)) {
        cands[nc++] = with_lib;
      }
    }
  }
  const char *first_err = NULL;
  for (int i = 0; i < nc; i++) {
    void *h = dlopen(cands[i], RTLD_NOW | RTLD_GLOBAL);
    if (h) {
      ffi_track_handle(vm, h);
      return h;
    }
    if (!first_err) {
      first_err = dlerror();
    }
  }
  vm_fail(vm, "%s cannot load library '%s': %s", what, name,
          first_err ? first_err : "unknown loader error");
}

static void *ffi_resolve(VM *vm, uint32_t exidx, const char *what) {
  const Program *p = vm->prog;
  if (exidx >= p->nexterns) {
    vm_fail(vm, "internal error: invalid FFI symbol index");
  }
  FfiVmState *st = ffi_vm_state(vm, true);
  if (!st->syms) {
    st->syms = calloc(p->nexterns ? p->nexterns : 1u, sizeof(void *));
    if (!st->syms) {
      vm_fail(vm, "out of memory resolving FFI symbols");
    }
  }
  if (st->syms[exidx]) {
    return st->syms[exidx];
  }
  TjExtern *ex = &p->externs[exidx];
  char *lib = malloc((size_t)ex->lib_len + 1u);
  char *sym = malloc((size_t)ex->sym_len + 1u);
  if (!lib || !sym) {
    free(lib);
    free(sym);
    vm_fail(vm, "out of memory resolving FFI symbol");
  }
  if (ex->lib_len) {
    memcpy(lib, p->names + ex->lib_off, ex->lib_len);
  }
  lib[ex->lib_len] = '\0';
  if (ex->sym_len) {
    memcpy(sym, p->names + ex->sym_off, ex->sym_len);
  }
  sym[ex->sym_len] = '\0';
  void *handle = ffi_open_library(vm, lib, what);
  dlerror();
  void *addr = dlsym(handle, sym);
  const char *err = dlerror();
  if (err || !addr) {
    vm_fail(vm, "%s cannot find symbol '%s' in '%s': %s", what, sym,
            lib[0] ? lib : "process", err ? err : "not found");
  }
  free(lib);
  free(sym);
  st->syms[exidx] = addr;
  return addr;
}

/* ------------------------------------------------------------------------- */
/* Value <-> C conversion                                                    */
/* ------------------------------------------------------------------------- */

static void ffi_get_number(VM *vm, TjValue v, const char *what,
                           bool *is_float, double *d, uint64_t *bits) {
  *is_float = false;
  *d = 0.0;
  if (tj_is_int(v)) {
    int64_t x = tj_as_int(v);
    *bits = (uint64_t)x;
    *d = (double)x;
    return;
  }
  if (tj_is_small_int(v)) {
    int64_t x = tj_small_as_int(v);
    *bits = (uint64_t)x;
    *d = (double)x;
    return;
  }
  if (!tj_is_heap(v)) {
    vm_fail(vm, "%s expects a numeric argument", what);
  }
  int kind = heap_kind_of(vm, v);
  uint32_t cell = tj_heap_cell(v);
  uint32_t lo = vm->heap[cell + 1u];
  uint32_t hi = (kind == HJ_I64 || kind == HJ_U64 || kind == HJ_F64)
                    ? vm->heap[cell + 2u]
                    : 0u;
  uint64_t raw = (uint64_t)lo | ((uint64_t)hi << 32);
  switch (kind) {
    case HJ_I32: {
      int32_t x = 0;
      memcpy(&x, &lo, sizeof(x));
      *bits = (uint64_t)(int64_t)x;
      *d = (double)x;
      return;
    }
    case HJ_U32:
      *bits = lo;
      *d = (double)lo;
      return;
    case HJ_I64:
    case HJ_U64:
      *bits = raw;
      if (kind == HJ_I64) {
        int64_t x = 0;
        memcpy(&x, &raw, sizeof(x));
        *d = (double)x;
      } else {
        *d = (double)raw;
      }
      return;
    case HJ_F32: {
      float f = 0.0f;
      uint32_t b = lo;
      memcpy(&f, &b, sizeof(f));
      *is_float = true;
      *d = (double)f;
      *bits = 0;
      return;
    }
    case HJ_F64: {
      double x = 0.0;
      memcpy(&x, &raw, sizeof(x));
      *is_float = true;
      *d = x;
      *bits = 0;
      return;
    }
    default:
      vm_fail(vm, "%s expects a numeric argument", what);
  }
}

static uint64_t ffi_value_bits(VM *vm, TjValue v, const char *what) {
  if (v == TJ_NIL) {
    return 0;
  }
  bool is_float = false;
  double d = 0.0;
  uint64_t bits = 0;
  ffi_get_number(vm, v, what, &is_float, &d, &bits);
  if (is_float) {
    vm_fail(vm, "%s expects an integer or pointer value", what);
  }
  return bits;
}

static uintptr_t ffi_pointer_arg(VM *vm, TjValue v, const char *what) {
  uintptr_t addr = 0;
  if (heap_raw_ptr_view(vm, v, NULL, &addr) ||
      heap_raw_slice_view(vm, v, NULL, &addr, NULL)) {
    return addr;
  }
  return (uintptr_t)(uint64_t)ffi_value_bits(vm, v, what);
}

static double ffi_value_double(VM *vm, TjValue v, const char *what) {
  bool is_float = false;
  double d = 0.0;
  uint64_t bits = 0;
  ffi_get_number(vm, v, what, &is_float, &d, &bits);
  return d;
}

static TjValue ffi_make_int_value(VM *vm, uint16_t type, uint64_t bits) {
  switch (type) {
    case TJ_FFI_I8:
      return tj_make_small_int(TJ_SMALL_I8,
                               (uint32_t)(int32_t)(int8_t)(uint8_t)bits);
    case TJ_FFI_I16:
      return tj_make_small_int(TJ_SMALL_I16,
                               (uint32_t)(int32_t)(int16_t)(uint16_t)bits);
    case TJ_FFI_U8:
      return tj_make_small_int(TJ_SMALL_U8, (uint32_t)(uint8_t)bits);
    case TJ_FFI_U16:
      return tj_make_small_int(TJ_SMALL_U16, (uint32_t)(uint16_t)bits);
    case TJ_FFI_I32:
      return heap_make_i32(vm, (int32_t)(uint32_t)bits);
    case TJ_FFI_U32:
      return heap_make_u32(vm, (uint32_t)bits);
    case TJ_FFI_I64:
      return heap_make_i64(vm, (int64_t)bits);
    case TJ_FFI_U64:
      return heap_make_u64(vm, bits);
    case TJ_FFI_BOOL:
      return (bits & 0xFFu) ? TJ_TRUE : TJ_FALSE;
    default:
      vm_fail(vm, "internal error: bad FFI integer return type");
  }
}

static bool ffi_field_by_key(VM *vm, uint32_t sid, uint32_t key,
                             TjFfiField **out_field) {
  if (sid >= vm->prog->nffi_structs) return false;
  TjFfiStruct *st = &vm->prog->ffi_structs[sid];
  for (uint32_t i = 0; i < st->nfields; i++) {
    if (st->fields[i].key == key) {
      *out_field = &st->fields[i];
      return true;
    }
  }
  return false;
}

static void ffi_store_field(VM *vm, uint8_t *base, TjFfiField *f,
                            TjValue value, const char *what) {
  uint8_t *dst = base + f->off;
  uint16_t type = f->type;
  if ((type & TJ_FFI_STRUCT) != 0) {
    uint32_t want_sid = type & 0x7FFFu;
    uint32_t got_sid = 0;
    uint32_t *src = heap_cstruct_data(vm, value, &got_sid);
    if (!src || got_sid != want_sid) {
      vm_fail(vm, "%s expects a matching C struct field", what);
    }
    uint32_t sz = vm->prog->ffi_structs[want_sid].size;
    if (sz) memmove(dst, src, sz);
    return;
  }
  switch (type) {
    case TJ_FFI_I8:
    case TJ_FFI_U8:
    case TJ_FFI_BOOL: {
      uint64_t bits;
      if (type == TJ_FFI_BOOL && (value == TJ_TRUE || value == TJ_FALSE)) {
        bits = value == TJ_TRUE ? 1u : 0u;
      } else {
        bits = ffi_value_bits(vm, value, what);
      }
      uint8_t b = (uint8_t)bits;
      memcpy(dst, &b, 1u);
      return;
    }
    case TJ_FFI_I16:
    case TJ_FFI_U16: {
      uint16_t s = (uint16_t)ffi_value_bits(vm, value, what);
      memcpy(dst, &s, 2u);
      return;
    }
    case TJ_FFI_I32:
    case TJ_FFI_U32: {
      uint32_t x = (uint32_t)ffi_value_bits(vm, value, what);
      memcpy(dst, &x, 4u);
      return;
    }
    case TJ_FFI_I64:
    case TJ_FFI_U64: {
      uint64_t x = ffi_value_bits(vm, value, what);
      memcpy(dst, &x, 8u);
      return;
    }
    case TJ_FFI_F32: {
      float x = (float)ffi_value_double(vm, value, what);
      memcpy(dst, &x, 4u);
      return;
    }
    case TJ_FFI_F64: {
      double x = ffi_value_double(vm, value, what);
      memcpy(dst, &x, 8u);
      return;
    }
    case TJ_FFI_PTR: {
      uintptr_t p = ffi_pointer_arg(vm, value, what);
      memcpy(dst, &p, sizeof(p));
      return;
    }
    case TJ_FFI_CSTRING: {
      char *p = NULL;
      if (value != TJ_NIL) {
        const uint8_t *sb = NULL;
        uint32_t sl = 0;
        if (heap_string_view(vm, value, &sb, &sl)) {
          p = malloc((size_t)sl + 1u);
          if (!p) vm_fail(vm, "out of memory copying cstr field");
          if (sl) memcpy(p, sb, sl);
          p[sl] = '\0';
        } else {
          p = (char *)(uintptr_t)ffi_value_bits(vm, value, what);
        }
      }
      memcpy(dst, &p, sizeof(p));
      return;
    }
    default:
      vm_fail(vm, "%s has an unsupported FFI field type", what);
  }
}

static TjValue ffi_load_field(VM *vm, const uint8_t *base, TjFfiField *f) {
  const uint8_t *src = base + f->off;
  uint16_t type = f->type;
  if ((type & TJ_FFI_STRUCT) != 0) {
    uint32_t sid = type & 0x7FFFu;
    TjValue out = heap_make_cstruct(vm, sid);
    uint32_t got = 0;
    uint32_t *dst = heap_cstruct_data(vm, out, &got);
    uint32_t sz = vm->prog->ffi_structs[sid].size;
    if (dst && sz) memcpy(dst, src, sz);
    return out;
  }
  switch (type) {
    case TJ_FFI_I8: {
      int8_t x = 0;
      memcpy(&x, src, 1u);
      return tj_make_small_int(TJ_SMALL_I8, (uint32_t)(int32_t)x);
    }
    case TJ_FFI_U8: {
      uint8_t x = 0;
      memcpy(&x, src, 1u);
      return tj_make_small_int(TJ_SMALL_U8, x);
    }
    case TJ_FFI_BOOL: {
      uint8_t x = 0;
      memcpy(&x, src, 1u);
      return x ? TJ_TRUE : TJ_FALSE;
    }
    case TJ_FFI_I16: {
      int16_t x = 0;
      memcpy(&x, src, 2u);
      return tj_make_small_int(TJ_SMALL_I16, (uint32_t)(int32_t)x);
    }
    case TJ_FFI_U16: {
      uint16_t x = 0;
      memcpy(&x, src, 2u);
      return tj_make_small_int(TJ_SMALL_U16, x);
    }
    case TJ_FFI_I32: {
      int32_t x = 0;
      memcpy(&x, src, 4u);
      return heap_make_i32(vm, x);
    }
    case TJ_FFI_U32: {
      uint32_t x = 0;
      memcpy(&x, src, 4u);
      return heap_make_u32(vm, x);
    }
    case TJ_FFI_I64: {
      int64_t x = 0;
      memcpy(&x, src, 8u);
      return heap_make_i64(vm, x);
    }
    case TJ_FFI_U64: {
      uint64_t x = 0;
      memcpy(&x, src, 8u);
      return heap_make_u64(vm, x);
    }
    case TJ_FFI_F32: {
      float x = 0.0f;
      memcpy(&x, src, 4u);
      return heap_make_f32(vm, x);
    }
    case TJ_FFI_F64: {
      double x = 0.0;
      memcpy(&x, src, 8u);
      return heap_make_f64(vm, x);
    }
    case TJ_FFI_PTR: {
      uintptr_t p = 0;
      memcpy(&p, src, sizeof(p));
      return heap_make_u64(vm, (uint64_t)p);
    }
    case TJ_FFI_CSTRING: {
      char *p = NULL;
      memcpy(&p, src, sizeof(p));
      if (!p) return TJ_NIL;
      return heap_make_string(vm, (const uint8_t *)p,
                              (uint32_t)strlen(p));
    }
    default:
      vm_fail(vm, "unsupported FFI field type");
  }
}

/* ------------------------------------------------------------------------- */
/* Public FFI entry points                                                   */
/* ------------------------------------------------------------------------- */

TjValue ffi_construct(VM *vm, uint32_t sid, uint32_t arg_base, uint32_t argc) {
  if (sid >= vm->prog->nffi_structs) {
    vm_fail(vm, "internal error: invalid C struct constructor");
  }
  TjFfiStruct *st = &vm->prog->ffi_structs[sid];
  if (argc != st->nfields) {
    vm_fail(vm, "C struct constructor expects %u fields, got %u",
            st->nfields, argc);
  }
  TjValue obj = heap_make_cstruct(vm, sid);
  uint32_t got = 0;
  uint8_t *base = (uint8_t *)heap_cstruct_data(vm, obj, &got);
  for (uint32_t i = 0; i < st->nfields; i++) {
    ffi_store_field(vm, base, &st->fields[i], vm->stack[arg_base + i],
                    "C struct constructor");
  }
  return obj;
}

TjValue ffi_call_extern(VM *vm, uint32_t exidx, uint32_t arg_base,
                        uint32_t argc) {
  if (exidx >= vm->prog->nexterns) {
    vm_fail(vm, "internal error: invalid extern function id");
  }
  TjExtern *ex = &vm->prog->externs[exidx];
  if (argc != ex->nargs) {
    vm_fail(vm, "extern function expects %u arguments, got %u",
            ex->nargs, argc);
  }
  void *fn = ffi_resolve(vm, exidx, "extern call");
  uint64_t gp[8] = {0};
  uint64_t fp[8] = {0};
  uint32_t ngp = 0;
  uint32_t nfp = 0;
  char small_cstr[TJ_FFI_MAX_ARGS][64];
  char *temp_cstr[TJ_FFI_MAX_ARGS];
  memset(temp_cstr, 0, sizeof(temp_cstr));
  for (uint32_t i = 0; i < ex->nargs; i++) {
    TjValue v = vm->stack[arg_base + i];
    uint16_t type = ex->arg_types[i];
    if (type == TJ_FFI_F32 || type == TJ_FFI_F64) {
      double d = ffi_value_double(vm, v, "extern call argument");
      if (type == TJ_FFI_F32) {
        float f = (float)d;
        uint32_t b = 0;
        memcpy(&b, &f, sizeof(b));
        fp[nfp++] = (uint64_t)b;
      } else {
        uint64_t b = 0;
        memcpy(&b, &d, sizeof(b));
        fp[nfp++] = b;
      }
      continue;
    }
    uint64_t word = 0;
    if ((type & TJ_FFI_STRUCT) != 0) {
      if (v == TJ_NIL) {
        word = 0;
      } else {
        uint32_t want_sid = type & 0x7FFFu;
        uint32_t got_sid = 0;
        uint32_t *data = heap_cstruct_data(vm, v, &got_sid);
        if (!data || got_sid != want_sid) {
          vm_fail(vm, "extern call expects C struct argument #%u",
                  i + 1u);
        }
        word = (uint64_t)(uintptr_t)data;
      }
    } else if (type == TJ_FFI_CSTRING) {
      if (v == TJ_NIL) {
        word = 0;
      } else {
        const uint8_t *sb = NULL;
        uint32_t sl = 0;
        if (heap_string_view(vm, v, &sb, &sl)) {
          if (sl < sizeof(small_cstr[i])) {
            if (sl) memcpy(small_cstr[i], sb, sl);
            small_cstr[i][sl] = '\0';
            word = (uint64_t)(uintptr_t)small_cstr[i];
          } else {
            char *dup = malloc((size_t)sl + 1u);
            if (!dup) {
              vm_fail(vm, "out of memory converting cstr argument");
            }
            memcpy(dup, sb, sl);
            dup[sl] = '\0';
            temp_cstr[i] = dup;
            word = (uint64_t)(uintptr_t)dup;
          }
        } else {
          word = ffi_value_bits(vm, v, "extern call argument");
        }
      }
    } else if (type == TJ_FFI_BOOL) {
      if (v == TJ_TRUE) {
        word = 1;
      } else if (v == TJ_FALSE) {
        word = 0;
      } else {
        word = ffi_value_bits(vm, v, "extern call argument") ? 1u : 0u;
      }
    } else if (type == TJ_FFI_PTR) {
      if (v == TJ_NIL) {
        word = 0;
      } else {
        uintptr_t raw_addr = 0;
        if (heap_raw_ptr_view(vm, v, NULL, &raw_addr) ||
            heap_raw_slice_view(vm, v, NULL, &raw_addr, NULL)) {
          word = (uint64_t)raw_addr;
        } else {
          int vk = heap_kind_of(vm, v);
          if (vk == HJ_TYPED_ARRAY &&
              heap_typed_array_view(vm, v, NULL, NULL, NULL)) {
            uint8_t *data = NULL;
            heap_typed_array_view(vm, v, NULL, NULL, &data);
            word = (uint64_t)(uintptr_t)data;
          } else if (vk == HJ_CSTRUCT) {
            uint32_t *data = heap_cstruct_data(vm, v, NULL);
            word = (uint64_t)(uintptr_t)data;
          } else if (vk == HJ_STRING) {
            const uint8_t *sb = NULL;
            uint32_t sl = 0;
            heap_string_view(vm, v, &sb, &sl);
            if (sl < sizeof(small_cstr[i])) {
              if (sl) memcpy(small_cstr[i], sb, sl);
              small_cstr[i][sl] = '\0';
              word = (uint64_t)(uintptr_t)small_cstr[i];
            } else {
              char *dup = malloc((size_t)sl + 1u);
              if (!dup) {
                vm_fail(vm, "out of memory converting ptr argument");
              }
              memcpy(dup, sb, sl);
              dup[sl] = '\0';
              temp_cstr[i] = dup;
              word = (uint64_t)(uintptr_t)dup;
            }
          } else {
            word = ffi_value_bits(vm, v, "extern call argument");
          }
        }
      }
    } else {
      word = ffi_value_bits(vm, v, "extern call argument");
    }
    gp[ngp++] = word;
  }
  uint64_t ret_gp = 0;
  uint64_t ret_fp = 0;
  if (vm->out) {
    fflush(vm->out);
  }
#if defined(__aarch64__)
  tj_ffi_call_arm64(fn, gp, fp, &ret_gp, &ret_fp);
#else
  (void)fn;
  (void)gp;
  (void)fp;
  vm_fail(vm, "C FFI calls currently require an ARM64 host");
#endif
  for (uint32_t i = 0; i < ex->nargs; i++) {
    free(temp_cstr[i]);
  }
  uint16_t rt = ex->ret_type;
  if (rt == TJ_FFI_VOID) {
    return TJ_NIL;
  }
  if (rt == TJ_FFI_F32) {
    float f = 0.0f;
    uint32_t b = (uint32_t)ret_fp;
    memcpy(&f, &b, sizeof(f));
    return heap_make_f32(vm, f);
  }
  if (rt == TJ_FFI_F64) {
    double d = 0.0;
    memcpy(&d, &ret_fp, sizeof(d));
    return heap_make_f64(vm, d);
  }
  if (rt == TJ_FFI_CSTRING) {
    if (ret_gp == 0) {
      return TJ_NIL;
    }
    const char *s = (const char *)(uintptr_t)ret_gp;
    return heap_make_string(vm, (const uint8_t *)s,
                            (uint32_t)strlen(s));
  }
  if (rt == TJ_FFI_PTR) {
    return heap_make_u64(vm, ret_gp);
  }
  return ffi_make_int_value(vm, rt, ret_gp);
}

bool ffi_cstruct_get(VM *vm, TjValue obj, uint32_t key, TjValue *out) {
  uint32_t sid = 0;
  uint32_t *data = heap_cstruct_data(vm, obj, &sid);
  if (!data) {
    return false;
  }
  TjFfiField *f = NULL;
  if (!ffi_field_by_key(vm, sid, key, &f)) {
    return false;
  }
  uint16_t type = f->type;
  if ((type & TJ_FFI_STRUCT) == 0) {
    *out = ffi_load_field(vm, (const uint8_t *)data, f);
    return true;
  }
  /* Nested struct field: root the parent across the allocation. */
  uint32_t nsid = type & 0x7FFFu;
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + 1u);
  vm->stack[save] = obj;
  vm->sp = save + 1u;
  TjValue copy = heap_make_cstruct(vm, nsid);
  obj = vm->stack[save];
  data = heap_cstruct_data(vm, obj, &sid);
  uint32_t got = 0;
  uint32_t *dst = heap_cstruct_data(vm, copy, &got);
  if (data && dst) {
    uint32_t sz = vm->prog->ffi_structs[nsid].size;
    if (sz) memcpy(dst, (const uint8_t *)data + f->off, sz);
  }
  vm->sp = save;
  *out = copy;
  return true;
}

bool ffi_cstruct_set(VM *vm, TjValue obj, uint32_t key, TjValue value) {
  uint32_t sid = 0;
  uint32_t *data = heap_cstruct_data(vm, obj, &sid);
  if (!data) {
    return false;
  }
  TjFfiField *f = NULL;
  if (!ffi_field_by_key(vm, sid, key, &f)) {
    return false;
  }
  ffi_store_field(vm, (uint8_t *)data, f, value, "C struct property");
  return true;
}

bool ffi_cstruct_set_nested(VM *vm, TjValue obj, uint32_t key1,
                            uint32_t key2, TjValue value) {
  uint32_t sid = 0;
  uint32_t *data = heap_cstruct_data(vm, obj, &sid);
  if (!data) {
    return false;
  }
  TjFfiField *outer = NULL;
  if (!ffi_field_by_key(vm, sid, key1, &outer) ||
      (outer->type & TJ_FFI_STRUCT) == 0) {
    return false;
  }
  uint32_t inner_sid = outer->type & 0x7FFFu;
  TjFfiField *inner = NULL;
  if (!ffi_field_by_key(vm, inner_sid, key2, &inner)) {
    return false;
  }
  uint8_t *inner_base = (uint8_t *)data + outer->off;
  ffi_store_field(vm, inner_base, inner, value, "C struct property");
  return true;
}

bool ffi_struct_name(VM *vm, uint32_t sid, const char **name, uint32_t *len) {
  for (uint32_t i = 0; i < vm->prog->nfuncs; i++) {
    TjFunc *f = &vm->prog->funcs[i];
    if ((f->reserved & TJ_FUNC_META_FFI_CTOR) != 0 &&
        f->reserved2 == sid) {
      if (name) *name = (const char *)(vm->prog->names + f->name_off);
      if (len) *len = f->name_len;
      return true;
    }
  }
  return false;
}

void ffi_vm_destroy(VM *vm) {
  if (!vm) return;
  FfiVmState *st = (FfiVmState *)vm->ffi_state;
  if (!st) {
    return;
  }
  for (uint32_t i = 0; i < st->nhandles; i++) {
    if (st->handles[i]) {
      dlclose(st->handles[i]);
    }
  }
  free(st->handles);
  free(st->syms);
  free(st);
  vm->ffi_state = NULL;
}
