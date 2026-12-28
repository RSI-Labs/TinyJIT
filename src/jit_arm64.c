#include "runtime.h"
#include "ir.h"
#include "module_cache.h"

#include <limits.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__APPLE__) && defined(MAP_JIT)
#include <pthread.h>
#define TJ_APPLE_MAP_JIT 1
#else
#define TJ_APPLE_MAP_JIT 0
#endif

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

void tj_jit_init_vm(VM *vm) {
  if (!vm) {
    return;
  }
  vm->rt_helpers[TJ_RT_HELPER_GETIDX] = (void *)&tj_rt_getidx;
  vm->rt_helpers[TJ_RT_HELPER_SETIDX] = (void *)&tj_rt_setidx;
  vm->rt_helpers[TJ_RT_HELPER_GETPROP] = (void *)&tj_rt_getprop;
  vm->rt_helpers[TJ_RT_HELPER_SETPROP] = (void *)&tj_rt_setprop;
  vm->rt_helpers[TJ_RT_HELPER_BINOP] = (void *)&tj_rt_binop;
  vm->rt_helpers[TJ_RT_HELPER_NEG] = (void *)&tj_rt_neg;
  vm->rt_helpers[TJ_RT_HELPER_SQRT] = (void *)&tj_rt_sqrt;
  vm->rt_helpers[TJ_RT_HELPER_BUILTIN] = (void *)&tj_rt_builtin;
  vm->rt_helpers[TJ_RT_HELPER_CALL] = (void *)&tj_rt_call;
  vm->rt_helpers[TJ_RT_HELPER_CALLV] = (void *)&tj_rt_callv;
  vm->rt_helpers[TJ_RT_HELPER_CALLVA] = (void *)&tj_rt_callva;
  vm->rt_helpers[TJ_RT_HELPER_DEOPT] = (void *)&tj_rt_deopt;
  vm->rt_helpers[TJ_RT_HELPER_FAST_DEOPT] = (void *)&tj_rt_fast_deopt;
  vm->rt_helpers[TJ_RT_HELPER_FAST_DEOPT_UNBOXED] =
      (void *)&tj_rt_fast_deopt_unboxed;
  vm->rt_helpers[TJ_RT_HELPER_FAST_PUSH_ROOT] =
      (void *)&tj_rt_fast_push_root;
  vm->rt_helpers[TJ_RT_HELPER_MAKE_ARRAY] = (void *)&tj_rt_make_array;
  vm->rt_helpers[TJ_RT_HELPER_MAKE_OBJECT] = (void *)&tj_rt_make_object;
  vm->rt_helpers[TJ_RT_HELPER_GETGLOBAL] = (void *)&tj_rt_getglobal;
  vm->rt_helpers[TJ_RT_HELPER_SETGLOBAL] = (void *)&tj_rt_setglobal;
  vm->rt_helpers[TJ_RT_HELPER_MAKE_CLOSURE] =
      (void *)&tj_rt_make_closure;
  vm->rt_helpers[TJ_RT_HELPER_RAW_FUSED_GET] =
      (void *)&tj_rt_raw_scratch_getidx;
  vm->rt_helpers[TJ_RT_HELPER_RAW_FUSED_SET] =
      (void *)&tj_rt_raw_scratch_setidx;
  vm->rt_helpers[TJ_RT_HELPER_MAKE_NUMBER_RAW] =
      (void *)&tj_rt_make_number_raw;
  vm->rt_helpers[TJ_RT_HELPER_ASM_RESULT] = (void *)&tj_rt_asm_result;
}

/* ========================================================================= */
/* Executable code arena                                                     */
/* ========================================================================= */

#if defined(__aarch64__)

static bool apple_write_protect_supported(void) {
#if TJ_APPLE_MAP_JIT
  return pthread_jit_write_protect_supported_np() != 0;
#else
  return false;
#endif
}

static void jit_make_writable(JitChunk *chunk) {
#if TJ_APPLE_MAP_JIT
  if (chunk->apple_jit && apple_write_protect_supported()) {
    pthread_jit_write_protect_np(0);
    return;
  }
#endif
  (void)mprotect(chunk->base, chunk->cap, PROT_READ | PROT_WRITE);
}

static void jit_make_executable(JitChunk *chunk, uint8_t *dst, uint32_t bytes) {
#if TJ_APPLE_MAP_JIT
  if (chunk->apple_jit && apple_write_protect_supported()) {
    __builtin___clear_cache((char *)dst, (char *)dst + bytes);
    pthread_jit_write_protect_np(1);
    return;
  }
#endif
  (void)mprotect(chunk->base, chunk->cap, PROT_READ | PROT_EXEC);
  __builtin___clear_cache((char *)dst, (char *)dst + bytes);
}

static JitChunk *jit_new_chunk(VM *vm, uint32_t need) {
  long ps = sysconf(_SC_PAGESIZE);
  uint64_t page = (ps > 0) ? (uint64_t)ps : 16384u;
  uint64_t cap64 = page;
  while (cap64 < need) {
    cap64 += page;
  }
  if (cap64 > UINT32_MAX) {
    return NULL;
  }
  uint32_t cap = (uint32_t)cap64;
  void *mem = MAP_FAILED;
  bool apple_jit = false;
#if TJ_APPLE_MAP_JIT
  mem = mmap(NULL, cap, PROT_READ | PROT_WRITE | PROT_EXEC,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
  if (mem != MAP_FAILED) {
    apple_jit = true;
  }
#endif
  if (mem == MAP_FAILED) {
    mem = mmap(NULL, cap, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  }
  if (mem == MAP_FAILED) {
    return NULL;
  }
  JitChunk *chunk = calloc(1, sizeof(*chunk));
  if (!chunk) {
    munmap(mem, cap);
    return NULL;
  }
  chunk->base = (uint8_t *)mem;
  chunk->cap = cap;
  chunk->used = 0;
  chunk->apple_jit = apple_jit;
  chunk->next = vm->jit_chunks;
  vm->jit_chunks = chunk;
  vm->jit_mapped_bytes += cap;
  return chunk;
}

static uint8_t *jit_install_code(VM *vm, const uint32_t *code,
                                 uint32_t bytes) {
  uint32_t aligned = (bytes + 7u) & ~7u;
  JitChunk *chunk = NULL;
  for (JitChunk *c = vm->jit_chunks; c; c = c->next) {
    if (c->used <= c->cap && aligned <= c->cap - c->used) {
      chunk = c;
      break;
    }
  }
  if (!chunk) {
    chunk = jit_new_chunk(vm, aligned);
    if (!chunk) {
      return NULL;
    }
  }
  uint8_t *dst = chunk->base + chunk->used;
  jit_make_writable(chunk);
  memcpy(dst, code, bytes);
  if (aligned > bytes) {
    memset(dst + bytes, 0, aligned - bytes);
  }
  jit_make_executable(chunk, dst, bytes);
  chunk->used += aligned;
  vm->jit_arena_used_bytes += aligned;
  return dst;
}

void tj_jit_after_fork(VM *vm) {
  (void)vm;
#if TJ_APPLE_MAP_JIT
  if (apple_write_protect_supported()) {
    pthread_jit_write_protect_np(1);
  }
#endif
}

#endif /* __aarch64__ */

void tj_jit_free(VM *vm) {
  JitChunk *c = vm->jit_chunks;
  while (c) {
    JitChunk *next = c->next;
    munmap(c->base, c->cap);
    free(c);
    c = next;
  }
  vm->jit_chunks = NULL;
  JitSharedMap *sm = vm->jit_shared_maps;
  while (sm) {
    JitSharedMap *next = sm->next;
    munmap(sm->base, sm->size);
    free(sm);
    sm = next;
  }
  vm->jit_shared_maps = NULL;
  vm->jit_code_bytes = 0;
  vm->jit_arena_used_bytes = 0;
  vm->jit_mapped_bytes = 0;
  vm->jit_shared_bytes = 0;
  vm->jit_cache_hits = 0;
  vm->jit_cache_misses = 0;
  vm->jit_cache_puts = 0;
  memset(vm->cold_stubs, 0, sizeof(vm->cold_stubs));
  memset(vm->numeric_stubs, 0, sizeof(vm->numeric_stubs));
  vm->numeric_neg_stub = NULL;
  vm->numeric_sqrt_stub = NULL;
  vm->jit_stub_pack_attempted = false;
  vm->jit_stub_pack_loaded = false;
  if (vm->func_rt && vm->prog) {
    for (uint32_t i = 1; i < vm->func_rt_count; i++) {
      TjFuncRuntime *rt = &vm->func_rt[i];
      rt->jit_code = NULL;
      rt->jit_size = 0;
      rt->osr_off = 0;
      rt->hot = 0;
      rt->flags &=
          (uint8_t)~(F_COMPILED | F_COMPILING | F_JIT_DISABLED);
    }
  }
}

/* ========================================================================= */
/* AArch64 instruction encoders                                              */
/* ========================================================================= */

#if defined(__aarch64__)

enum {
  CC_EQ = 0,
  CC_NE = 1,
  CC_CS = 2,
  CC_CC = 3,
  CC_MI = 4,
  CC_PL = 5,
  CC_VS = 6,
  CC_VC = 7,
  CC_HI = 8,
  CC_LS = 9,
  CC_GE = 10,
  CC_LT = 11,
  CC_GT = 12,
  CC_LE = 13
};

static uint32_t enc_movz_w(int rd, uint32_t imm16, int shift) {
  return 0x52800000u | ((uint32_t)(shift / 16) << 21) |
         ((imm16 & 0xFFFFu) << 5) | (uint32_t)rd;
}

static uint32_t enc_movz_x(int rd, uint32_t imm16, int shift) {
  return 0xD2800000u | ((uint32_t)(shift / 16) << 21) |
         ((imm16 & 0xFFFFu) << 5) | (uint32_t)rd;
}

static uint32_t enc_movk_w(int rd, uint32_t imm16, int shift) {
  return 0x72800000u | ((uint32_t)(shift / 16) << 21) |
         ((imm16 & 0xFFFFu) << 5) | (uint32_t)rd;
}

static uint32_t enc_movk_x(int rd, uint32_t imm16, int shift) {
  return 0xF2800000u | ((uint32_t)(shift / 16) << 21) |
         ((imm16 & 0xFFFFu) << 5) | (uint32_t)rd;
}

static uint32_t enc_movn_x(int rd, uint32_t imm16, int shift) {
  return 0x92800000u | ((uint32_t)(shift / 16) << 21) |
         ((imm16 & 0xFFFFu) << 5) | (uint32_t)rd;
}

static uint32_t enc_movn_w(int rd, uint32_t imm16, int shift) {
  return 0x12800000u | ((uint32_t)(shift / 16) << 21) |
         ((imm16 & 0xFFFFu) << 5) | (uint32_t)rd;
}

static uint32_t enc_mov_x(int rd, int rm) {
  return 0xAA0003E0u | ((uint32_t)rm << 16) | (uint32_t)rd;
}

static uint32_t enc_mov_w(int rd, int rm) {
  return 0x2A0003E0u | ((uint32_t)rm << 16) | (uint32_t)rd;
}

static uint32_t enc_ldr_w(int rt, int rn, int byte_off) {
  return 0xB9400000u | (((uint32_t)byte_off / 4u) << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rt;
}

static uint32_t enc_ldrh_w(int rt, int rn, int byte_off) {
  return 0x79400000u | (((uint32_t)byte_off / 2u) << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rt;
}

static uint32_t enc_ldrb_w(int rt, int rn, int byte_off) {
  return 0x39400000u | ((uint32_t)byte_off << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rt;
}

static uint32_t enc_str_w(int rt, int rn, int byte_off) {
  return 0xB9000000u | (((uint32_t)byte_off / 4u) << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rt;
}

static uint32_t enc_strb_w(int rt, int rn, int byte_off) {
  return 0x39000000u | ((uint32_t)byte_off << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rt;
}

static uint32_t enc_strh_w(int rt, int rn, int byte_off) {
  return 0x79000000u | (((uint32_t)byte_off / 2u) << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rt;
}

static uint32_t enc_ldr_x(int rt, int rn, int byte_off) {
  return 0xF9400000u | (((uint32_t)byte_off / 8u) << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rt;
}

static uint32_t enc_str_x(int rt, int rn, int byte_off) {
  return 0xF9000000u | (((uint32_t)byte_off / 8u) << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rt;
}

static uint32_t enc_add_x_reg(int rd, int rn, int rm, int lsl) {
  return 0x8B000000u | ((uint32_t)rm << 16) |
         ((uint32_t)(lsl & 63) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_add_x_imm(int rd, int rn, uint32_t imm12) {
  return 0x91000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_adds_x_reg(int rd, int rn, int rm) {
  return 0xAB000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_sub_x_reg(int rd, int rn, int rm) {
  return 0xCB000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_subs_x_reg(int rd, int rn, int rm) {
  return 0xEB000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_add_w_reg(int rd, int rn, int rm) {
  return 0x0B000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_sub_w_reg(int rd, int rn, int rm) {
  return 0x4B000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_add_w_imm(int rd, int rn, uint32_t imm12) {
  return 0x11000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_sub_w_imm(int rd, int rn, uint32_t imm12) {
  return 0x51000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_sub_x_imm(int rd, int rn, uint32_t imm12) {
  return 0xD1000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_smull_x_w(int rd, int rn, int rm) {
  return 0x9B207C00u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_mul_x(int rd, int rn, int rm) {
  return 0x9B007C00u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_smulh_x(int rd, int rn, int rm) {
  return 0x9B407C00u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_umulh_x(int rd, int rn, int rm) {
  return 0x9BC07C00u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_sdiv_w(int rd, int rn, int rm) {
  return 0x1AC00C00u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_sdiv_x(int rd, int rn, int rm) {
  return 0x9AC00C00u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_udiv_x(int rd, int rn, int rm) {
  return 0x9AC00800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_msub_w(int rd, int rn, int rm, int ra) {
  return 0x1B008000u | ((uint32_t)rm << 16) | ((uint32_t)ra << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_msub_x(int rd, int rn, int rm, int ra) {
  return 0x9B008000u | ((uint32_t)rm << 16) | ((uint32_t)ra << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_orr_w(int rd, int rn, int rm) {
  return 0x2A000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_orr_x(int rd, int rn, int rm) {
  return 0xAA000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_and_w(int rd, int rn, int rm) {
  return 0x0A000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_eor_w(int rd, int rn, int rm) {
  return 0x4A000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_mvn_w(int rd, int rm) {
  return 0x2A200000u | ((uint32_t)rm << 16) | (31u << 5) | (uint32_t)rd;
}

static uint32_t enc_ubfm_w(int rd, int rn, uint32_t immr, uint32_t imms) {
  return 0x53000000u | ((immr & 63u) << 16) | ((imms & 63u) << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_sbfm_w(int rd, int rn, uint32_t immr, uint32_t imms) {
  return 0x13000000u | ((immr & 63u) << 16) | ((imms & 63u) << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_lsl_w(int rd, int rn, uint32_t shift) {
  return enc_ubfm_w(rd, rn, (32u - shift) & 31u, 31u - shift);
}

static uint32_t enc_lsr_w(int rd, int rn, uint32_t shift) {
  return enc_ubfm_w(rd, rn, shift & 31u, 31u);
}

static uint32_t enc_asr_w(int rd, int rn, uint32_t shift) {
  return enc_sbfm_w(rd, rn, shift & 31u, 31u);
}

static uint32_t enc_ubfm_x(int rd, int rn, uint32_t immr, uint32_t imms) {
  return 0xD3400000u | ((immr & 63u) << 16) | ((imms & 63u) << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_sbfm_x(int rd, int rn, uint32_t immr, uint32_t imms) {
  return 0x93400000u | ((immr & 63u) << 16) | ((imms & 63u) << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_lsl_x(int rd, int rn, uint32_t shift) {
  return enc_ubfm_x(rd, rn, (64u - shift) & 63u, 63u - shift);
}

static uint32_t enc_asr_x(int rd, int rn, uint32_t shift) {
  return enc_sbfm_x(rd, rn, shift & 63u, 63u);
}

static uint32_t enc_lslv_w(int rd, int rn, int rm) {
  return 0x1AC02000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_sxtw_x_w(int rd, int rn) {
  return 0x93407C00u | ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_cmp_w_reg(int rn, int rm) {
  return 0x6B00001Fu | ((uint32_t)rm << 16) | ((uint32_t)rn << 5);
}

static uint32_t enc_cmp_w_imm(int rn, uint32_t imm12) {
  return 0x71000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)rn << 5) | 31u;
}

static uint32_t enc_cmn_w_imm(int rn, uint32_t imm12) {
  return 0x3100001Fu | ((imm12 & 0xFFFu) << 10) | ((uint32_t)rn << 5);
}

static uint32_t enc_cmp_x_reg(int rn, int rm) {
  return 0xEB00001Fu | ((uint32_t)rm << 16) | ((uint32_t)rn << 5);
}

static uint32_t enc_cmp_x_imm(int rn, uint32_t imm12) {
  return 0xF100001Fu | ((imm12 & 0xFFFu) << 10) | ((uint32_t)rn << 5);
}

static uint32_t enc_csel_w(int rd, int rn, int rm, int cond) {
  return 0x1A800000u | ((uint32_t)rm << 16) | ((uint32_t)cond << 12) |
         ((uint32_t)rn << 5) | (uint32_t)rd;
}

/* CSET Wd, cond == CSINC Wd, WZR, WZR, invert(cond). */
static uint32_t enc_cset_w(int rd, int cond) {
  return 0x1A800400u | (31u << 16) | (((uint32_t)cond ^ 1u) << 12) |
         (31u << 5) | (uint32_t)rd;
}

static uint32_t enc_csel_x(int rd, int rn, int rm, int cond) {
  return 0x9A800000u | ((uint32_t)rm << 16) | ((uint32_t)cond << 12) |
         ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_cbz_w(int rt) {
  return 0x34000000u | (uint32_t)rt;
}

static uint32_t enc_cbnz_w(int rt) {
  return 0x35000000u | (uint32_t)rt;
}

static uint32_t enc_b(void) { return 0x14000000u; }

static uint32_t enc_bl(void) { return 0x94000000u; }

static uint32_t enc_b_cond(int cond) {
  return 0x54000000u | (uint32_t)cond;
}

static uint32_t enc_blr(int rn) {
  return 0xD63F0000u | ((uint32_t)rn << 5);
}

static uint32_t enc_br(int rn) {
  return 0xD61F0000u | ((uint32_t)rn << 5);
}

static uint32_t enc_fmov_d_x(int rd, int rn) {
  return 0x9E670000u | ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_fmov_x_d(int rd, int rn) {
  return 0x9E660000u | ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_fmov_d_d(int rd, int rn) {
  return 0x1E604000u | ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_fmov_s_w(int rd, int rn) {
  return 0x1E270000u | ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_fmov_w_s(int rd, int rn) {
  return 0x1E260000u | ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_fadd_d(int rd, int rn, int rm) {
  return 0x1E602800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_fsub_d(int rd, int rn, int rm) {
  return 0x1E603800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_fmul_d(int rd, int rn, int rm) {
  return 0x1E600800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_fdiv_d(int rd, int rn, int rm) {
  return 0x1E601800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_fneg_d(int rd, int rn) {
  return 0x1E614000u | ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_fsqrt_d(int rd, int rn) {
  return 0x1E61C000u | ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_fcmp_d(int rn, int rm) {
  return 0x1E602000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5);
}

static uint32_t enc_fadd_s(int rd, int rn, int rm) {
  return 0x1E202800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_fsub_s(int rd, int rn, int rm) {
  return 0x1E203800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_fmul_s(int rd, int rn, int rm) {
  return 0x1E200800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_fdiv_s(int rd, int rn, int rm) {
  return 0x1E201800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_fneg_s(int rd, int rn) {
  return 0x1E214000u | ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_fsqrt_s(int rd, int rn) {
  return 0x1E21C000u | ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_fcmp_s(int rn, int rm) {
  return 0x1E202000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5);
}

static uint32_t enc_sub_sp_imm(uint32_t imm) {
  return 0xD1000000u | ((imm & 0xFFFu) << 10) | (31u << 5) | 31u;
}

static uint32_t enc_add_sp_imm(uint32_t imm) {
  return 0x91000000u | ((imm & 0xFFFu) << 10) | (31u << 5) | 31u;
}

static uint32_t enc_stp_x(int rt1, int rt2, int rn, int byte_off) {
  uint32_t imm7 = ((uint32_t)byte_off / 8u) & 0x7Fu;
  return 0xA9000000u | (imm7 << 15) | ((uint32_t)rt2 << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rt1;
}

static uint32_t enc_stp_w(int rt1, int rt2, int rn, int byte_off) {
  uint32_t imm7 = ((uint32_t)byte_off / 4u) & 0x7Fu;
  return 0x29000000u | (imm7 << 15) | ((uint32_t)rt2 << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rt1;
}

static uint32_t enc_stp_d(int rt1, int rt2, int rn, int byte_off) {
  uint32_t imm7 = ((uint32_t)byte_off / 8u) & 0x7Fu;
  return 0x6D000000u | (imm7 << 15) | ((uint32_t)rt2 << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rt1;
}

static uint32_t enc_ldp_x(int rt1, int rt2, int rn, int byte_off) {
  uint32_t imm7 = ((uint32_t)byte_off / 8u) & 0x7Fu;
  return 0xA9400000u | (imm7 << 15) | ((uint32_t)rt2 << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rt1;
}

static uint32_t enc_ldp_d(int rt1, int rt2, int rn, int byte_off) {
  uint32_t imm7 = ((uint32_t)byte_off / 8u) & 0x7Fu;
  return 0x6D400000u | (imm7 << 15) | ((uint32_t)rt2 << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rt1;
}

#define A64_RET 0xD65F03C0u
#define A64_NOP 0xD503201Fu

_Static_assert(offsetof(VM, stack) % 8u == 0u, "VM.stack must be 8-aligned");
_Static_assert(offsetof(VM, const_vals) % 8u == 0u,
               "VM.const_vals must be 8-aligned");
_Static_assert(offsetof(VM, stack) < 32760 &&
                   offsetof(VM, const_vals) < 32760,
               "VM pointer fields exceed LDR immediate range");
_Static_assert(offsetof(VM, heap) % 8u == 0u, "VM.heap must be 8-aligned");
_Static_assert(offsetof(VM, heap) < 32760, "VM.heap offset too large");
_Static_assert(offsetof(VM, heap_used) % 4u == 0u &&
                   offsetof(VM, heap_cap) % 4u == 0u &&
                   offsetof(VM, heap_peak_used) % 4u == 0u &&
                   offsetof(VM, heap_allocs) % 4u == 0u,
               "VM heap counters must be 4-aligned");
_Static_assert(offsetof(VM, heap_used) < 16380 &&
                   offsetof(VM, heap_cap) < 16380 &&
                   offsetof(VM, heap_peak_used) < 16380 &&
                   offsetof(VM, heap_allocs) < 16380,
               "VM heap counter offsets exceed LDR range");
_Static_assert(offsetof(VM, gc_young_limit) % 4u == 0u &&
                   offsetof(VM, gc_young_limit) < 16380,
               "VM.gc_young_limit offset exceeds LDR range");
_Static_assert(offsetof(VM, sp) % 4u == 0u &&
                   offsetof(VM, stack_cap) % 4u == 0u &&
                   offsetof(VM, stack_peak) % 4u == 0u,
               "VM stack counters must be 4-aligned");
_Static_assert(offsetof(VM, sp) < 16380 &&
                   offsetof(VM, stack_cap) < 16380 &&
                   offsetof(VM, stack_peak) < 16380,
               "VM stack counter offsets exceed LDR range");
_Static_assert(offsetof(TjFuncRuntime, jit_code) % 8u == 0u,
               "TjFuncRuntime.jit_code must be 8-byte aligned for LDR X");
_Static_assert(offsetof(Program, funcs) % 8u == 0u,
               "Program.funcs must be 8-byte aligned for LDR X");

/* ========================================================================= */
/* JIT translator                                                            */
/* ========================================================================= */

enum {
  FIX_B = 0,
  FIX_BL,
  FIX_BCC,
  FIX_CBNZ,
  FIX_CBZ
};

typedef struct {
  uint32_t instr;
  int32_t target_bc;  /* >= 0: bytecode offset, -1: target_idx, -2: epilogue */
  uint32_t target_idx;
  uint8_t kind;
  uint8_t cond;
} JFixup;

typedef struct {
  uint32_t instr;
  uint8_t kind;
} JColdBranch;

enum {
  COLD_NONE = 0,
  COLD_GETIDX,
  COLD_SETIDX,
  COLD_GETPROP,
  COLD_SETPROP,
  COLD_BINOP_HELPER,
  COLD_NUM_BINOP,
  COLD_NUM_NEG,
  COLD_NUM_SQRT,
  COLD_NEG_HELPER,
  COLD_BUILTIN,
  COLD_CALL,
  COLD_MAKE_ARRAY,
  COLD_MAKE_OBJ,
  COLD_GETGLOBAL,
  COLD_SETGLOBAL,
  COLD_CLOSURE,
  COLD_CALLV,
  COLD_CALLVA,
  COLD_DEOPT,
  COLD_RAW_FUSED_GET,
  COLD_RAW_FUSED_SET
};

/*
 * Per-function out-of-line cold block.  Operand meaning depends on kind:
 *   GETIDX:      a=arr, b=idx, c=dst
 *   SETIDX:      a=arr, b=idx, c=val
 *   GETPROP:     a=obj, b=dst, imm=key
 *   SETPROP:     a=obj, b=val, imm=key
 *   BINOP_HELPER:a=a, b=b, c=dst, imm=op
 *   NUM_BINOP:   a=a, b=b, c=dst, imm=op
 *   NUM_NEG:     a=src, b=dst
 *   NUM_SQRT:    a=src, b=dst
 *   NEG_HELPER:  a=src, b=dst
 *   BUILTIN:     a=base, b=argc, c=dst, imm=bid
 *   CALL:        a=base, b=argc, c=dst, imm=fid
 *   MAKE_ARRAY:  a=base, b=count, c=dst
 *   MAKE_OBJ:    a=base, b=count, c=dst
 *   GETGLOBAL:   imm=key, c=dst
 *   SETGLOBAL:   imm=key, a=src
 *   CLOSURE:     a=env_base, b=env_count, c=dst, imm=fid
 *   CALLV:       a=fn_slot, b=base, c=argc, d=dst
 *   CALLVA:      a=fn_slot, b=arr_slot, c=dst
 *   DEOPT:       imm=resume_pc_rel
 *
 * The fast path in the hot function only contains conditional/unconditional
 * branches to these blocks.  All cold code lives after the function
 * epilogue (and OSR entry), and resumes hot execution through a fixup to the
 * next bytecode instruction.
 */
typedef struct {
  uint8_t kind;
  uint8_t a;
  uint8_t b;
  uint8_t c;
  uint8_t d;
  uint8_t la; /* vloc code of operand a */
  uint8_t lb; /* vloc code of operand b */
  uint8_t lc; /* vloc code of operand c */
  uint8_t ld; /* vloc code of destination */
  uint32_t imm;
  uint32_t imm2;
  int32_t resume_bc;
  uint8_t spill_n;
  uint8_t spill_reg[16];
  uint8_t spill_slot[16];
  JColdBranch *in;
  uint32_t nin;
  uint32_t capin;
} JColdBlock;

typedef struct {
  uint32_t pc;
  uint8_t root;
  uint8_t meta;
  uint8_t kind;
} LoopSite;

typedef struct {
  uint8_t root;
  uint8_t kind;
} LoopMeta;

typedef struct {
  uint32_t header;
  uint32_t end_pc; /* exclusive */
  uint32_t guard_after_idx;
  uint8_t nmeta;
  /*
   * meta[0]/meta[1] use dedicated base/length registers; meta[2] uses x17
   * for base and a native-frame slot for length; meta[3] spills both base
   * and length into the native frame.  This supports 3/4-array loops such
   * as KMP text/pattern/prefix and more complex numeric kernels.
   */
  LoopMeta meta[4];
  LoopSite *sites;
  uint32_t nsites;
  uint32_t cap_sites;
} LoopSpec;

/*
 * Guarded f64 loop promotion: pure floating-point loop bodies keep their
 * values as raw doubles in a small extension of the native JIT frame instead
 * of allocating a heap HJ_F64 object for every arithmetic instruction.
 */
enum {
  FL_IC_NORMAL = 0,
  FL_IC_CONST_F64 = 1,
  FL_IC_MOV_F64 = 2,
  FL_IC_BIN_F64 = 3,
  FL_IC_CMP_F64 = 4,
  FL_IC_NEG_F64 = 5,
  FL_IC_SKIP_FLAG = 0x40,
  FL_IC_DEAD_FLAG = 0x80
};

typedef struct {
  uint32_t pc;
  uint32_t branch_instr;
  uint32_t stub_idx;
  uint8_t nbox;
  uint8_t box_slots[32];
  uint8_t branch_kind;
  bool branch_pending;
} FLoopExitBox;

typedef struct {
  uint32_t header;
  uint32_t end_pc;
  uint32_t body_idx;
  uint32_t span;
  uint8_t *iclass; /* indexed by pc - header at instruction starts */
  uint8_t *op_a;   /* effective first source slot, 0xFF = bytecode */
  uint8_t *op_b;   /* effective second source slot, 0xFF = bytecode */
  uint8_t *op_d;   /* effective destination slot, 0xFF = bytecode */
  int16_t slot_shadow[256];
  uint8_t shadow_count;
  uint8_t dreg_count;
  uint8_t nguard;
  uint8_t guard_slots[32];
  FLoopExitBox *exits;
  uint32_t nexits;
} FLoopSpec;

typedef struct {
  uint32_t add_pc;
  uint32_t access_pc;
  uint8_t is_set;
  uint8_t ek;
} RawFuseSite;

typedef struct {
  VM *vm;
  TjFunc *fn;
  uint32_t fid;
  const uint8_t *bc;
  uint32_t bc_len;
  uint32_t *code;
  uint32_t len;
  uint32_t cap;
  uint32_t *bc_map;
  JFixup *fixups;
  uint32_t nfixups;
  uint32_t cap_fixups;
  TjJitReloc *relocs;
  uint32_t nrelocs;
  uint32_t cap_relocs;
  bool track_relocs;
  JColdBlock *colds;
  uint32_t ncolds;
  uint32_t cap_colds;
  LoopSpec *loops;
  uint32_t nloops;
  uint32_t cap_loops;
  FLoopSpec *floops;
  uint32_t nfloops;
  uint32_t cap_floops;
  int32_t osr_bc;
  uint32_t osr_off;
  uint32_t epilogue_idx;
  uint32_t frame_bytes;
  uint32_t loop_spill_off;
  uint32_t dreg_save_off;
  uint32_t dreg_save_bytes;
  uint8_t saved_dreg_pairs;
  uint8_t save_mask; /* bits 0..6 => x22..x28 saved in native frame */
  uint8_t hoist_valid;
  uint8_t hoist_param;
  uint8_t hoist_kind;
  uint8_t *hoist_sites; /* one byte per bytecode pc */
  RawFuseSite *fuse_sites;
  uint32_t nfuse;
  uint32_t fuse_off;
  bool fast_native;
  bool fast_skip_nilfill;
  bool fast_unboxed;
  uint64_t *fast_unboxed_wrap;
  uint64_t *fast_unboxed_bool;
  uint8_t *fast_targets;
  uint64_t *fast_live;
  uint32_t cur_pc;
  uint32_t fast_internal_idx;
  uint32_t fast_boundary_call;
  uint32_t fast_boundary_capacity;
  uint32_t fast_boundary_after_root;
  uint32_t fast_fail[16];
  uint8_t nfast_fail;
  uint32_t fast_frame_bytes;
  bool oom;
} JE;

static uint16_t bc_u16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int16_t bc_i16(const uint8_t *p) {
  return (int16_t)bc_u16(p);
}

static uint32_t emit(JE *e, uint32_t ins) {
  if (e->oom) {
    return 0;
  }
  if (e->len == e->cap) {
    uint64_t nc = e->cap ? (uint64_t)e->cap * 2u : 256u;
    if (nc > UINT32_MAX / 4u) {
      e->oom = true;
      return 0;
    }
    uint32_t *ncode = realloc(e->code, (size_t)nc * sizeof(uint32_t));
    if (!ncode) {
      e->oom = true;
      return 0;
    }
    e->code = ncode;
    e->cap = (uint32_t)nc;
  }
  uint32_t idx = e->len++;
  e->code[idx] = ins;
  return idx;
}

static void add_fixup(JE *e, uint32_t instr, int32_t target_bc,
                      uint32_t target_idx, uint8_t kind, uint8_t cond) {
  if (e->oom) {
    return;
  }
  if (e->nfixups == e->cap_fixups) {
    uint32_t nc = e->cap_fixups ? e->cap_fixups * 2u : 64u;
    JFixup *nf = realloc(e->fixups, (size_t)nc * sizeof(JFixup));
    if (!nf) {
      e->oom = true;
      return;
    }
    e->fixups = nf;
    e->cap_fixups = nc;
  }
  JFixup *f = &e->fixups[e->nfixups++];
  f->instr = instr;
  f->target_bc = target_bc;
  f->target_idx = target_idx;
  f->kind = kind;
  f->cond = cond;
}

static void fixup_bc(JE *e, uint32_t instr, int32_t target_bc, uint8_t kind,
                     uint8_t cond) {
  add_fixup(e, instr, target_bc, 0, kind, cond);
}

static void fixup_local(JE *e, uint32_t instr, uint32_t target_idx,
                        uint8_t kind) {
  add_fixup(e, instr, -1, target_idx, kind, 0);
}

static void fixup_epilogue(JE *e, uint32_t instr) {
  add_fixup(e, instr, -2, 0, FIX_B, 0);
}

static uint32_t cold_add(JE *e, uint8_t kind, int32_t resume_bc) {
  if (e->ncolds == e->cap_colds) {
    uint32_t nc = e->cap_colds ? e->cap_colds * 2u : 16u;
    JColdBlock *nb = realloc(e->colds, (size_t)nc * sizeof(JColdBlock));
    if (!nb) {
      e->oom = true;
      return 0;
    }
    e->colds = nb;
    e->cap_colds = nc;
  }
  JColdBlock *b = &e->colds[e->ncolds];
  memset(b, 0, sizeof(*b));
  b->kind = kind;
  b->resume_bc = resume_bc;
  b->imm2 = e->cur_pc;
  return e->ncolds++;
}

static void cold_branch(JE *e, uint32_t cold_idx, uint32_t instr,
                        uint8_t kind) {
  if (cold_idx >= e->ncolds) {
    e->oom = true;
    return;
  }
  JColdBlock *b = &e->colds[cold_idx];
  if (b->nin == b->capin) {
    uint32_t nc = b->capin ? b->capin * 2u : 8u;
    JColdBranch *nb = realloc(b->in, (size_t)nc * sizeof(JColdBranch));
    if (!nb) {
      e->oom = true;
      return;
    }
    b->in = nb;
    b->capin = nc;
  }
  b->in[b->nin].instr = instr;
  b->in[b->nin].kind = kind;
  b->nin++;
}

static void emit_cold_bcc(JE *e, uint32_t cold_idx, int cond) {
  uint32_t instr = emit(e, enc_b_cond(cond));
  cold_branch(e, cold_idx, instr, FIX_BCC);
}

static void emit_cold_cbz(JE *e, uint32_t cold_idx, int rt) {
  uint32_t instr = emit(e, enc_cbz_w(rt));
  cold_branch(e, cold_idx, instr, FIX_CBZ);
}

static void emit_cold_cbnz(JE *e, uint32_t cold_idx, int rt) {
  uint32_t instr = emit(e, enc_cbnz_w(rt));
  cold_branch(e, cold_idx, instr, FIX_CBNZ);
}

static void emit_cold_b(JE *e, uint32_t cold_idx) {
  uint32_t instr = emit(e, enc_b());
  cold_branch(e, cold_idx, instr, FIX_B);
}

static void cold_free(JE *e) {
  if (!e->colds) {
    return;
  }
  for (uint32_t i = 0; i < e->ncolds; i++) {
    free(e->colds[i].in);
  }
  free(e->colds);
  e->colds = NULL;
  e->ncolds = 0;
  e->cap_colds = 0;
}

static void loop_free(JE *e) {
  if (!e->loops) {
    return;
  }
  for (uint32_t i = 0; i < e->nloops; i++) {
    free(e->loops[i].sites);
  }
  free(e->loops);
  e->loops = NULL;
  e->nloops = 0;
  e->cap_loops = 0;
}

static void floop_free(JE *e) {
  if (!e->floops) {
    return;
  }
  for (uint32_t i = 0; i < e->nfloops; i++) {
    free(e->floops[i].iclass);
    free(e->floops[i].op_a);
    free(e->floops[i].op_b);
    free(e->floops[i].op_d);
    free(e->floops[i].exits);
  }
  free(e->floops);
  e->floops = NULL;
  e->nfloops = 0;
  e->cap_floops = 0;
}

static void jit_record_reloc(JE *e, uint32_t offset, uint32_t kind,
                             uint32_t helper) {
  if (!e->track_relocs || e->oom) {
    return;
  }
  if (e->nrelocs == e->cap_relocs) {
    uint32_t nc = e->cap_relocs ? e->cap_relocs * 2u : 32u;
    TjJitReloc *nr =
        realloc(e->relocs, (size_t)nc * sizeof(TjJitReloc));
    if (!nr) {
      e->oom = true;
      return;
    }
    e->relocs = nr;
    e->cap_relocs = nc;
  }
  TjJitReloc *r = &e->relocs[e->nrelocs++];
  r->offset = offset;
  r->kind = kind;
  r->helper = helper;
  r->reserved = 0;
}

/*
 * Position-independent runtime helper load. x19 is the VM pointer in the
 * main JIT ABI and in cold stubs; numeric stubs receive the VM in x0. The
 * load offset is an ABI dependency recorded as a relocation, never a host
 * function address.
 */
static void emit_rt_helper_load(JE *e, int reg, int vm_reg,
                                uint32_t helper) {
  if (helper >= TJ_RT_HELPER_COUNT) {
    e->oom = true;
    return;
  }
  int off = (int)offsetof(VM, rt_helpers) + (int)helper * 8;
  uint32_t idx = emit(e, enc_ldr_x(reg, vm_reg, off));
  if (!e->oom) {
    jit_record_reloc(e, idx * 4u, TJ_JIT_RELOC_HELPER_TABLE, helper);
  }
}

static void emit_call_rt_helper(JE *e, uint32_t helper) {
  emit_rt_helper_load(e, 16, 19, helper);
  emit(e, enc_blr(16));
}

static void emit_tail_rt_helper(JE *e, int vm_reg, uint32_t helper) {
  emit_rt_helper_load(e, 16, vm_reg, helper);
  emit(e, enc_br(16));
}

static void emit_stub_ldr(JE *e, int reg, int byte_off, uint32_t reloc_kind,
                          uint32_t helper) {
  uint32_t idx = emit(e, enc_ldr_x(reg, 19, byte_off));
  if (!e->oom) {
    jit_record_reloc(e, idx * 4u, reloc_kind, helper);
  }
}

static void emit_mov_w_imm(JE *e, int rd, uint32_t value) {
  uint32_t lo = value & 0xFFFFu;
  uint32_t hi = value >> 16;
  if (lo == 0) {
    emit(e, enc_movz_w(rd, hi, 16));
  } else {
    emit(e, enc_movz_w(rd, lo, 0));
    if (hi) {
      emit(e, enc_movk_w(rd, hi, 16));
    }
  }
}

static void emit_mov_x_imm64(JE *e, int rd, uint64_t value) {
  if (value == UINT64_MAX) {
    emit(e, enc_movn_x(rd, 0, 0));
    return;
  }
  bool started = false;
  for (int shift = 0; shift < 64; shift += 16) {
    uint32_t chunk = (uint32_t)((value >> shift) & 0xFFFFu);
    if (!started) {
      if (chunk || shift == 48) {
        emit(e, enc_movz_x(rd, chunk, shift));
        started = true;
      }
    } else if (chunk) {
      emit(e, enc_movk_x(rd, chunk, shift));
    }
  }
}

static bool append_code_alignment(JE *e) {
  if (e->len & 1u) {
    emit(e, A64_NOP);
  }
  return !e->oom;
}

static void emit_reload_regs(JE *e) {
  emit(e, enc_ldr_x(9, 19, (int)offsetof(VM, stack)));
  emit(e, enc_add_x_reg(20, 9, 21, 0));
}

/* Fill frame slots [argc, nregs) with TJ_NIL using paired 32-bit stores. */
static void emit_frame_nil_fill(JE *e, int base_reg, uint32_t argc,
                                uint32_t nregs) {
  if (nregs <= argc) {
    return;
  }
  emit_mov_w_imm(e, 14, TJ_NIL);
  uint32_t i = argc;
  if (i & 1u) {
    emit(e, enc_str_w(14, base_reg, (int)i * 4));
    i++;
  }
  for (; i + 1u < nregs; i += 2u) {
    emit(e, enc_stp_w(14, 14, base_reg, (int)i * 4));
  }
  if (i < nregs) {
    emit(e, enc_str_w(14, base_reg, (int)i * 4));
  }
}

static void emit_abs_stack_index(JE *e, int wreg, uint32_t reg) {
  emit(e, enc_lsr_w(wreg, 21, 2));
  if (reg) {
    emit(e, enc_add_w_imm(wreg, wreg, reg));
  }
}

typedef struct {
  uint8_t kind; /* IR_LOC_SLOT / IR_LOC_REG */
  uint8_t reg;
  uint8_t slot;
} VLoc;

static VLoc vloc_slot(uint8_t slot) {
  VLoc l;
  l.kind = IR_LOC_SLOT;
  l.reg = 0;
  l.slot = slot;
  return l;
}

static VLoc vloc_reg(uint8_t reg, uint8_t slot) {
  VLoc l;
  l.kind = IR_LOC_REG;
  l.reg = reg;
  l.slot = slot;
  return l;
}

static uint8_t vloc_code(VLoc l) {
  return l.kind == IR_LOC_REG ? (uint8_t)(0x80u | l.reg) : 0u;
}

static void emit_vload(JE *e, int w, VLoc l) {
  if (l.kind == IR_LOC_REG) {
    if (w != l.reg) {
      emit(e, enc_mov_w(w, l.reg));
    }
  } else {
    emit(e, enc_ldr_w(w, 20, (int)l.slot * 4));
  }
}

static void emit_vstore(JE *e, int w, VLoc l) {
  if (l.kind == IR_LOC_REG) {
    if (w != l.reg) {
      emit(e, enc_mov_w(l.reg, w));
    }
  } else {
    emit(e, enc_str_w(w, 20, (int)l.slot * 4));
  }
}

static bool resolve_stub_fixups(JE *e, uint32_t slow_idx);
static void jit_ensure_stub_pack(VM *vm);

/* ========================================================================= */
/* Shared cold-path helper stubs                                             */
/* ========================================================================= */

_Static_assert(offsetof(VM, cold_stubs) % 8u == 0u,
               "VM.cold_stubs must be 8-byte aligned");
_Static_assert(offsetof(VM, rt_helpers) % 8u == 0u,
               "VM.rt_helpers must be 8-byte aligned");
_Static_assert(offsetof(VM, rt_helpers) +
                       (TJ_RT_HELPER_COUNT - 1u) * 8u < 32760u,
               "VM.rt_helpers offset exceeds LDR immediate range");
_Static_assert(offsetof(VM, cold_stubs) +
                       (TJ_COLD_STUB_COUNT - 1u) * 8u < 32760u,
               "VM.cold_stubs offset exceeds LDR immediate range");
_Static_assert(offsetof(VM, numeric_stubs) +
                       (OP_GE - OP_ADD) * 8u < 32760u,
               "VM.numeric_stubs offset exceeds LDR immediate range");

static uint32_t cold_stub_helper_slot(uint32_t idx) {
  switch (idx) {
    case TJ_COLD_GETIDX: return TJ_RT_HELPER_GETIDX;
    case TJ_COLD_SETIDX: return TJ_RT_HELPER_SETIDX;
    case TJ_COLD_GETPROP: return TJ_RT_HELPER_GETPROP;
    case TJ_COLD_SETPROP: return TJ_RT_HELPER_SETPROP;
    case TJ_COLD_BINOP: return TJ_RT_HELPER_BINOP;
    case TJ_COLD_NEG: return TJ_RT_HELPER_NEG;
    case TJ_COLD_BUILTIN: return TJ_RT_HELPER_BUILTIN;
    case TJ_COLD_CALL: return TJ_RT_HELPER_CALL;
    case TJ_COLD_MAKE_ARRAY: return TJ_RT_HELPER_MAKE_ARRAY;
    case TJ_COLD_MAKE_OBJ: return TJ_RT_HELPER_MAKE_OBJECT;
    case TJ_COLD_GETGLOBAL: return TJ_RT_HELPER_GETGLOBAL;
    case TJ_COLD_SETGLOBAL: return TJ_RT_HELPER_SETGLOBAL;
    case TJ_COLD_CLOSURE: return TJ_RT_HELPER_MAKE_CLOSURE;
    case TJ_COLD_CALLV: return TJ_RT_HELPER_CALLV;
    case TJ_COLD_CALLVA: return TJ_RT_HELPER_CALLVA;
    case TJ_COLD_DEOPT: return TJ_RT_HELPER_DEOPT;
    case TJ_COLD_RAW_FUSED_GET: return TJ_RT_HELPER_RAW_FUSED_GET;
    case TJ_COLD_RAW_FUSED_SET: return TJ_RT_HELPER_RAW_FUSED_SET;
    default: return UINT32_MAX;
  }
}

/*
 * Build one shared runtime trampoline:
 *   in:  w0=VM, w1..w3 = helper args, w4 = dst byte offset (0xffffffff = none)
 *        for TJ_COLD_CALL_INDIRECT: x17 = target, args already in w0/w2/w3
 *   out: w0 = result, x20 reloaded after possible VM stack growth,
 *        x9..x16 preserved (cold paths never disturb the fast path).
 */
static uint32_t *jit_emit_cold_stub_buffer(VM *vm, uint32_t idx,
                                           uint32_t *out_bytes) {
  JE e;
  memset(&e, 0, sizeof(e));
  e.vm = vm;
  e.cap = 256;
  e.code = malloc((size_t)e.cap * sizeof(uint32_t));
  if (!e.code) {
    return NULL;
  }
  emit(&e, enc_sub_sp_imm(80));
  emit(&e, enc_stp_x(9, 10, 31, 0));
  emit(&e, enc_stp_x(11, 12, 31, 16));
  emit(&e, enc_stp_x(13, 14, 31, 32));
  emit(&e, enc_stp_x(15, 30, 31, 48));
  emit(&e, enc_str_x(16, 31, 72));
  if (idx == TJ_COLD_CALL_INDIRECT) {
    emit(&e, enc_str_x(17, 31, 64));
    emit(&e, enc_blr(17));
    emit(&e, enc_ldr_x(9, 19, (int)offsetof(VM, stack)));
    emit(&e, enc_add_x_reg(20, 9, 21, 0));
    emit(&e, enc_ldp_x(9, 10, 31, 0));
    emit(&e, enc_ldp_x(11, 12, 31, 16));
    emit(&e, enc_ldp_x(13, 14, 31, 32));
    emit(&e, enc_ldp_x(15, 30, 31, 48));
    emit(&e, enc_ldr_x(16, 31, 72));
    emit(&e, enc_add_sp_imm(80));
    emit(&e, A64_RET);
  } else if (idx == TJ_COLD_RAW_FUSED_GET ||
             idx == TJ_COLD_RAW_FUSED_SET) {
    uint32_t helper = cold_stub_helper_slot(idx);
    if (helper == UINT32_MAX) {
      free(e.code);
      return NULL;
    }
    emit_call_rt_helper(&e, helper);
    emit(&e, enc_ldr_x(30, 31, 56));
    emit(&e, enc_ldr_x(9, 19, (int)offsetof(VM, stack)));
    emit(&e, enc_add_x_reg(20, 9, 21, 0));
    emit(&e, enc_ldp_x(9, 10, 31, 0));
    emit(&e, enc_ldp_x(11, 12, 31, 16));
    emit(&e, enc_ldp_x(13, 14, 31, 32));
    emit(&e, enc_ldp_x(15, 30, 31, 48));
    emit(&e, enc_ldr_x(16, 31, 72));
    emit(&e, enc_add_sp_imm(80));
    emit(&e, A64_RET);
  } else {
    uint32_t helper = cold_stub_helper_slot(idx);
    if (helper == UINT32_MAX) {
      free(e.code);
      return NULL;
    }
    emit(&e, enc_str_x(4, 31, 64));
    emit_call_rt_helper(&e, helper);
    emit(&e, enc_ldr_x(4, 31, 64));
    emit(&e, enc_ldr_x(30, 31, 56));
    emit(&e, enc_ldr_x(9, 19, (int)offsetof(VM, stack)));
    emit(&e, enc_add_x_reg(20, 9, 21, 0));
    emit(&e, enc_cmn_w_imm(4, 1));
    uint32_t skip = emit(&e, enc_b_cond(CC_EQ));
    emit(&e, enc_add_x_reg(9, 20, 4, 0));
    emit(&e, enc_str_w(0, 9, 0));
    uint32_t skip_idx = e.len;
    fixup_local(&e, skip, skip_idx, FIX_BCC);
    emit(&e, enc_ldp_x(9, 10, 31, 0));
    emit(&e, enc_ldp_x(11, 12, 31, 16));
    emit(&e, enc_ldp_x(13, 14, 31, 32));
    emit(&e, enc_ldp_x(15, 30, 31, 48));
    emit(&e, enc_ldr_x(16, 31, 72));
    emit(&e, enc_add_sp_imm(80));
    emit(&e, A64_RET);
  }
  bool ok = !e.oom && resolve_stub_fixups(&e, e.len);
  if (ok && !append_code_alignment(&e)) {
    ok = false;
  }
  uint64_t bytes64 = (uint64_t)e.len * 4u;
  uint32_t *out = NULL;
  if (ok && bytes64 > 0 && bytes64 <= UINT32_MAX) {
    out = e.code;
    e.code = NULL;
    *out_bytes = (uint32_t)bytes64;
  }
  free(e.code);
  free(e.fixups);
  cold_free(&e);
  loop_free(&e);
  return out;
}

static void *build_cold_stub(VM *vm, uint32_t idx) {
  uint32_t bytes = 0;
  uint32_t *code = jit_emit_cold_stub_buffer(vm, idx, &bytes);
  if (!code) {
    return NULL;
  }
  uint8_t *installed = jit_install_code(vm, code, bytes);
  if (installed) {
    vm->jit_code_bytes += bytes;
  }
  free(code);
  return installed;
}

static void *jit_get_cold_stub(VM *vm, uint32_t idx) {
  if (idx >= TJ_COLD_STUB_COUNT) {
    return NULL;
  }
  if (!vm->cold_stubs[idx] && vm->cfg.jit_cache_socket &&
      !vm->jit_stub_pack_attempted) {
    jit_ensure_stub_pack(vm);
  }
  if (!vm->cold_stubs[idx]) {
    vm->cold_stubs[idx] = build_cold_stub(vm, idx);
  }
  return vm->cold_stubs[idx];
}

static void emit_cold_store_offset(JE *e, bool store, uint32_t dst) {
  if (store) {
    emit_mov_w_imm(e, 4, dst * 4u);
  } else {
    emit(e, enc_movn_w(4, 0, 0));
  }
}

static void emit_cold_varg(JE *e, int w, uint8_t slot, uint8_t lcode) {
  if (lcode & 0x80u) {
    int r = lcode & 0x7Fu;
    if (w != r) {
      emit(e, enc_mov_w(w, r));
    }
  } else {
    emit(e, enc_ldr_w(w, 20, (int)slot * 4));
  }
}

static void emit_cold_dst_setup(JE *e, uint8_t slot, uint8_t lcode) {
  if (lcode & 0x80u) {
    emit(e, enc_movn_w(4, 0, 0));
  } else {
    emit_mov_w_imm(e, 4, (uint32_t)slot * 4u);
  }
}

static void emit_cold_dst_finish(JE *e, uint8_t lcode) {
  if (lcode & 0x80u) {
    emit(e, enc_mov_w(lcode & 0x7Fu, 0));
  }
}

static void emit_cold_call_stub(JE *e, uint32_t stub_idx) {
  if (!jit_get_cold_stub(e->vm, stub_idx)) {
    e->oom = true;
    return;
  }
  emit_stub_ldr(e, 16,
                (int)offsetof(VM, cold_stubs) + (int)stub_idx * 8,
                TJ_JIT_RELOC_COLD_STUB, stub_idx);
  emit(e, enc_blr(16));
}

static void emit_cold_resume(JE *e, const JColdBlock *blk) {
  for (uint8_t i = 0; i < blk->spill_n; i++) {
    emit(e, enc_ldr_w(blk->spill_reg[i], 20,
                      (int)blk->spill_slot[i] * 4));
  }
  uint32_t br = emit(e, enc_b());
  fixup_bc(e, br, blk->resume_bc, FIX_B, 0);
}

static void cold_snapshot_spills(JE *e, uint32_t first, const VLoc *cur,
                                 uint32_t nregs) {
  for (uint32_t ci = first; ci < e->ncolds; ci++) {
    JColdBlock *b = &e->colds[ci];
    if (b->kind == COLD_DEOPT) {
      continue;
    }
    b->spill_n = 0;
    for (uint32_t s = 0; s < nregs && s < 256u; s++) {
      if (cur[s].kind != IR_LOC_REG) {
        continue;
      }
      uint8_t reg = cur[s].reg;
      bool dup = false;
      for (uint8_t k = 0; k < b->spill_n; k++) {
        if (b->spill_reg[k] == reg) {
          dup = true;
          break;
        }
      }
      if (dup || b->spill_n >= 16) {
        continue;
      }
      b->spill_reg[b->spill_n] = reg;
      b->spill_slot[b->spill_n] = (uint8_t)s;
      b->spill_n++;
    }
  }
}

static bool emit_cold_blocks(JE *e) {
  for (uint32_t ci = 0; ci < e->ncolds; ci++) {
    JColdBlock *blk = &e->colds[ci];
    uint32_t start = e->len;
    for (uint32_t i = 0; i < blk->nin; i++) {
      JColdBranch *b = &blk->in[i];
      int64_t delta = (int64_t)start - (int64_t)b->instr;
      if (b->kind == FIX_B) {
        if (delta < -(1LL << 25) || delta >= (1LL << 25)) {
          return false;
        }
        e->code[b->instr] |= (uint32_t)delta & 0x03FFFFFFu;
      } else {
        if (delta < -(1LL << 18) || delta >= (1LL << 18)) {
          return false;
        }
        e->code[b->instr] |= ((uint32_t)delta & 0x7FFFFu) << 5;
      }
    }
    if (e->fast_native) {
      for (uint8_t si = 0; si < blk->spill_n; si++) {
        emit(e, enc_str_w(blk->spill_reg[si], 20,
                          (int)blk->spill_slot[si] * 4));
      }
      emit(e, enc_mov_x(0, 19));
      emit_mov_w_imm(e, 1, e->fid);
      emit_mov_w_imm(e, 2, blk->imm2);
      emit(e, enc_mov_x(3, 20));
      emit_mov_w_imm(e, 4, e->fn->nregs);
      emit(e, enc_mov_w(5, 25));
      if (e->fast_unboxed) {
        uint32_t pc = blk->imm2;
        uint64_t wmask =
            (e->fast_unboxed_wrap && pc <= e->bc_len)
                ? e->fast_unboxed_wrap[pc]
                : 0u;
        uint64_t bmask =
            (e->fast_unboxed_bool && pc <= e->bc_len)
                ? e->fast_unboxed_bool[pc]
                : 0u;
        emit_mov_x_imm64(e, 6, wmask);
        emit_mov_x_imm64(e, 7, bmask);
        emit_call_rt_helper(e, TJ_RT_HELPER_FAST_DEOPT_UNBOXED);
      } else {
        emit_call_rt_helper(e, TJ_RT_HELPER_FAST_DEOPT);
      }
      uint32_t br = emit(e, enc_b());
      fixup_epilogue(e, br);
      if (e->oom) {
        return false;
      }
      continue;
    }
    if (blk->kind != COLD_DEOPT) {
      for (uint8_t si = 0; si < blk->spill_n; si++) {
        emit(e, enc_str_w(blk->spill_reg[si], 20,
                          (int)blk->spill_slot[si] * 4));
      }
    }
    switch ((uint32_t)blk->kind) {
      case COLD_GETIDX:
        emit(e, enc_mov_x(0, 19));
        emit_cold_varg(e, 1, blk->a, blk->la);
        emit_cold_varg(e, 2, blk->b, blk->lb);
        emit_cold_dst_setup(e, blk->c, blk->ld);
        emit_cold_call_stub(e, TJ_COLD_GETIDX);
        emit_cold_dst_finish(e, blk->ld);
        emit_cold_resume(e, blk);
        break;
      case COLD_SETIDX:
        emit(e, enc_mov_x(0, 19));
        emit_cold_varg(e, 1, blk->a, blk->la);
        emit_cold_varg(e, 2, blk->b, blk->lb);
        emit_cold_varg(e, 3, blk->c, blk->lc);
        emit_cold_store_offset(e, false, 0);
        emit_cold_call_stub(e, TJ_COLD_SETIDX);
        emit_cold_resume(e, blk);
        break;
      case COLD_GETPROP:
        emit(e, enc_mov_x(0, 19));
        emit_cold_varg(e, 1, blk->a, blk->la);
        emit_mov_w_imm(e, 2, blk->imm);
        emit_cold_dst_setup(e, blk->b, blk->ld);
        emit_cold_call_stub(e, TJ_COLD_GETPROP);
        emit_cold_dst_finish(e, blk->ld);
        emit_cold_resume(e, blk);
        break;
      case COLD_SETPROP:
        emit(e, enc_mov_x(0, 19));
        emit_cold_varg(e, 1, blk->a, blk->la);
        emit_cold_varg(e, 2, blk->b, blk->lb);
        emit_mov_w_imm(e, 3, blk->imm);
        emit_cold_store_offset(e, false, 0);
        emit_cold_call_stub(e, TJ_COLD_SETPROP);
        emit_cold_resume(e, blk);
        break;
      case COLD_BINOP_HELPER:
        emit(e, enc_mov_x(0, 19));
        emit_mov_w_imm(e, 1, blk->imm);
        emit_cold_varg(e, 2, blk->a, blk->la);
        emit_cold_varg(e, 3, blk->b, blk->lb);
        emit_cold_dst_setup(e, blk->c, blk->ld);
        emit_cold_call_stub(e, TJ_COLD_BINOP);
        emit_cold_dst_finish(e, blk->ld);
        emit_cold_resume(e, blk);
        break;
      case COLD_NUM_BINOP:
      case COLD_NUM_NEG:
      case COLD_NUM_SQRT: {
        if (!jit_get_cold_stub(e->vm, TJ_COLD_CALL_INDIRECT)) {
          return false;
        }
        emit(e, enc_mov_x(0, 19));
        emit_cold_varg(e, 2, blk->a, blk->la);
        if (blk->kind == COLD_NUM_BINOP) {
          emit_cold_varg(e, 3, blk->b, blk->lb);
          uint32_t ni = (uint32_t)(blk->imm - OP_ADD);
          emit_stub_ldr(
              e, 17,
              (int)offsetof(VM, numeric_stubs) + (int)ni * 8,
              TJ_JIT_RELOC_NUMERIC_STUB, blk->imm);
        } else if (blk->kind == COLD_NUM_NEG) {
          emit_stub_ldr(e, 17,
                        (int)offsetof(VM, numeric_neg_stub),
                        TJ_JIT_RELOC_NUMERIC_NEG, 0);
        } else {
          emit_stub_ldr(e, 17,
                        (int)offsetof(VM, numeric_sqrt_stub),
                        TJ_JIT_RELOC_NUMERIC_SQRT, 0);
        }
        emit_stub_ldr(
            e, 16,
            (int)offsetof(VM, cold_stubs) +
                (int)TJ_COLD_CALL_INDIRECT * 8,
            TJ_JIT_RELOC_COLD_STUB, TJ_COLD_CALL_INDIRECT);
        emit(e, enc_blr(16));
        {
          uint8_t dslot =
              blk->kind == COLD_NUM_BINOP ? blk->c : blk->b;
          if (blk->ld & 0x80u) {
            emit(e, enc_mov_w(blk->ld & 0x7Fu, 0));
          } else {
            emit(e, enc_str_w(0, 20, (int)dslot * 4));
          }
        }
        emit_cold_resume(e, blk);
        break;
      }
      case COLD_NEG_HELPER:
        emit(e, enc_mov_x(0, 19));
        emit_cold_varg(e, 1, blk->a, blk->la);
        emit_cold_dst_setup(e, blk->b, blk->ld);
        emit_cold_call_stub(e, TJ_COLD_NEG);
        emit_cold_dst_finish(e, blk->ld);
        emit_cold_resume(e, blk);
        break;
      case COLD_BUILTIN:
        emit(e, enc_mov_x(0, 19));
        emit_mov_w_imm(e, 1, blk->imm);
        emit_abs_stack_index(e, 2, blk->a);
        emit_mov_w_imm(e, 3, blk->b);
        emit_cold_store_offset(e, true, blk->c);
        emit_cold_call_stub(e, TJ_COLD_BUILTIN);
        emit_cold_dst_finish(e, blk->ld);
        emit_cold_resume(e, blk);
        break;
      case COLD_CALL:
        emit(e, enc_mov_x(0, 19));
        emit_mov_w_imm(e, 1, blk->imm);
        emit_abs_stack_index(e, 2, blk->a);
        emit_mov_w_imm(e, 3, blk->b);
        emit_cold_store_offset(e, true, blk->c);
        emit_cold_call_stub(e, TJ_COLD_CALL);
        emit_cold_dst_finish(e, blk->ld);
        emit_cold_resume(e, blk);
        break;
      case COLD_MAKE_ARRAY:
      case COLD_MAKE_OBJ:
        emit(e, enc_mov_x(0, 19));
        emit_abs_stack_index(e, 1, blk->a);
        emit_mov_w_imm(e, 2, blk->b);
        emit_cold_store_offset(e, true, blk->c);
        emit_cold_call_stub(e, blk->kind == COLD_MAKE_ARRAY
                                    ? TJ_COLD_MAKE_ARRAY
                                    : TJ_COLD_MAKE_OBJ);
        emit_cold_resume(e, blk);
        break;
      case COLD_GETGLOBAL:
        emit(e, enc_mov_x(0, 19));
        emit_mov_w_imm(e, 1, blk->imm);
        emit_cold_store_offset(e, true, blk->c);
        emit_cold_call_stub(e, TJ_COLD_GETGLOBAL);
        emit_cold_resume(e, blk);
        break;
      case COLD_SETGLOBAL:
        emit(e, enc_mov_x(0, 19));
        emit_mov_w_imm(e, 1, blk->imm);
        emit(e, enc_ldr_w(2, 20, (int)blk->a * 4));
        emit_cold_store_offset(e, false, 0);
        emit_cold_call_stub(e, TJ_COLD_SETGLOBAL);
        emit_cold_resume(e, blk);
        break;
      case COLD_CLOSURE:
        emit(e, enc_mov_x(0, 19));
        emit_mov_w_imm(e, 1, blk->imm);
        emit_abs_stack_index(e, 2, blk->a);
        emit_mov_w_imm(e, 3, blk->b);
        emit_cold_store_offset(e, true, blk->c);
        emit_cold_call_stub(e, TJ_COLD_CLOSURE);
        emit_cold_resume(e, blk);
        break;
      case COLD_CALLV:
        emit(e, enc_mov_x(0, 19));
        emit(e, enc_ldr_w(1, 20, (int)blk->a * 4));
        emit_abs_stack_index(e, 2, blk->b);
        emit_mov_w_imm(e, 3, blk->c);
        emit_cold_store_offset(e, true, blk->d);
        emit_cold_call_stub(e, TJ_COLD_CALLV);
        emit_cold_resume(e, blk);
        break;
      case COLD_CALLVA:
        emit(e, enc_mov_x(0, 19));
        emit(e, enc_ldr_w(1, 20, (int)blk->a * 4));
        emit(e, enc_ldr_w(2, 20, (int)blk->b * 4));
        emit_cold_store_offset(e, true, blk->c);
        emit_cold_call_stub(e, TJ_COLD_CALLVA);
        emit_cold_resume(e, blk);
        break;
      case COLD_DEOPT: {
        emit(e, enc_mov_x(0, 19));
        emit_mov_w_imm(e, 1, e->fid);
        emit_mov_w_imm(e, 2, blk->imm);
        emit_abs_stack_index(e, 3, 0);
        emit_cold_store_offset(e, false, 0);
        emit_cold_call_stub(e, TJ_COLD_DEOPT);
        uint32_t br = emit(e, enc_b());
        fixup_epilogue(e, br);
        break;
      }
      case COLD_RAW_FUSED_GET:
        emit(e, enc_mov_x(0, 19));
        emit(e, enc_ldr_x(1, 31, (int)e->fuse_off));
        emit(e, enc_ldr_w(2, 31, (int)e->fuse_off + 12));
        emit_cold_varg(e, 3, blk->b, blk->lb);
        emit(e, enc_ldr_w(4, 31, (int)e->fuse_off + 8));
        emit_cold_call_stub(e, TJ_COLD_RAW_FUSED_GET);
        if (blk->lc & 0x80u) {
          emit(e, enc_mov_w(blk->lc & 0x7Fu, 0));
        } else {
          emit(e, enc_str_w(0, 20, (int)blk->c * 4));
        }
        emit_cold_resume(e, blk);
        break;
      case COLD_RAW_FUSED_SET:
        emit(e, enc_mov_x(0, 19));
        emit(e, enc_ldr_x(1, 31, (int)e->fuse_off));
        emit(e, enc_ldr_w(2, 31, (int)e->fuse_off + 12));
        emit_cold_varg(e, 3, blk->b, blk->lb);
        emit_cold_varg(e, 4, blk->c, blk->lc);
        emit(e, enc_ldr_w(5, 31, (int)e->fuse_off + 8));
        emit_cold_call_stub(e, TJ_COLD_RAW_FUSED_SET);
        emit_cold_resume(e, blk);
        break;
      default:
        return false;
    }
    if (e->oom) {
      return false;
    }
  }
  return true;
}

static bool reg_ok(const TjFunc *fn, uint32_t r) {
  return r < fn->nregs;
}

static void emit_prologue(JE *e) {
  /*
   * x19=VM*, x20=regs, x21=frame byte offset.  The fixed part is 32 bytes;
   * optional callee-saved registers and a guarded-f64 raw-double shadow area
   * follow only when the function actually needs them.
   */
  uint32_t frame = e->frame_bytes >= 32u ? e->frame_bytes : 32u;
  emit(e, enc_sub_sp_imm(frame));
  emit(e, enc_stp_x(19, 20, 31, 0));
  emit(e, enc_stp_x(21, 30, 31, 16));
  uint32_t off = 32u;
  for (int reg = 22; reg <= 28; reg++) {
    if (e->save_mask & (1u << (uint32_t)(reg - 22))) {
      emit(e, enc_str_x(reg, 31, (int)off));
      off += 8u;
    }
  }
  e->fuse_off = off;
  if (e->nfuse) {
    off += 24u;
  }
  e->dreg_save_off = off;
  for (uint32_t p = 0; p < e->saved_dreg_pairs; p++) {
    emit(e, enc_stp_d(8 + (int)p * 2, 9 + (int)p * 2, 31,
                      (int)e->dreg_save_off + (int)p * 16));
  }
  emit(e, enc_mov_x(19, 0));
  emit(e, enc_mov_x(20, 1));
  emit(e, enc_ldr_x(9, 19, (int)offsetof(VM, stack)));
  emit(e, enc_sub_x_reg(21, 20, 9));
}

/* ========================================================================= */
/* Shared numeric JIT fast-path stubs                                        */
/* ========================================================================= */

static void stub_branch_slow(JE *e, uint32_t instr, uint8_t kind) {
  add_fixup(e, instr, -1, UINT32_MAX, kind, 0);
}

static void emit_stub_slow_cond(JE *e, int cond) {
  uint32_t instr = emit(e, enc_b_cond(cond));
  stub_branch_slow(e, instr, FIX_BCC);
}

static void emit_stub_slow_uncond(JE *e) {
  uint32_t instr = emit(e, enc_b());
  stub_branch_slow(e, instr, FIX_B);
}

static int int_cond_for_op(uint8_t op, bool is_unsigned) {
  switch ((TjOp)op) {
    case OP_EQ: return CC_EQ;
    case OP_NE: return CC_NE;
    case OP_LT: return is_unsigned ? CC_CC : CC_LT;
    case OP_LE: return is_unsigned ? CC_LS : CC_LE;
    case OP_GT: return is_unsigned ? CC_HI : CC_GT;
    case OP_GE: return is_unsigned ? CC_CS : CC_GE;
    default: return -1;
  }
}

static int float_cond_for_op(uint8_t op) {
  switch ((TjOp)op) {
    case OP_EQ: return CC_EQ;
    case OP_NE: return CC_NE;
    case OP_LT: return CC_MI;
    case OP_LE: return CC_LS;
    case OP_GT: return CC_GT;
    case OP_GE: return CC_GE;
    default: return -1;
  }
}

static int float_negate_cond(int cond) {
  switch (cond) {
    case CC_EQ: return CC_NE;
    case CC_NE: return CC_EQ;
    case CC_MI: return CC_PL;
    case CC_PL: return CC_MI;
    case CC_LS: return CC_HI;
    case CC_HI: return CC_LS;
    case CC_GT: return CC_LE;
    case CC_LE: return CC_GT;
    case CC_GE: return CC_LT;
    case CC_LT: return CC_GE;
    default: return -1;
  }
}

static void emit_stub_bool_result(JE *e, int cond) {
  emit_mov_w_imm(e, 0, TJ_TRUE);
  emit_mov_w_imm(e, 1, TJ_FALSE);
  emit(e, enc_csel_w(0, 0, 1, cond));
  emit(e, A64_RET);
}

static void emit_stub_alloc_result(JE *e, uint32_t kind, bool wide) {
  (void)wide;
  emit_mov_w_imm(e, 1, kind);
  emit(e, enc_mov_x(2, 12));
  emit_tail_rt_helper(e, 0, TJ_RT_HELPER_MAKE_NUMBER_RAW);
}

static void emit_stub_small_setup(JE *e) {
  /* w4 = top 5 bits (12..15): tag 3 plus subkind 0..3. */
  emit(e, enc_sub_w_imm(4, 4, 12));
  emit(e, enc_lsl_w(5, 4, 31));
  emit(e, enc_lsr_w(5, 5, 31));
  emit_mov_w_imm(e, 6, 8);
  emit(e, enc_lslv_w(5, 6, 5));
  emit_mov_w_imm(e, 6, 1);
  emit(e, enc_lslv_w(6, 6, 5));
  emit(e, enc_sub_w_imm(6, 6, 1));
  emit(e, enc_sub_w_imm(7, 5, 1));
  emit_mov_w_imm(e, 8, 1);
  emit(e, enc_lslv_w(7, 8, 7));
  emit(e, enc_mvn_w(8, 6));
  emit(e, enc_lsr_w(9, 4, 1));
}

static void emit_stub_decode_small(JE *e, int raw, int dst, int tmp) {
  /* Uses w6 mask, w7 signbit, w8 inverse mask, w9 unsigned flag. */
  emit(e, enc_and_w(dst, raw, 6));
  emit(e, enc_and_w(tmp, dst, 7));
  emit(e, enc_cmp_w_imm(tmp, 0));
  emit(e, enc_csel_w(tmp, 8, 31, CC_NE));
  emit(e, enc_cmp_w_imm(9, 0));
  emit(e, enc_csel_w(tmp, tmp, 31, CC_EQ));
  emit(e, enc_orr_w(dst, dst, tmp));
}

static void emit_stub_small_arith(JE *e, uint8_t op) {
  emit_stub_small_setup(e);
  emit_stub_decode_small(e, 2, 10, 12);
  emit_stub_decode_small(e, 3, 11, 13);
  int cond = int_cond_for_op(op, false);
  if (cond >= 0) {
    emit(e, enc_cmp_w_reg(10, 11));
    emit_stub_bool_result(e, cond);
    return;
  }
  emit(e, enc_sxtw_x_w(10, 10));
  emit(e, enc_sxtw_x_w(11, 11));
  switch ((TjOp)op) {
    case OP_ADD:
      emit(e, enc_add_x_reg(14, 10, 11, 0));
      break;
    case OP_SUB:
      emit(e, enc_sub_x_reg(14, 10, 11));
      break;
    case OP_MUL:
      emit(e, enc_mul_x(14, 10, 11));
      break;
    case OP_DIV:
      emit(e, enc_cmp_x_imm(11, 0));
      emit_stub_slow_cond(e, CC_EQ);
      emit(e, enc_sdiv_x(14, 10, 11));
      break;
    case OP_MOD:
      emit(e, enc_cmp_x_imm(11, 0));
      emit_stub_slow_cond(e, CC_EQ);
      emit(e, enc_sdiv_x(15, 10, 11));
      emit(e, enc_msub_x(14, 15, 11, 10));
      break;
    default:
      emit_stub_slow_uncond(e);
      return;
  }
  emit(e, enc_sxtw_x_w(12, 7));
  emit(e, enc_sub_x_imm(13, 12, 1));
  emit(e, enc_sub_x_reg(12, 31, 12));
  emit(e, enc_cmp_w_imm(9, 0));
  emit(e, enc_csel_x(12, 12, 31, CC_EQ));
  emit(e, enc_csel_x(13, 13, 6, CC_EQ));
  emit(e, enc_cmp_x_reg(14, 12));
  emit_stub_slow_cond(e, CC_LT);
  emit(e, enc_cmp_x_reg(14, 13));
  emit_stub_slow_cond(e, CC_GT);
  emit(e, enc_lsl_w(15, 4, 27));
  emit_mov_w_imm(e, 16, 0x60000000u);
  emit(e, enc_orr_w(15, 15, 16));
  emit(e, enc_lsl_w(14, 14, 5));
  emit(e, enc_lsr_w(14, 14, 5));
  emit(e, enc_orr_w(0, 14, 15));
  emit(e, A64_RET);
}

static void emit_stub_i32_arith(JE *e, uint8_t op) {
  emit(e, enc_ldr_w(10, 7, 4));
  emit(e, enc_ldr_w(11, 8, 4));
  int cond = int_cond_for_op(op, false);
  if (cond >= 0) {
    emit(e, enc_cmp_w_reg(10, 11));
    emit_stub_bool_result(e, cond);
    return;
  }
  emit(e, enc_sxtw_x_w(10, 10));
  emit(e, enc_sxtw_x_w(11, 11));
  switch ((TjOp)op) {
    case OP_ADD:
      emit(e, enc_add_x_reg(12, 10, 11, 0));
      break;
    case OP_SUB:
      emit(e, enc_sub_x_reg(12, 10, 11));
      break;
    case OP_MUL:
      emit(e, enc_mul_x(12, 10, 11));
      break;
    case OP_DIV:
      emit(e, enc_cmp_x_imm(11, 0));
      emit_stub_slow_cond(e, CC_EQ);
      emit(e, enc_sdiv_x(12, 10, 11));
      break;
    case OP_MOD:
      emit(e, enc_cmp_x_imm(11, 0));
      emit_stub_slow_cond(e, CC_EQ);
      emit(e, enc_sdiv_x(13, 10, 11));
      emit(e, enc_msub_x(12, 13, 11, 10));
      break;
    default:
      emit_stub_slow_uncond(e);
      return;
  }
  emit_mov_w_imm(e, 13, 0x80000000u);
  emit(e, enc_sxtw_x_w(13, 13));
  emit(e, enc_cmp_x_reg(12, 13));
  emit_stub_slow_cond(e, CC_LT);
  emit_mov_w_imm(e, 14, 0x7FFFFFFFu);
  emit(e, enc_cmp_x_reg(12, 14));
  emit_stub_slow_cond(e, CC_GT);
  emit_stub_alloc_result(e, HJ_I32, false);
}

static void emit_stub_u32_arith(JE *e, uint8_t op) {
  emit(e, enc_ldr_w(10, 7, 4));
  emit(e, enc_ldr_w(11, 8, 4));
  int cond = int_cond_for_op(op, true);
  if (cond >= 0) {
    emit(e, enc_cmp_w_reg(10, 11));
    emit_stub_bool_result(e, cond);
    return;
  }
  switch ((TjOp)op) {
    case OP_ADD:
      emit(e, enc_add_x_reg(12, 10, 11, 0));
      break;
    case OP_SUB:
      emit(e, enc_sub_x_reg(12, 10, 11));
      break;
    case OP_MUL:
      emit(e, enc_mul_x(12, 10, 11));
      break;
    case OP_DIV:
      emit(e, enc_cmp_x_imm(11, 0));
      emit_stub_slow_cond(e, CC_EQ);
      emit(e, enc_udiv_x(12, 10, 11));
      break;
    case OP_MOD:
      emit(e, enc_cmp_x_imm(11, 0));
      emit_stub_slow_cond(e, CC_EQ);
      emit(e, enc_udiv_x(13, 10, 11));
      emit(e, enc_msub_x(12, 13, 11, 10));
      break;
    default:
      emit_stub_slow_uncond(e);
      return;
  }
  emit(e, enc_cmp_x_imm(12, 0));
  emit_stub_slow_cond(e, CC_LT);
  emit_mov_w_imm(e, 13, 0xFFFFFFFFu);
  emit(e, enc_cmp_x_reg(12, 13));
  emit_stub_slow_cond(e, CC_HI);
  emit_stub_alloc_result(e, HJ_U32, false);
}

static void emit_stub_load_i64_pair(JE *e) {
  emit(e, enc_ldr_w(10, 7, 4));
  emit(e, enc_ldr_w(11, 8, 4));
  emit(e, enc_ldr_w(12, 7, 8));
  emit(e, enc_ldr_w(13, 8, 8));
  emit(e, enc_lsl_x(12, 12, 32));
  emit(e, enc_lsl_x(13, 13, 32));
  emit(e, enc_orr_x(10, 10, 12));
  emit(e, enc_orr_x(11, 11, 13));
}

static void emit_stub_i64_arith(JE *e, uint8_t op) {
  emit_stub_load_i64_pair(e);
  int cond = int_cond_for_op(op, false);
  if (cond >= 0) {
    emit(e, enc_cmp_x_reg(10, 11));
    emit_stub_bool_result(e, cond);
    return;
  }
  switch ((TjOp)op) {
    case OP_ADD:
      emit(e, enc_adds_x_reg(12, 10, 11));
      emit_stub_slow_cond(e, CC_VS);
      break;
    case OP_SUB:
      emit(e, enc_subs_x_reg(12, 10, 11));
      emit_stub_slow_cond(e, CC_VS);
      break;
    case OP_MUL:
      emit(e, enc_smulh_x(13, 10, 11));
      emit(e, enc_mul_x(12, 10, 11));
      emit(e, enc_asr_x(14, 12, 63));
      emit(e, enc_cmp_x_reg(13, 14));
      emit_stub_slow_cond(e, CC_NE);
      break;
    case OP_DIV: {
      emit(e, enc_cmp_x_imm(11, 0));
      emit_stub_slow_cond(e, CC_EQ);
      emit_mov_x_imm64(e, 13, 0x8000000000000000ULL);
      emit(e, enc_cmp_x_reg(10, 13));
      uint32_t not_min = emit(e, enc_b_cond(CC_NE));
      emit_mov_x_imm64(e, 14, UINT64_MAX);
      emit(e, enc_cmp_x_reg(11, 14));
      emit_stub_slow_cond(e, CC_EQ);
      uint32_t div_ok = e->len;
      fixup_local(e, not_min, div_ok, FIX_BCC);
      emit(e, enc_sdiv_x(12, 10, 11));
      break;
    }
    case OP_MOD:
      emit(e, enc_cmp_x_imm(11, 0));
      emit_stub_slow_cond(e, CC_EQ);
      emit(e, enc_sdiv_x(13, 10, 11));
      emit(e, enc_msub_x(12, 13, 11, 10));
      break;
    default:
      emit_stub_slow_uncond(e);
      return;
  }
  emit_stub_alloc_result(e, HJ_I64, true);
}

static void emit_stub_u64_arith(JE *e, uint8_t op) {
  emit_stub_load_i64_pair(e);
  int cond = int_cond_for_op(op, true);
  if (cond >= 0) {
    emit(e, enc_cmp_x_reg(10, 11));
    emit_stub_bool_result(e, cond);
    return;
  }
  switch ((TjOp)op) {
    case OP_ADD:
      emit(e, enc_adds_x_reg(12, 10, 11));
      emit_stub_slow_cond(e, CC_CS);
      break;
    case OP_SUB:
      emit(e, enc_subs_x_reg(12, 10, 11));
      emit_stub_slow_cond(e, CC_CC);
      break;
    case OP_MUL:
      emit(e, enc_umulh_x(13, 10, 11));
      emit(e, enc_cmp_x_imm(13, 0));
      emit_stub_slow_cond(e, CC_NE);
      emit(e, enc_mul_x(12, 10, 11));
      break;
    case OP_DIV:
      emit(e, enc_cmp_x_imm(11, 0));
      emit_stub_slow_cond(e, CC_EQ);
      emit(e, enc_udiv_x(12, 10, 11));
      break;
    case OP_MOD:
      emit(e, enc_cmp_x_imm(11, 0));
      emit_stub_slow_cond(e, CC_EQ);
      emit(e, enc_udiv_x(13, 10, 11));
      emit(e, enc_msub_x(12, 13, 11, 10));
      break;
    default:
      emit_stub_slow_uncond(e);
      return;
  }
  emit_stub_alloc_result(e, HJ_U64, true);
}

static void emit_stub_f32_arith(JE *e, uint8_t op) {
  emit(e, enc_ldr_w(10, 7, 4));
  emit(e, enc_ldr_w(11, 8, 4));
  emit(e, enc_fmov_s_w(0, 10));
  emit(e, enc_fmov_s_w(1, 11));
  int cond = float_cond_for_op(op);
  if (cond >= 0) {
    emit(e, enc_fcmp_s(0, 1));
    emit_stub_bool_result(e, cond);
    return;
  }
  switch ((TjOp)op) {
    case OP_ADD: emit(e, enc_fadd_s(2, 0, 1)); break;
    case OP_SUB: emit(e, enc_fsub_s(2, 0, 1)); break;
    case OP_MUL: emit(e, enc_fmul_s(2, 0, 1)); break;
    case OP_DIV: emit(e, enc_fdiv_s(2, 0, 1)); break;
    default:
      emit_stub_slow_uncond(e);
      return;
  }
  emit(e, enc_fmov_w_s(12, 2));
  emit_stub_alloc_result(e, HJ_F32, false);
}

static void emit_stub_f64_arith(JE *e, uint8_t op) {
  emit_stub_load_i64_pair(e);
  emit(e, enc_fmov_d_x(0, 10));
  emit(e, enc_fmov_d_x(1, 11));
  int cond = float_cond_for_op(op);
  if (cond >= 0) {
    emit(e, enc_fcmp_d(0, 1));
    emit_stub_bool_result(e, cond);
    return;
  }
  switch ((TjOp)op) {
    case OP_ADD: emit(e, enc_fadd_d(2, 0, 1)); break;
    case OP_SUB: emit(e, enc_fsub_d(2, 0, 1)); break;
    case OP_MUL: emit(e, enc_fmul_d(2, 0, 1)); break;
    case OP_DIV: emit(e, enc_fdiv_d(2, 0, 1)); break;
    default:
      emit_stub_slow_uncond(e);
      return;
  }
  emit(e, enc_fmov_x_d(12, 2));
  emit_stub_alloc_result(e, HJ_F64, true);
}

static bool resolve_stub_fixups(JE *e, uint32_t slow_idx) {
  for (uint32_t i = 0; i < e->nfixups; i++) {
    JFixup *f = &e->fixups[i];
    uint32_t target = f->target_idx == UINT32_MAX ? slow_idx : f->target_idx;
    int64_t delta = (int64_t)target - (int64_t)f->instr;
    if (f->kind == FIX_B || f->kind == FIX_BL) {
      if (delta < -(1LL << 25) || delta >= (1LL << 25)) {
        return false;
      }
      e->code[f->instr] |= (uint32_t)delta & 0x03FFFFFFu;
    } else {
      if (delta < -(1LL << 18) || delta >= (1LL << 18)) {
        return false;
      }
      e->code[f->instr] |= ((uint32_t)delta & 0x7FFFFu) << 5;
    }
  }
  return true;
}

static bool emit_numeric_binop_stub(JE *e, uint8_t op) {
  emit(e, enc_lsr_w(4, 2, 27));
  emit(e, enc_lsr_w(5, 3, 27));
  emit(e, enc_cmp_w_reg(4, 5));
  uint32_t skip_small = emit(e, enc_b_cond(CC_NE));
  emit(e, enc_cmp_w_imm(4, 12));
  uint32_t skip_small2 = emit(e, enc_b_cond(CC_CC));
  emit_stub_small_arith(e, op);
  uint32_t check_heap = e->len;
  fixup_local(e, skip_small, check_heap, FIX_BCC);
  fixup_local(e, skip_small2, check_heap, FIX_BCC);

  emit(e, enc_lsr_w(4, 2, 29));
  emit(e, enc_cmp_w_imm(4, 2));
  emit_stub_slow_cond(e, CC_NE);
  emit(e, enc_lsr_w(5, 3, 29));
  emit(e, enc_cmp_w_imm(5, 2));
  emit_stub_slow_cond(e, CC_NE);
  emit(e, enc_lsl_w(4, 2, 3));
  emit(e, enc_lsr_w(4, 4, 3));
  emit(e, enc_lsl_w(5, 3, 3));
  emit(e, enc_lsr_w(5, 5, 3));
  emit(e, enc_ldr_x(6, 0, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(7, 6, 4, 2));
  emit(e, enc_add_x_reg(8, 6, 5, 2));
  emit(e, enc_ldr_w(9, 7, 0));
  emit(e, enc_lsr_w(9, 9, 27));
  emit(e, enc_ldr_w(10, 8, 0));
  emit(e, enc_lsr_w(10, 10, 27));
  emit(e, enc_cmp_w_reg(9, 10));
  emit_stub_slow_cond(e, CC_NE);

  uint32_t skip_i32 = emit(e, enc_cmp_w_imm(9, 4));
  uint32_t br_i32 = emit(e, enc_b_cond(CC_NE));
  emit_stub_i32_arith(e, op);
  uint32_t next_i32 = e->len;
  fixup_local(e, br_i32, next_i32, FIX_BCC);
  (void)skip_i32;

  emit(e, enc_cmp_w_imm(9, 5));
  uint32_t br_u32 = emit(e, enc_b_cond(CC_NE));
  emit_stub_u32_arith(e, op);
  uint32_t next_u32 = e->len;
  fixup_local(e, br_u32, next_u32, FIX_BCC);

  emit(e, enc_cmp_w_imm(9, 6));
  uint32_t br_i64 = emit(e, enc_b_cond(CC_NE));
  emit_stub_i64_arith(e, op);
  uint32_t next_i64 = e->len;
  fixup_local(e, br_i64, next_i64, FIX_BCC);

  emit(e, enc_cmp_w_imm(9, 7));
  uint32_t br_u64 = emit(e, enc_b_cond(CC_NE));
  emit_stub_u64_arith(e, op);
  uint32_t next_u64 = e->len;
  fixup_local(e, br_u64, next_u64, FIX_BCC);

  emit(e, enc_cmp_w_imm(9, 8));
  uint32_t br_f32 = emit(e, enc_b_cond(CC_NE));
  emit_stub_f32_arith(e, op);
  uint32_t next_f32 = e->len;
  fixup_local(e, br_f32, next_f32, FIX_BCC);

  emit(e, enc_cmp_w_imm(9, 9));
  emit_stub_slow_cond(e, CC_NE);
  emit_stub_f64_arith(e, op);

  uint32_t slow_idx = e->len;
  emit_mov_w_imm(e, 1, op);
  emit_tail_rt_helper(e, 0, TJ_RT_HELPER_BINOP);
  return resolve_stub_fixups(e, slow_idx);
}

static bool emit_numeric_neg_stub(JE *e) {
  emit(e, enc_lsr_w(4, 2, 27));
  emit(e, enc_cmp_w_imm(4, 12));
  uint32_t skip_small = emit(e, enc_b_cond(CC_CC));
  emit_stub_small_setup(e);
  emit_stub_decode_small(e, 2, 10, 12);
  emit(e, enc_cmp_w_imm(9, 0));
  uint32_t small_unsigned_br = emit(e, enc_b_cond(CC_NE));
  emit(e, enc_sxtw_x_w(10, 10));
  emit(e, enc_sub_x_reg(14, 31, 10));
  emit(e, enc_sxtw_x_w(12, 7));
  emit(e, enc_sub_x_imm(13, 12, 1));
  emit(e, enc_sub_x_reg(12, 31, 12));
  emit(e, enc_cmp_x_reg(14, 12));
  emit_stub_slow_cond(e, CC_LT);
  emit(e, enc_cmp_x_reg(14, 13));
  emit_stub_slow_cond(e, CC_GT);
  emit(e, enc_lsl_w(15, 4, 27));
  emit_mov_w_imm(e, 16, 0x60000000u);
  emit(e, enc_orr_w(15, 15, 16));
  emit(e, enc_lsl_w(14, 14, 5));
  emit(e, enc_lsr_w(14, 14, 5));
  emit(e, enc_orr_w(0, 14, 15));
  emit(e, A64_RET);

  uint32_t small_unsigned = e->len;
  fixup_local(e, small_unsigned_br, small_unsigned, FIX_BCC);
  emit(e, enc_cmp_w_imm(4, 2));
  uint32_t not_u8 = emit(e, enc_b_cond(CC_NE));
  emit(e, enc_sub_w_reg(12, 31, 10));
  emit(e, enc_lsl_w(12, 12, 5));
  emit(e, enc_lsr_w(12, 12, 5));
  emit_mov_w_imm(e, 13, 0x68000000u);
  emit(e, enc_orr_w(0, 12, 13));
  emit(e, A64_RET);
  uint32_t small_u16 = e->len;
  fixup_local(e, not_u8, small_u16, FIX_BCC);
  emit(e, enc_sub_w_reg(12, 31, 10));
  emit(e, enc_lsl_w(12, 12, 3));
  emit(e, enc_lsr_w(12, 12, 3));
  emit(e, enc_mov_w(0, 12));
  emit(e, A64_RET);

  uint32_t check_heap = e->len;
  fixup_local(e, skip_small, check_heap, FIX_BCC);
  emit(e, enc_lsr_w(4, 2, 29));
  emit(e, enc_cmp_w_imm(4, 2));
  emit_stub_slow_cond(e, CC_NE);
  emit(e, enc_lsl_w(4, 2, 3));
  emit(e, enc_lsr_w(4, 4, 3));
  emit(e, enc_ldr_x(6, 0, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(7, 6, 4, 2));
  emit(e, enc_ldr_w(9, 7, 0));
  emit(e, enc_lsr_w(9, 9, 27));

  emit(e, enc_cmp_w_imm(9, 4));
  uint32_t br_i32 = emit(e, enc_b_cond(CC_NE));
  emit(e, enc_ldr_w(10, 7, 4));
  emit(e, enc_sxtw_x_w(10, 10));
  emit(e, enc_sub_x_reg(12, 31, 10));
  emit_mov_w_imm(e, 13, 0x80000000u);
  emit(e, enc_sxtw_x_w(13, 13));
  emit(e, enc_cmp_x_reg(12, 13));
  emit_stub_slow_cond(e, CC_LT);
  emit_mov_w_imm(e, 14, 0x7FFFFFFFu);
  emit(e, enc_cmp_x_reg(12, 14));
  emit_stub_slow_cond(e, CC_GT);
  emit_stub_alloc_result(e, HJ_I32, false);
  uint32_t next_i32 = e->len;
  fixup_local(e, br_i32, next_i32, FIX_BCC);

  emit(e, enc_cmp_w_imm(9, 5));
  uint32_t br_u32 = emit(e, enc_b_cond(CC_NE));
  emit(e, enc_ldr_w(10, 7, 4));
  emit(e, enc_sub_x_reg(12, 31, 10));
  emit_stub_alloc_result(e, HJ_I64, true);
  uint32_t next_u32 = e->len;
  fixup_local(e, br_u32, next_u32, FIX_BCC);

  emit(e, enc_cmp_w_imm(9, 6));
  uint32_t br_i64 = emit(e, enc_b_cond(CC_NE));
  emit(e, enc_ldr_w(10, 7, 4));
  emit(e, enc_ldr_w(12, 7, 8));
  emit(e, enc_lsl_x(12, 12, 32));
  emit(e, enc_orr_x(10, 10, 12));
  emit_mov_x_imm64(e, 13, 0x8000000000000000ULL);
  emit(e, enc_cmp_x_reg(10, 13));
  emit_stub_slow_cond(e, CC_EQ);
  emit(e, enc_sub_x_reg(12, 31, 10));
  emit_stub_alloc_result(e, HJ_I64, true);
  uint32_t next_i64 = e->len;
  fixup_local(e, br_i64, next_i64, FIX_BCC);

  emit(e, enc_cmp_w_imm(9, 7));
  uint32_t br_u64 = emit(e, enc_b_cond(CC_NE));
  emit_stub_slow_uncond(e);
  uint32_t next_u64 = e->len;
  fixup_local(e, br_u64, next_u64, FIX_BCC);

  emit(e, enc_cmp_w_imm(9, 8));
  uint32_t br_f32 = emit(e, enc_b_cond(CC_NE));
  emit(e, enc_ldr_w(10, 7, 4));
  emit(e, enc_fmov_s_w(0, 10));
  emit(e, enc_fneg_s(1, 0));
  emit(e, enc_fmov_w_s(12, 1));
  emit_stub_alloc_result(e, HJ_F32, false);
  uint32_t next_f32 = e->len;
  fixup_local(e, br_f32, next_f32, FIX_BCC);

  emit(e, enc_cmp_w_imm(9, 9));
  emit_stub_slow_cond(e, CC_NE);
  emit(e, enc_ldr_w(10, 7, 4));
  emit(e, enc_ldr_w(12, 7, 8));
  emit(e, enc_lsl_x(12, 12, 32));
  emit(e, enc_orr_x(10, 10, 12));
  emit(e, enc_fmov_d_x(0, 10));
  emit(e, enc_fneg_d(1, 0));
  emit(e, enc_fmov_x_d(12, 1));
  emit_stub_alloc_result(e, HJ_F64, true);

  uint32_t slow_idx = e->len;
  emit(e, enc_mov_x(1, 2));
  emit_tail_rt_helper(e, 0, TJ_RT_HELPER_NEG);
  return resolve_stub_fixups(e, slow_idx);
}

static bool emit_numeric_sqrt_stub(JE *e) {
  emit(e, enc_lsr_w(4, 2, 29));
  emit(e, enc_cmp_w_imm(4, 2));
  emit_stub_slow_cond(e, CC_NE);
  emit(e, enc_lsl_w(4, 2, 3));
  emit(e, enc_lsr_w(4, 4, 3));
  emit(e, enc_ldr_x(5, 0, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(6, 5, 4, 2));
  emit(e, enc_ldr_w(7, 6, 0));
  emit(e, enc_lsr_w(7, 7, 27));

  emit(e, enc_cmp_w_imm(7, 8));
  uint32_t br_f64 = emit(e, enc_b_cond(CC_NE));
  emit(e, enc_ldr_w(8, 6, 4));
  emit(e, enc_fmov_s_w(0, 8));
  emit(e, enc_fsqrt_s(1, 0));
  emit(e, enc_fmov_w_s(12, 1));
  emit_stub_alloc_result(e, HJ_F32, false);
  uint32_t f64_idx = e->len;
  fixup_local(e, br_f64, f64_idx, FIX_BCC);

  emit(e, enc_cmp_w_imm(7, 9));
  emit_stub_slow_cond(e, CC_NE);
  emit(e, enc_ldr_w(8, 6, 4));
  emit(e, enc_ldr_w(9, 6, 8));
  emit(e, enc_lsl_x(9, 9, 32));
  emit(e, enc_orr_x(8, 8, 9));
  emit(e, enc_fmov_d_x(0, 8));
  emit(e, enc_fsqrt_d(1, 0));
  emit(e, enc_fmov_x_d(12, 1));
  emit_stub_alloc_result(e, HJ_F64, true);

  uint32_t slow_idx = e->len;
  emit(e, enc_mov_x(1, 2));
  emit_tail_rt_helper(e, 0, TJ_RT_HELPER_SQRT);
  return resolve_stub_fixups(e, slow_idx);
}

static uint32_t *jit_emit_stub_buffer(VM *vm,
                                      bool (*emit_fn)(JE *, uint8_t),
                                      uint8_t op, uint32_t *out_bytes) {
  JE e;
  memset(&e, 0, sizeof(e));
  e.vm = vm;
  e.cap = 1024;
  e.code = malloc((size_t)e.cap * sizeof(uint32_t));
  if (!e.code) {
    return NULL;
  }
  bool ok = emit_fn(&e, op);
  if (ok && !append_code_alignment(&e)) {
    ok = false;
  }
  uint64_t bytes64 = (uint64_t)e.len * 4u;
  uint32_t *out = NULL;
  if (ok && bytes64 > 0 && bytes64 <= UINT32_MAX) {
    out = e.code;
    e.code = NULL;
    *out_bytes = (uint32_t)bytes64;
  }
  free(e.code);
  free(e.fixups);
  cold_free(&e);
  loop_free(&e);
  return out;
}

static void *jit_build_stub(VM *vm, bool (*emit_fn)(JE *, uint8_t), uint8_t op) {
  uint32_t bytes = 0;
  uint32_t *code = jit_emit_stub_buffer(vm, emit_fn, op, &bytes);
  if (!code) {
    return NULL;
  }
  uint8_t *installed = jit_install_code(vm, code, bytes);
  if (installed) {
    vm->jit_code_bytes += bytes;
  }
  free(code);
  return installed;
}

static bool emit_neg_stub_entry(JE *e, uint8_t op) {
  (void)op;
  return emit_numeric_neg_stub(e);
}

static bool emit_sqrt_stub_entry(JE *e, uint8_t op) {
  (void)op;
  return emit_numeric_sqrt_stub(e);
}

static void *jit_get_numeric_stub(VM *vm, uint8_t op) {
  if (op < OP_ADD || op > OP_GE) {
    return NULL;
  }
  uint32_t idx = (uint32_t)(op - OP_ADD);
  if (!vm->numeric_stubs[idx] && vm->cfg.jit_cache_socket &&
      !vm->jit_stub_pack_attempted) {
    jit_ensure_stub_pack(vm);
  }
  if (!vm->numeric_stubs[idx]) {
    vm->numeric_stubs[idx] = jit_build_stub(vm, emit_numeric_binop_stub, op);
  }
  return vm->numeric_stubs[idx];
}

static void *jit_get_numeric_neg_stub(VM *vm) {
  if (!vm->numeric_neg_stub && vm->cfg.jit_cache_socket &&
      !vm->jit_stub_pack_attempted) {
    jit_ensure_stub_pack(vm);
  }
  if (!vm->numeric_neg_stub) {
    vm->numeric_neg_stub = jit_build_stub(vm, emit_neg_stub_entry, 0);
  }
  return vm->numeric_neg_stub;
}

static void *jit_get_numeric_sqrt_stub(VM *vm) {
  if (!vm->numeric_sqrt_stub && vm->cfg.jit_cache_socket &&
      !vm->jit_stub_pack_attempted) {
    jit_ensure_stub_pack(vm);
  }
  if (!vm->numeric_sqrt_stub) {
    vm->numeric_sqrt_stub = jit_build_stub(vm, emit_sqrt_stub_entry, 0);
  }
  return vm->numeric_sqrt_stub;
}

/*
 * Inline GETIDX fast path for HJ_ARRAY and U8 typed arrays.
 * Every slow/error case branches to an out-of-line cold block after the
 * function epilogue; success falls straight through.
 */
static int raw_elem_shift(uint32_t ek);

static void emit_raw_hoisted_getidx(JE *e, VLoc dst, VLoc arr, VLoc idx,
                                    int32_t resume_bc) {
  uint32_t cold = cold_add(e, COLD_GETIDX, resume_bc);
  if (e->oom) {
    return;
  }
  JColdBlock *cb = &e->colds[cold];
  cb->a = arr.slot;
  cb->b = idx.slot;
  cb->c = dst.slot;
  cb->la = vloc_code(arr);
  cb->lb = vloc_code(idx);
  cb->ld = vloc_code(dst);
  if (!e->fast_native) {
    emit_cold_cbz(e, cold, 24);
  }
  emit_vload(e, 0, idx);
  emit(e, enc_lsr_w(1, 0, 29));
  emit_cold_cbnz(e, cold, 1);
  emit(e, enc_lsl_w(0, 0, 3));
  emit(e, enc_asr_w(0, 0, 3));
  emit(e, enc_cmp_w_imm(0, 0));
  emit_cold_bcc(e, cold, CC_LT);
  uint8_t kind = e->hoist_kind;
  uint32_t ek = kind & 0x0Fu;
  bool slice = (kind & 0xF0u) == TJ_FB_RAW_SLICE_BASE;
  if (slice) {
    emit(e, enc_cmp_w_reg(0, 23));
    emit_cold_bcc(e, cold, CC_CS);
  }
  int shift = raw_elem_shift(ek);
  emit(e, enc_add_x_reg(1, 22, 0, shift));
  if (ek == NUM_INT29) {
    emit(e, enc_ldr_w(2, 1, 0));
    emit(e, enc_lsl_w(2, 2, 3));
    emit(e, enc_lsr_w(2, 2, 3));
    emit_vstore(e, 2, dst);
    return;
  }
  if (ek == NUM_U8) {
    emit(e, enc_ldrb_w(2, 1, 0));
    emit_mov_w_imm(e, 3, 0x70000000u);
    emit(e, enc_orr_w(2, 3, 2));
    emit_vstore(e, 2, dst);
    return;
  }
  if (ek == NUM_I8) {
    emit(e, enc_ldrb_w(2, 1, 0));
    emit(e, enc_sbfm_w(2, 2, 0, 7));
    emit(e, enc_lsl_w(2, 2, 5));
    emit(e, enc_lsr_w(2, 2, 5));
    emit_mov_w_imm(e, 3, 0x60000000u);
    emit(e, enc_orr_w(2, 3, 2));
    emit_vstore(e, 2, dst);
    return;
  }
  if (ek == NUM_U16) {
    emit(e, enc_ldrh_w(2, 1, 0));
    emit_mov_w_imm(e, 3, 0x78000000u);
    emit(e, enc_orr_w(2, 3, 2));
    emit_vstore(e, 2, dst);
    return;
  }
  if (ek == NUM_I16) {
    emit(e, enc_ldrh_w(2, 1, 0));
    emit(e, enc_sbfm_w(2, 2, 0, 15));
    emit(e, enc_lsl_w(2, 2, 5));
    emit(e, enc_lsr_w(2, 2, 5));
    emit_mov_w_imm(e, 3, 0x68000000u);
    emit(e, enc_orr_w(2, 3, 2));
    emit_vstore(e, 2, dst);
    return;
  }
  /* i32/u32/f32: inline 2-cell allocation with cold fallback. */
  uint32_t hkind = ek == NUM_I32 ? HJ_I32
                   : ek == NUM_U32 ? HJ_U32
                                   : HJ_F32;
  emit(e, enc_ldr_w(2, 1, 0));
  emit(e, enc_ldr_w(3, 19, (int)offsetof(VM, small_free2)));
  emit(e, enc_cmn_w_imm(3, 1));
  uint32_t bump = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_ldr_x(4, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(5, 4, 3, 2));
  emit(e, enc_ldr_w(6, 5, 4));
  emit(e, enc_str_w(6, 19, (int)offsetof(VM, small_free2)));
  emit_mov_w_imm(e, 6, hkind << HJ_KIND_SHIFT);
  emit(e, enc_str_w(6, 5, 0));
  emit(e, enc_str_w(2, 5, 4));
  emit(e, enc_ldr_w(6, 19, (int)offsetof(VM, heap_allocs)));
  emit(e, enc_add_w_imm(6, 6, 1));
  emit(e, enc_str_w(6, 19, (int)offsetof(VM, heap_allocs)));
  emit_mov_w_imm(e, 6, TJ_TAG_HEAP << TJ_TAG_SHIFT);
  emit(e, enc_orr_w(3, 3, 6));
  emit_vstore(e, 3, dst);
  uint32_t done_br = e->len;
  emit(e, enc_b());
  fixup_local(e, bump, e->len, FIX_BCC);
  emit(e, enc_ldr_w(3, 19, (int)offsetof(VM, heap_used)));
  emit(e, enc_add_w_imm(4, 3, 2));
  emit(e, enc_ldr_w(5, 19, (int)offsetof(VM, gc_young_limit)));
  emit(e, enc_cmp_w_reg(4, 5));
  emit_cold_bcc(e, cold, CC_HI);
  emit(e, enc_ldr_x(5, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(6, 5, 3, 2));
  emit_mov_w_imm(e, 7, hkind << HJ_KIND_SHIFT);
  emit(e, enc_str_w(7, 6, 0));
  emit(e, enc_str_w(2, 6, 4));
  emit(e, enc_str_w(4, 19, (int)offsetof(VM, heap_used)));
  emit(e, enc_ldr_w(7, 19, (int)offsetof(VM, heap_allocs)));
  emit(e, enc_add_w_imm(7, 7, 1));
  emit(e, enc_str_w(7, 19, (int)offsetof(VM, heap_allocs)));
  emit(e, enc_ldr_w(7, 19, (int)offsetof(VM, heap_peak_used)));
  emit(e, enc_cmp_w_reg(4, 7));
  emit(e, enc_csel_w(7, 4, 7, CC_HI));
  emit(e, enc_str_w(7, 19, (int)offsetof(VM, heap_peak_used)));
  emit_mov_w_imm(e, 7, TJ_TAG_HEAP << TJ_TAG_SHIFT);
  emit(e, enc_orr_w(3, 3, 7));
  emit_vstore(e, 3, dst);
  fixup_local(e, done_br, e->len, FIX_B);
}

static void emit_raw_hoisted_setidx(JE *e, VLoc arr, VLoc idx, VLoc val,
                                    int32_t resume_bc) {
  uint32_t cold = cold_add(e, COLD_SETIDX, resume_bc);
  if (e->oom) {
    return;
  }
  JColdBlock *cb = &e->colds[cold];
  cb->a = arr.slot;
  cb->b = idx.slot;
  cb->c = val.slot;
  cb->la = vloc_code(arr);
  cb->lb = vloc_code(idx);
  cb->lc = vloc_code(val);
  if (!e->fast_native) {
    emit_cold_cbz(e, cold, 24);
  }
  emit_vload(e, 0, idx);
  emit(e, enc_lsr_w(1, 0, 29));
  emit_cold_cbnz(e, cold, 1);
  emit(e, enc_lsl_w(0, 0, 3));
  emit(e, enc_asr_w(0, 0, 3));
  emit(e, enc_cmp_w_imm(0, 0));
  emit_cold_bcc(e, cold, CC_LT);
  uint8_t kind = e->hoist_kind;
  uint32_t ek = kind & 0x0Fu;
  bool slice = (kind & 0xF0u) == TJ_FB_RAW_SLICE_BASE;
  if (slice) {
    emit(e, enc_cmp_w_reg(0, 23));
    emit_cold_bcc(e, cold, CC_CS);
  }
  emit_vload(e, 6, val);
  int shift = raw_elem_shift(ek);
  emit(e, enc_add_x_reg(4, 22, 0, shift));
  if (ek == NUM_INT29) {
    emit(e, enc_lsr_w(8, 6, 29));
    emit_cold_cbnz(e, cold, 8);
    emit(e, enc_lsl_w(8, 6, 3));
    emit(e, enc_asr_w(8, 8, 3));
    emit(e, enc_str_w(8, 4, 0));
    return;
  }
  if (ek == NUM_I8 || ek == NUM_I16 || ek == NUM_U8 || ek == NUM_U16) {
    uint32_t sub = ek == NUM_I8 ? TJ_SMALL_I8
                   : ek == NUM_I16 ? TJ_SMALL_I16
                   : ek == NUM_U8 ? TJ_SMALL_U8
                                  : TJ_SMALL_U16;
    emit(e, enc_lsr_w(8, 6, 27));
    emit(e, enc_cmp_w_imm(8, 12u + sub));
    emit_cold_bcc(e, cold, CC_NE);
    if (ek == NUM_U8 || ek == NUM_I8) {
      emit(e, enc_strb_w(6, 4, 0));
    } else {
      emit(e, enc_strh_w(6, 4, 0));
    }
    return;
  }
  uint32_t hkind = ek == NUM_I32 ? HJ_I32
                   : ek == NUM_U32 ? HJ_U32
                                   : HJ_F32;
  emit(e, enc_lsr_w(8, 6, 29));
  emit(e, enc_cmp_w_imm(8, 0));
  uint32_t int_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(8, 2));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_lsl_w(8, 6, 3));
  emit(e, enc_lsr_w(8, 8, 3));
  emit(e, enc_ldr_x(5, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(5, 5, 8, 2));
  emit(e, enc_ldr_w(8, 5, 0));
  emit(e, enc_lsr_w(8, 8, 27));
  emit(e, enc_cmp_w_imm(8, hkind));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_ldr_w(8, 5, 4));
  emit(e, enc_str_w(8, 4, 0));
  uint32_t done_br = e->len;
  emit(e, enc_b());
  fixup_local(e, int_br, e->len, FIX_BCC);
  if (hkind == HJ_F32) {
    emit_cold_b(e, cold);
  } else {
    emit(e, enc_lsl_w(8, 6, 3));
    emit(e, enc_asr_w(8, 8, 3));
    if (hkind == HJ_U32) {
      emit(e, enc_cmp_w_imm(8, 0));
      emit_cold_bcc(e, cold, CC_LT);
    }
    emit(e, enc_str_w(8, 4, 0));
  }
  fixup_local(e, done_br, e->len, FIX_B);
}

/* Element address is in x4; load/decode the element into dst VLoc. */
static void emit_raw_get_at(JE *e, uint32_t cold, uint32_t ek, VLoc dst) {
  if (ek == NUM_INT29) {
    emit(e, enc_ldr_w(2, 4, 0));
    emit(e, enc_lsl_w(2, 2, 3));
    emit(e, enc_lsr_w(2, 2, 3));
    emit_vstore(e, 2, dst);
    return;
  }
  if (ek == NUM_U8) {
    emit(e, enc_ldrb_w(2, 4, 0));
    emit_mov_w_imm(e, 3, 0x70000000u);
    emit(e, enc_orr_w(2, 3, 2));
    emit_vstore(e, 2, dst);
    return;
  }
  if (ek == NUM_I8) {
    emit(e, enc_ldrb_w(2, 4, 0));
    emit(e, enc_sbfm_w(2, 2, 0, 7));
    emit(e, enc_lsl_w(2, 2, 5));
    emit(e, enc_lsr_w(2, 2, 5));
    emit_mov_w_imm(e, 3, 0x60000000u);
    emit(e, enc_orr_w(2, 3, 2));
    emit_vstore(e, 2, dst);
    return;
  }
  if (ek == NUM_U16) {
    emit(e, enc_ldrh_w(2, 4, 0));
    emit_mov_w_imm(e, 3, 0x78000000u);
    emit(e, enc_orr_w(2, 3, 2));
    emit_vstore(e, 2, dst);
    return;
  }
  if (ek == NUM_I16) {
    emit(e, enc_ldrh_w(2, 4, 0));
    emit(e, enc_sbfm_w(2, 2, 0, 15));
    emit(e, enc_lsl_w(2, 2, 5));
    emit(e, enc_lsr_w(2, 2, 5));
    emit_mov_w_imm(e, 3, 0x68000000u);
    emit(e, enc_orr_w(2, 3, 2));
    emit_vstore(e, 2, dst);
    return;
  }
  uint32_t hkind = ek == NUM_I32 ? HJ_I32
                   : ek == NUM_U32 ? HJ_U32
                                   : HJ_F32;
  emit(e, enc_ldr_w(2, 4, 0));
  emit(e, enc_ldr_w(0, 19, (int)offsetof(VM, small_free2)));
  emit(e, enc_cmn_w_imm(0, 1));
  uint32_t bump = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_ldr_x(1, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(5, 1, 0, 2));
  emit(e, enc_ldr_w(3, 5, 4));
  emit(e, enc_str_w(3, 19, (int)offsetof(VM, small_free2)));
  emit_mov_w_imm(e, 3, hkind << HJ_KIND_SHIFT);
  emit(e, enc_str_w(3, 5, 0));
  emit(e, enc_str_w(2, 5, 4));
  emit(e, enc_ldr_w(3, 19, (int)offsetof(VM, heap_allocs)));
  emit(e, enc_add_w_imm(3, 3, 1));
  emit(e, enc_str_w(3, 19, (int)offsetof(VM, heap_allocs)));
  emit_mov_w_imm(e, 3, TJ_TAG_HEAP << TJ_TAG_SHIFT);
  emit(e, enc_orr_w(0, 0, 3));
  emit_vstore(e, 0, dst);
  uint32_t done_br = e->len;
  emit(e, enc_b());
  fixup_local(e, bump, e->len, FIX_BCC);
  emit(e, enc_ldr_w(0, 19, (int)offsetof(VM, heap_used)));
  emit(e, enc_add_w_imm(1, 0, 2));
  emit(e, enc_ldr_w(3, 19, (int)offsetof(VM, gc_young_limit)));
  emit(e, enc_cmp_w_reg(1, 3));
  emit_cold_bcc(e, cold, CC_HI);
  emit(e, enc_ldr_x(5, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(6, 5, 0, 2));
  emit_mov_w_imm(e, 3, hkind << HJ_KIND_SHIFT);
  emit(e, enc_str_w(3, 6, 0));
  emit(e, enc_str_w(2, 6, 4));
  emit(e, enc_str_w(1, 19, (int)offsetof(VM, heap_used)));
  emit(e, enc_ldr_w(3, 19, (int)offsetof(VM, heap_allocs)));
  emit(e, enc_add_w_imm(3, 3, 1));
  emit(e, enc_str_w(3, 19, (int)offsetof(VM, heap_allocs)));
  emit(e, enc_ldr_w(3, 19, (int)offsetof(VM, heap_peak_used)));
  emit(e, enc_cmp_w_reg(1, 3));
  emit(e, enc_csel_w(3, 1, 3, CC_HI));
  emit(e, enc_str_w(3, 19, (int)offsetof(VM, heap_peak_used)));
  emit_mov_w_imm(e, 3, TJ_TAG_HEAP << TJ_TAG_SHIFT);
  emit(e, enc_orr_w(0, 0, 3));
  emit_vstore(e, 0, dst);
  fixup_local(e, done_br, e->len, FIX_B);
}

/* Element address is in x4; store val VLoc with matching-kind guards. */
static void emit_raw_set_at(JE *e, uint32_t cold, uint32_t ek, VLoc val) {
  emit_vload(e, 6, val);
  if (ek == NUM_INT29) {
    emit(e, enc_lsr_w(8, 6, 29));
    emit_cold_cbnz(e, cold, 8);
    emit(e, enc_lsl_w(8, 6, 3));
    emit(e, enc_asr_w(8, 8, 3));
    emit(e, enc_str_w(8, 4, 0));
    return;
  }
  if (ek == NUM_I8 || ek == NUM_I16 || ek == NUM_U8 || ek == NUM_U16) {
    uint32_t sub = ek == NUM_I8 ? TJ_SMALL_I8
                   : ek == NUM_I16 ? TJ_SMALL_I16
                   : ek == NUM_U8 ? TJ_SMALL_U8
                                  : TJ_SMALL_U16;
    emit(e, enc_lsr_w(8, 6, 27));
    emit(e, enc_cmp_w_imm(8, 12u + sub));
    emit_cold_bcc(e, cold, CC_NE);
    if (ek == NUM_U8 || ek == NUM_I8) {
      emit(e, enc_strb_w(6, 4, 0));
    } else {
      emit(e, enc_strh_w(6, 4, 0));
    }
    return;
  }
  uint32_t hkind = ek == NUM_I32 ? HJ_I32
                   : ek == NUM_U32 ? HJ_U32
                                   : HJ_F32;
  emit(e, enc_lsr_w(8, 6, 29));
  emit(e, enc_cmp_w_imm(8, 0));
  uint32_t int_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(8, 2));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_lsl_w(8, 6, 3));
  emit(e, enc_lsr_w(8, 8, 3));
  emit(e, enc_ldr_x(5, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(5, 5, 8, 2));
  emit(e, enc_ldr_w(8, 5, 0));
  emit(e, enc_lsr_w(8, 8, 27));
  emit(e, enc_cmp_w_imm(8, hkind));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_ldr_w(8, 5, 4));
  emit(e, enc_str_w(8, 4, 0));
  uint32_t done_br = e->len;
  emit(e, enc_b());
  fixup_local(e, int_br, e->len, FIX_BCC);
  if (hkind == HJ_F32) {
    emit_cold_b(e, cold);
  } else {
    emit(e, enc_lsl_w(8, 6, 3));
    emit(e, enc_asr_w(8, 8, 3));
    if (hkind == HJ_U32) {
      emit(e, enc_cmp_w_imm(8, 0));
      emit_cold_bcc(e, cold, CC_LT);
    }
    emit(e, enc_str_w(8, 4, 0));
  }
  fixup_local(e, done_br, e->len, FIX_B);
}

static void __attribute__((unused))
emit_raw_fused_getidx(JE *e, uint8_t op, VLoc base, VLoc off, VLoc idx,
                      VLoc dst, int32_t resume_bc) {
  uint32_t cold = cold_add(e, COLD_RAW_FUSED_GET, resume_bc);
  if (e->oom) {
    return;
  }
  JColdBlock *cb = &e->colds[cold];
  cb->a = base.slot;
  cb->b = off.slot;
  cb->c = idx.slot;
  cb->d = dst.slot;
  cb->la = vloc_code(base);
  cb->lb = vloc_code(off);
  cb->lc = vloc_code(idx);
  cb->ld = vloc_code(dst);
  cb->imm = op;

  emit_vload(e, 0, base);
  emit(e, enc_lsr_w(1, 0, 29));
  emit(e, enc_cmp_w_imm(1, TJ_TAG_HEAP));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_lsl_w(1, 0, 3));
  emit(e, enc_lsr_w(1, 1, 3));
  emit(e, enc_ldr_x(3, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(3, 3, 1, 2));
  emit(e, enc_ldr_w(4, 3, 0));
  emit(e, enc_lsr_w(5, 4, 27));
  emit(e, enc_cmp_w_imm(5, HJ_TYPED_ARRAY));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_ldr_w(5, 3, 4));
  emit(e, enc_cmp_w_imm(5, HJ_RAW_PTR_MARK));
  emit_cold_bcc(e, cold, CC_CC);
  emit(e, enc_sub_w_imm(6, 5, HJ_RAW_PTR_MARK));
  emit(e, enc_cmp_w_imm(6, HJ_RAW_SLICE_MARK + NUM_F64 - HJ_RAW_PTR_MARK));
  emit_cold_bcc(e, cold, CC_HI);
  emit(e, enc_lsr_w(6, 5, 8));
  emit(e, enc_sub_w_imm(6, 6, 2));
  emit(e, enc_cmp_w_imm(6, 1));
  emit_cold_bcc(e, cold, CC_HI);
  emit(e, enc_lsl_w(7, 5, 28));
  emit(e, enc_lsr_w(7, 7, 28));
  emit(e, enc_ldr_w(4, 3, 8));
  emit(e, enc_ldr_w(5, 3, 12));
  emit(e, enc_lsl_x(5, 5, 32));
  emit(e, enc_orr_x(4, 4, 5));
  emit(e, enc_cmp_x_imm(4, 0));
  emit_cold_bcc(e, cold, CC_EQ);

  emit_vload(e, 1, off);
  emit(e, enc_lsr_w(2, 1, 29));
  emit_cold_cbnz(e, cold, 2);
  emit(e, enc_lsl_w(2, 1, 3));
  emit(e, enc_asr_w(2, 2, 3));
  emit(e, enc_cmp_w_imm(2, 0));
  emit_cold_bcc(e, cold, CC_LT);
  emit_vload(e, 0, idx);
  emit(e, enc_lsr_w(1, 0, 29));
  emit_cold_cbnz(e, cold, 1);
  emit(e, enc_lsl_w(1, 0, 3));
  emit(e, enc_asr_w(1, 1, 3));
  emit(e, enc_cmp_w_imm(1, 0));
  emit_cold_bcc(e, cold, CC_LT);
  emit(e, enc_add_w_reg(0, 1, 2));
  emit(e, enc_cmp_w_imm(6, 0));
  uint32_t nob = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_ldr_w(5, 3, 0));
  emit(e, enc_lsl_w(5, 5, 5));
  emit(e, enc_lsr_w(5, 5, 5));
  emit(e, enc_cmp_w_reg(0, 5));
  emit_cold_bcc(e, cold, CC_CS);
  fixup_local(e, nob, e->len, FIX_BCC);

  emit(e, enc_cmp_w_imm(7, NUM_INT29));
  uint32_t b0 = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_I8));
  uint32_t b1 = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_I16));
  uint32_t b2 = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_U8));
  uint32_t b3 = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_U16));
  uint32_t b4 = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_I32));
  uint32_t b5 = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_U32));
  uint32_t b6 = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_F32));
  uint32_t b7 = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit_cold_b(e, cold);
  uint32_t done_brs[8];
  const uint8_t eks[8] = {NUM_INT29, NUM_I8, NUM_I16, NUM_U8,
                          NUM_U16,   NUM_I32, NUM_U32, NUM_F32};
  uint32_t brs[8] = {b0, b1, b2, b3, b4, b5, b6, b7};
  for (uint32_t i = 0; i < 8u; i++) {
    fixup_local(e, brs[i], e->len, FIX_BCC);
    int sh = raw_elem_shift(eks[i]);
    if (sh) {
      emit(e, enc_lsl_x(0, 0, (uint32_t)sh));
    }
    emit(e, enc_adds_x_reg(4, 4, 0));
    emit_cold_bcc(e, cold, CC_CS);
    emit_raw_get_at(e, cold, eks[i], dst);
    done_brs[i] = e->len;
    emit(e, enc_b());
  }
  uint32_t done = e->len;
  for (uint32_t i = 0; i < 8u; i++) {
    fixup_local(e, done_brs[i], done, FIX_B);
  }
}

static void __attribute__((unused))
emit_raw_fused_setidx(JE *e, uint8_t op, VLoc base, VLoc off, VLoc idx,
                      VLoc val, int32_t resume_bc) {
  uint32_t cold = cold_add(e, COLD_RAW_FUSED_SET, resume_bc);
  if (e->oom) {
    return;
  }
  JColdBlock *cb = &e->colds[cold];
  cb->a = base.slot;
  cb->b = off.slot;
  cb->c = idx.slot;
  cb->d = val.slot;
  cb->la = vloc_code(base);
  cb->lb = vloc_code(off);
  cb->lc = vloc_code(idx);
  cb->ld = vloc_code(val);
  cb->imm = op;

  emit_vload(e, 0, base);
  emit(e, enc_lsr_w(1, 0, 29));
  emit(e, enc_cmp_w_imm(1, TJ_TAG_HEAP));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_lsl_w(1, 0, 3));
  emit(e, enc_lsr_w(1, 1, 3));
  emit(e, enc_ldr_x(3, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(3, 3, 1, 2));
  emit(e, enc_ldr_w(4, 3, 0));
  emit(e, enc_lsr_w(5, 4, 27));
  emit(e, enc_cmp_w_imm(5, HJ_TYPED_ARRAY));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_ldr_w(5, 3, 4));
  emit(e, enc_cmp_w_imm(5, HJ_RAW_PTR_MARK));
  emit_cold_bcc(e, cold, CC_CC);
  emit(e, enc_sub_w_imm(6, 5, HJ_RAW_PTR_MARK));
  emit(e, enc_cmp_w_imm(6, HJ_RAW_SLICE_MARK + NUM_F64 - HJ_RAW_PTR_MARK));
  emit_cold_bcc(e, cold, CC_HI);
  emit(e, enc_lsr_w(6, 5, 8));
  emit(e, enc_sub_w_imm(6, 6, 2));
  emit(e, enc_cmp_w_imm(6, 1));
  emit_cold_bcc(e, cold, CC_HI);
  emit(e, enc_lsl_w(7, 5, 28));
  emit(e, enc_lsr_w(7, 7, 28));
  emit(e, enc_ldr_w(4, 3, 8));
  emit(e, enc_ldr_w(5, 3, 12));
  emit(e, enc_lsl_x(5, 5, 32));
  emit(e, enc_orr_x(4, 4, 5));
  emit(e, enc_cmp_x_imm(4, 0));
  emit_cold_bcc(e, cold, CC_EQ);

  emit_vload(e, 1, off);
  emit(e, enc_lsr_w(2, 1, 29));
  emit_cold_cbnz(e, cold, 2);
  emit(e, enc_lsl_w(2, 1, 3));
  emit(e, enc_asr_w(2, 2, 3));
  emit(e, enc_cmp_w_imm(2, 0));
  emit_cold_bcc(e, cold, CC_LT);
  emit_vload(e, 0, idx);
  emit(e, enc_lsr_w(1, 0, 29));
  emit_cold_cbnz(e, cold, 1);
  emit(e, enc_lsl_w(1, 0, 3));
  emit(e, enc_asr_w(1, 1, 3));
  emit(e, enc_cmp_w_imm(1, 0));
  emit_cold_bcc(e, cold, CC_LT);
  emit(e, enc_add_w_reg(0, 1, 2));
  emit(e, enc_cmp_w_imm(6, 0));
  uint32_t nob = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_ldr_w(5, 3, 0));
  emit(e, enc_lsl_w(5, 5, 5));
  emit(e, enc_lsr_w(5, 5, 5));
  emit(e, enc_cmp_w_reg(0, 5));
  emit_cold_bcc(e, cold, CC_CS);
  fixup_local(e, nob, e->len, FIX_BCC);

  emit(e, enc_cmp_w_imm(7, NUM_INT29));
  uint32_t b0 = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_I8));
  uint32_t b1 = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_I16));
  uint32_t b2 = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_U8));
  uint32_t b3 = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_U16));
  uint32_t b4 = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_I32));
  uint32_t b5 = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_U32));
  uint32_t b6 = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_F32));
  uint32_t b7 = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit_cold_b(e, cold);
  uint32_t done_brs[8];
  const uint8_t eks[8] = {NUM_INT29, NUM_I8, NUM_I16, NUM_U8,
                          NUM_U16,   NUM_I32, NUM_U32, NUM_F32};
  uint32_t brs[8] = {b0, b1, b2, b3, b4, b5, b6, b7};
  for (uint32_t i = 0; i < 8u; i++) {
    fixup_local(e, brs[i], e->len, FIX_BCC);
    int sh = raw_elem_shift(eks[i]);
    if (sh) {
      emit(e, enc_lsl_x(0, 0, (uint32_t)sh));
    }
    emit(e, enc_adds_x_reg(4, 4, 0));
    emit_cold_bcc(e, cold, CC_CS);
    emit_raw_set_at(e, cold, eks[i], val);
    done_brs[i] = e->len;
    emit(e, enc_b());
  }
  uint32_t done = e->len;
  for (uint32_t i = 0; i < 8u; i++) {
    fixup_local(e, done_brs[i], done, FIX_B);
  }
}

static RawFuseSite *fuse_find_add(JE *e, uint32_t pc) {
  for (uint32_t i = 0; i < e->nfuse; i++) {
    if (e->fuse_sites[i].add_pc == pc) {
      return &e->fuse_sites[i];
    }
  }
  return NULL;
}

static RawFuseSite *fuse_find_access(JE *e, uint32_t pc) {
  for (uint32_t i = 0; i < e->nfuse; i++) {
    if (e->fuse_sites[i].access_pc == pc) {
      return &e->fuse_sites[i];
    }
  }
  return NULL;
}

/*
 * Capture a raw_ptr + non-negative-int temporary into the per-function
 * native scratch area instead of materializing a raw_ptr wrapper.  If any
 * guard fails, the cold BINOP helper executes the original ADD and writes
 * the temporary slot normally; the validity word stays 0 so the eventual
 * GETIDX/SETIDX uses the ordinary cold helper.
 */
static void emit_raw_fused_capture(JE *e, const RawFuseSite *fs,
                                   VLoc base, VLoc off, uint32_t tmp_slot,
                                   int32_t resume_bc) {
  (void)fs;
  uint32_t cold = cold_add(e, COLD_BINOP_HELPER, resume_bc);
  if (e->oom) {
    return;
  }
  JColdBlock *cb = &e->colds[cold];
  cb->a = base.slot;
  cb->b = off.slot;
  cb->c = (uint8_t)tmp_slot;
  cb->la = vloc_code(base);
  cb->lb = vloc_code(off);
  cb->ld = 0;
  cb->imm = OP_ADD;

  emit_mov_w_imm(e, 4, 0);
  emit(e, enc_str_w(4, 31, (int)e->fuse_off + 16));
  emit_vload(e, 0, base);
  emit(e, enc_lsr_w(1, 0, 29));
  emit(e, enc_cmp_w_imm(1, TJ_TAG_HEAP));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_lsl_w(1, 0, 3));
  emit(e, enc_lsr_w(1, 1, 3));
  emit(e, enc_ldr_x(3, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(3, 3, 1, 2));
  emit(e, enc_ldr_w(4, 3, 0));
  emit(e, enc_lsr_w(5, 4, 27));
  emit(e, enc_cmp_w_imm(5, HJ_TYPED_ARRAY));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_ldr_w(6, 3, 4));
  emit(e, enc_cmp_w_imm(6, HJ_RAW_PTR_MARK));
  emit_cold_bcc(e, cold, CC_CC);
  emit(e, enc_sub_w_imm(6, 6, HJ_RAW_PTR_MARK));
  emit(e, enc_cmp_w_imm(6, NUM_F64));
  emit_cold_bcc(e, cold, CC_HI);
  emit(e, enc_ldr_w(4, 3, 8));
  emit(e, enc_ldr_w(5, 3, 12));
  emit(e, enc_lsl_x(5, 5, 32));
  emit(e, enc_orr_x(4, 4, 5));
  emit(e, enc_cmp_x_imm(4, 0));
  emit_cold_bcc(e, cold, CC_EQ);
  emit_vload(e, 1, off);
  emit(e, enc_lsr_w(2, 1, 29));
  emit_cold_cbnz(e, cold, 2);
  emit(e, enc_lsl_w(2, 1, 3));
  emit(e, enc_asr_w(2, 2, 3));
  emit(e, enc_cmp_w_imm(2, 0));
  emit_cold_bcc(e, cold, CC_LT);
  emit(e, enc_str_x(4, 31, (int)e->fuse_off));
  emit(e, enc_str_w(2, 31, (int)e->fuse_off + 8));
  emit(e, enc_str_w(6, 31, (int)e->fuse_off + 12));
  emit_mov_w_imm(e, 4, 1);
  emit(e, enc_str_w(4, 31, (int)e->fuse_off + 16));
}

static void emit_raw_fused_access(JE *e, const RawFuseSite *fs,
                                  uint32_t tmp_slot, VLoc idx, VLoc valdst,
                                  int32_t resume_bc) {
  uint32_t cold_norm =
      cold_add(e, fs->is_set ? COLD_SETIDX : COLD_GETIDX, resume_bc);
  if (e->oom) {
    return;
  }
  JColdBlock *cn = &e->colds[cold_norm];
  cn->a = (uint8_t)tmp_slot;
  cn->b = idx.slot;
  cn->c = valdst.slot;
  cn->la = 0; /* temporary slot */
  cn->lb = vloc_code(idx);
  if (fs->is_set) {
    cn->lc = vloc_code(valdst);
  } else {
    cn->ld = vloc_code(valdst);
  }

  uint32_t cold_scratch =
      cold_add(e, fs->is_set ? COLD_RAW_FUSED_SET : COLD_RAW_FUSED_GET,
               resume_bc);
  if (e->oom) {
    return;
  }
  JColdBlock *cs = &e->colds[cold_scratch];
  cs->b = idx.slot;
  cs->c = valdst.slot;
  cs->lb = vloc_code(idx);
  cs->lc = vloc_code(valdst);
  cs->imm = fs->ek;

  emit(e, enc_ldr_w(0, 31, (int)e->fuse_off + 16));
  emit_cold_cbz(e, cold_norm, 0);
  emit(e, enc_ldr_w(2, 31, (int)e->fuse_off + 8));
  emit_vload(e, 0, idx);
  emit(e, enc_lsr_w(1, 0, 29));
  emit_cold_cbnz(e, cold_scratch, 1);
  emit(e, enc_lsl_w(1, 0, 3));
  emit(e, enc_asr_w(1, 1, 3));
  emit(e, enc_cmp_w_imm(1, 0));
  emit_cold_bcc(e, cold_scratch, CC_LT);
  emit(e, enc_add_w_reg(0, 1, 2));
  emit(e, enc_ldr_x(4, 31, (int)e->fuse_off));
  emit(e, enc_ldr_w(7, 31, (int)e->fuse_off + 12));
  const uint8_t eks[8] = {NUM_INT29, NUM_I8, NUM_I16, NUM_U8,
                          NUM_U16,   NUM_I32, NUM_U32, NUM_F32};
  uint32_t brs[8];
  for (int i = 0; i < 8; i++) {
    emit(e, enc_cmp_w_imm(7, eks[i]));
    brs[i] = e->len;
    emit(e, enc_b_cond(CC_EQ));
  }
  emit_cold_b(e, cold_scratch);
  uint32_t done_brs[8];
  for (int i = 0; i < 8; i++) {
    fixup_local(e, brs[i], e->len, FIX_BCC);
    int sh = raw_elem_shift(eks[i]);
    if (sh) {
      emit(e, enc_lsl_x(0, 0, (uint32_t)sh));
    }
    emit(e, enc_adds_x_reg(4, 4, 0));
    emit_cold_bcc(e, cold_scratch, CC_CS);
    if (fs->is_set) {
      emit_raw_set_at(e, cold_scratch, eks[i], valdst);
    } else {
      emit_raw_get_at(e, cold_scratch, eks[i], valdst);
    }
    done_brs[i] = e->len;
    emit(e, enc_b());
  }
  uint32_t done_idx = e->len;
  for (int i = 0; i < 8; i++) {
    fixup_local(e, done_brs[i], done_idx, FIX_B);
  }
}

static void emit_getidx_fast(JE *e, VLoc dst, VLoc arr, VLoc idx,
                             int32_t resume_bc) {
  if (e->hoist_valid && e->hoist_sites && resume_bc >= 4 &&
      e->hoist_sites[resume_bc - 4]) {
    emit_raw_hoisted_getidx(e, dst, arr, idx, resume_bc);
    return;
  }
  uint32_t cold = cold_add(e, COLD_GETIDX, resume_bc);
  if (e->oom) return;
  JColdBlock *cb = &e->colds[cold];
  cb->a = arr.slot;
  cb->b = idx.slot;
  cb->c = dst.slot;
  cb->la = vloc_code(arr);
  cb->lb = vloc_code(idx);
  cb->ld = vloc_code(dst);

  emit_vload(e, 0, arr);
  emit_vload(e, 1, idx);
  emit(e, enc_lsr_w(2, 0, 29));
  emit(e, enc_cmp_w_imm(2, TJ_TAG_HEAP));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_lsl_w(2, 0, 3));
  emit(e, enc_lsr_w(2, 2, 3));
  emit(e, enc_ldr_x(3, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(3, 3, 2, 2));
  emit(e, enc_ldr_w(4, 3, 0));
  emit(e, enc_lsr_w(5, 4, 27));
  emit(e, enc_cmp_w_imm(5, HJ_TYPED_ARRAY));
  uint32_t typed_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(5, HJ_ARRAY));
  emit_cold_bcc(e, cold, CC_NE);

  /* HJ_ARRAY path */
  emit(e, enc_lsr_w(2, 1, 29));
  emit_cold_cbnz(e, cold, 2);
  emit(e, enc_lsl_w(2, 4, 5));
  emit(e, enc_lsr_w(2, 2, 5));
  emit(e, enc_cmp_w_reg(1, 2));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_add_x_reg(3, 3, 1, 2));
  emit(e, enc_ldr_w(5, 3, 4));
  emit_vstore(e, 5, dst);
  uint32_t done_br = e->len;
  emit(e, enc_b());

  /*
   * HJ_TYPED_ARRAY path:
   *   - regular U8 typed arrays keep their existing inline fast path;
   *   - raw_ptr/raw_slice wrappers reuse the same header kind but store a
   *     raw marker in heap[cell+1] and a 64-bit address in heap[cell+2..3].
   *     Inline the small-int kinds (int/i8/i16/u8/u16) and the 2-cell
   *     numeric kinds (i32/u32/f32, with inline heap-object allocation);
   *     other widths and all error edges fall back to the cold helper.
   */
  uint32_t typed_idx = e->len;
  fixup_local(e, typed_br, typed_idx, FIX_BCC);
  emit(e, enc_ldr_w(6, 3, 4));
  emit(e, enc_cmp_w_imm(6, NUM_U8));
  uint32_t typed_u8_br = e->len;
  emit(e, enc_b_cond(CC_EQ));

  /* Raw marker validation: pointer/slice + inline element kind. */
  emit(e, enc_cmp_w_imm(6, HJ_RAW_PTR_MARK));
  emit_cold_bcc(e, cold, CC_CC);
  emit(e, enc_sub_w_imm(7, 6, HJ_RAW_PTR_MARK));
  emit(e, enc_cmp_w_imm(7,
                        HJ_RAW_SLICE_MARK + NUM_F64 - HJ_RAW_PTR_MARK));
  emit_cold_bcc(e, cold, CC_HI);
  emit(e, enc_lsr_w(8, 6, 8));
  emit(e, enc_sub_w_imm(8, 8, 2));
  emit(e, enc_cmp_w_imm(8, 1));
  emit_cold_bcc(e, cold, CC_HI);
  emit(e, enc_lsl_w(7, 6, 28));
  emit(e, enc_lsr_w(7, 7, 28));

  /* Fast path accepts non-negative tag-0 int indices only. */
  emit(e, enc_lsr_w(2, 1, 29));
  emit_cold_cbnz(e, cold, 2);
  emit(e, enc_lsl_w(2, 1, 3));
  emit(e, enc_asr_w(2, 2, 3));
  emit(e, enc_cmp_w_imm(2, 0));
  emit_cold_bcc(e, cold, CC_LT);

  /* raw_slice bounds check; raw_ptr skips it. */
  emit(e, enc_cmp_w_imm(8, 0));
  uint32_t raw_no_bounds_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_ldr_w(5, 3, 0));
  emit(e, enc_lsl_w(5, 5, 5));
  emit(e, enc_lsr_w(5, 5, 5));
  emit(e, enc_cmp_w_reg(2, 5));
  emit_cold_bcc(e, cold, CC_CS);
  uint32_t raw_bounds_done = e->len;
  fixup_local(e, raw_no_bounds_br, raw_bounds_done, FIX_BCC);

  /* Reconstruct the 64-bit raw address and reject null pointers. */
  emit(e, enc_ldr_w(4, 3, 8));
  emit(e, enc_ldr_w(5, 3, 12));
  emit(e, enc_lsl_x(5, 5, 32));
  emit(e, enc_orr_x(4, 4, 5));
  emit(e, enc_cmp_x_imm(4, 0));
  emit_cold_bcc(e, cold, CC_EQ);

  /* Dispatch on concrete element kind (w7). */
  emit(e, enc_cmp_w_imm(7, NUM_INT29));
  uint32_t raw_int_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_I8));
  uint32_t raw_i8_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_I16));
  uint32_t raw_i16_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_U8));
  uint32_t raw_u8_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_U16));
  uint32_t raw_u16_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_I32));
  uint32_t raw_i32_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_U32));
  uint32_t raw_u32_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(7, NUM_F32));
  uint32_t raw_f32_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit_cold_b(e, cold);

  uint32_t raw_done_brs[12];
  uint32_t raw_ndone = 0;
  uint32_t raw_alloc2_brs[4];
  uint32_t raw_nalloc2 = 0;

  /* NUM_INT29: load 32-bit int, mask to 29-bit tag-0 payload. */
  fixup_local(e, raw_int_br, e->len, FIX_BCC);
  emit(e, enc_lsl_x(2, 2, 2));
  emit(e, enc_adds_x_reg(4, 4, 2));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_ldr_w(5, 4, 0));
  emit(e, enc_lsl_w(5, 5, 3));
  emit(e, enc_lsr_w(5, 5, 3));
  emit_vstore(e, 5, dst);
  raw_done_brs[raw_ndone++] = e->len;
  emit(e, enc_b());

  /* NUM_I8: sign-extend byte, mask 27-bit payload, OR small-int tag. */
  fixup_local(e, raw_i8_br, e->len, FIX_BCC);
  emit(e, enc_adds_x_reg(4, 4, 2));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_ldrb_w(5, 4, 0));
  emit(e, enc_lsl_w(5, 5, 24));
  emit(e, enc_asr_w(5, 5, 24));
  emit(e, enc_lsl_w(5, 5, 5));
  emit(e, enc_lsr_w(5, 5, 5));
  emit_mov_w_imm(e, 6, 0x60000000u);
  emit(e, enc_orr_w(5, 6, 5));
  emit_vstore(e, 5, dst);
  raw_done_brs[raw_ndone++] = e->len;
  emit(e, enc_b());

  /* NUM_I16 */
  fixup_local(e, raw_i16_br, e->len, FIX_BCC);
  emit(e, enc_lsl_x(2, 2, 1));
  emit(e, enc_adds_x_reg(4, 4, 2));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_ldrh_w(5, 4, 0));
  emit(e, enc_lsl_w(5, 5, 16));
  emit(e, enc_asr_w(5, 5, 16));
  emit(e, enc_lsl_w(5, 5, 5));
  emit(e, enc_lsr_w(5, 5, 5));
  emit_mov_w_imm(e, 6, 0x68000000u);
  emit(e, enc_orr_w(5, 6, 5));
  emit_vstore(e, 5, dst);
  raw_done_brs[raw_ndone++] = e->len;
  emit(e, enc_b());

  /* NUM_U8 */
  fixup_local(e, raw_u8_br, e->len, FIX_BCC);
  emit(e, enc_adds_x_reg(4, 4, 2));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_ldrb_w(5, 4, 0));
  emit_mov_w_imm(e, 6, 0x70000000u);
  emit(e, enc_orr_w(5, 6, 5));
  emit_vstore(e, 5, dst);
  raw_done_brs[raw_ndone++] = e->len;
  emit(e, enc_b());

  /* NUM_U16 */
  fixup_local(e, raw_u16_br, e->len, FIX_BCC);
  emit(e, enc_lsl_x(2, 2, 1));
  emit(e, enc_adds_x_reg(4, 4, 2));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_ldrh_w(5, 4, 0));
  emit_mov_w_imm(e, 6, 0x78000000u);
  emit(e, enc_orr_w(5, 6, 5));
  emit_vstore(e, 5, dst);
  raw_done_brs[raw_ndone++] = e->len;
  emit(e, enc_b());

  /* 2-cell numeric kinds: load payload bits, then allocate HJ_I32/U32/F32. */
  fixup_local(e, raw_i32_br, e->len, FIX_BCC);
  emit(e, enc_lsl_x(2, 2, 2));
  emit(e, enc_adds_x_reg(4, 4, 2));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_ldr_w(5, 4, 0));
  emit_mov_w_imm(e, 8, HJ_I32);
  raw_alloc2_brs[raw_nalloc2++] = e->len;
  emit(e, enc_b());

  fixup_local(e, raw_u32_br, e->len, FIX_BCC);
  emit(e, enc_lsl_x(2, 2, 2));
  emit(e, enc_adds_x_reg(4, 4, 2));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_ldr_w(5, 4, 0));
  emit_mov_w_imm(e, 8, HJ_U32);
  raw_alloc2_brs[raw_nalloc2++] = e->len;
  emit(e, enc_b());

  fixup_local(e, raw_f32_br, e->len, FIX_BCC);
  emit(e, enc_lsl_x(2, 2, 2));
  emit(e, enc_adds_x_reg(4, 4, 2));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_ldr_w(5, 4, 0));
  emit_mov_w_imm(e, 8, HJ_F32);
  raw_alloc2_brs[raw_nalloc2++] = e->len;
  emit(e, enc_b());

  /*
   * Shared 2-cell numeric allocator for raw i32/u32/f32 reads:
   * inputs w5 = payload bits, w8 = HJ_I32/HJ_U32/HJ_F32.  Reuses
   * small_free2 or bump-allocates inside the bounded young generation;
   * any other case branches to the cold GETIDX helper before mutating.
   */
  uint32_t raw_alloc2_idx = e->len;
  for (uint32_t i = 0; i < raw_nalloc2; i++) {
    fixup_local(e, raw_alloc2_brs[i], raw_alloc2_idx, FIX_B);
  }
  emit(e, enc_ldr_w(0, 19, (int)offsetof(VM, small_free2)));
  emit(e, enc_cmn_w_imm(0, 1));
  uint32_t raw_alloc2_bump = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_ldr_x(1, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(2, 1, 0, 2));
  emit(e, enc_ldr_w(3, 2, 4));
  emit(e, enc_str_w(3, 19, (int)offsetof(VM, small_free2)));
  emit(e, enc_lsl_w(3, 8, 27));
  emit(e, enc_str_w(3, 2, 0));
  emit(e, enc_str_w(5, 2, 4));
  emit(e, enc_ldr_w(3, 19, (int)offsetof(VM, heap_allocs)));
  emit(e, enc_add_w_imm(3, 3, 1));
  emit(e, enc_str_w(3, 19, (int)offsetof(VM, heap_allocs)));
  emit_mov_w_imm(e, 3, TJ_TAG_HEAP << TJ_TAG_SHIFT);
  emit(e, enc_orr_w(0, 0, 3));
  uint32_t raw_alloc2_done = e->len;
  emit(e, enc_b());

  fixup_local(e, raw_alloc2_bump, e->len, FIX_BCC);
  emit(e, enc_ldr_w(0, 19, (int)offsetof(VM, heap_used)));
  emit(e, enc_add_w_imm(1, 0, 2));
  emit(e, enc_ldr_w(2, 19, (int)offsetof(VM, gc_young_limit)));
  emit(e, enc_cmp_w_reg(1, 2));
  emit_cold_bcc(e, cold, CC_HI);
  emit(e, enc_ldr_x(3, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(2, 3, 0, 2));
  emit(e, enc_lsl_w(3, 8, 27));
  emit(e, enc_str_w(3, 2, 0));
  emit(e, enc_str_w(5, 2, 4));
  emit(e, enc_str_w(1, 19, (int)offsetof(VM, heap_used)));
  emit(e, enc_ldr_w(2, 19, (int)offsetof(VM, heap_allocs)));
  emit(e, enc_add_w_imm(2, 2, 1));
  emit(e, enc_str_w(2, 19, (int)offsetof(VM, heap_allocs)));
  emit(e, enc_ldr_w(2, 19, (int)offsetof(VM, heap_peak_used)));
  emit(e, enc_cmp_w_reg(1, 2));
  emit(e, enc_csel_w(2, 1, 2, CC_HI));
  emit(e, enc_str_w(2, 19, (int)offsetof(VM, heap_peak_used)));
  emit_mov_w_imm(e, 3, TJ_TAG_HEAP << TJ_TAG_SHIFT);
  emit(e, enc_orr_w(0, 0, 3));
  uint32_t raw_alloc2_store = e->len;
  fixup_local(e, raw_alloc2_done, raw_alloc2_store, FIX_B);
  emit_vstore(e, 0, dst);
  raw_done_brs[raw_ndone++] = e->len;
  emit(e, enc_b());

  /* Existing regular typed-array U8 fast path. */
  uint32_t typed_u8_idx = e->len;
  fixup_local(e, typed_u8_br, typed_u8_idx, FIX_BCC);
  emit(e, enc_lsr_w(2, 1, 29));
  emit_cold_cbnz(e, cold, 2);
  emit(e, enc_lsl_w(2, 4, 5));
  emit(e, enc_lsr_w(2, 2, 5));
  emit(e, enc_cmp_w_reg(1, 2));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_add_x_reg(3, 3, 1, 0));
  emit(e, enc_ldrb_w(5, 3, 8));
  emit_mov_w_imm(e, 6, 0x70000000u);
  emit(e, enc_orr_w(5, 6, 5));
  emit_vstore(e, 5, dst);

  uint32_t done_idx = e->len;
  fixup_local(e, done_br, done_idx, FIX_B);
  for (uint32_t i = 0; i < raw_ndone; i++) {
    fixup_local(e, raw_done_brs[i], done_idx, FIX_B);
  }
}

/*
 * Inline SETIDX fast path for HJ_ARRAY and U8 typed arrays.
 */
static void emit_setidx_fast(JE *e, VLoc arr, VLoc idx, VLoc val,
                             int32_t resume_bc) {
  if (e->hoist_valid && e->hoist_sites && resume_bc >= 4 &&
      e->hoist_sites[resume_bc - 4]) {
    emit_raw_hoisted_setidx(e, arr, idx, val, resume_bc);
    return;
  }
  uint32_t cold = cold_add(e, COLD_SETIDX, resume_bc);
  if (e->oom) return;
  JColdBlock *cb = &e->colds[cold];
  cb->a = arr.slot;
  cb->b = idx.slot;
  cb->c = val.slot;
  cb->la = vloc_code(arr);
  cb->lb = vloc_code(idx);
  cb->lc = vloc_code(val);

  emit_vload(e, 0, arr);
  emit_vload(e, 1, idx);
  emit_vload(e, 6, val);
  emit(e, enc_lsr_w(2, 0, 29));
  emit(e, enc_cmp_w_imm(2, TJ_TAG_HEAP));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_lsl_w(2, 0, 3));
  emit(e, enc_lsr_w(2, 2, 3));
  emit(e, enc_ldr_x(3, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(3, 3, 2, 2));
  emit(e, enc_ldr_w(4, 3, 0));
  emit(e, enc_lsr_w(5, 4, 27));
  emit(e, enc_cmp_w_imm(5, HJ_TYPED_ARRAY));
  uint32_t typed_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(5, HJ_ARRAY));
  emit_cold_bcc(e, cold, CC_NE);

  /* HJ_ARRAY path */
  emit(e, enc_lsr_w(2, 1, 29));
  emit_cold_cbnz(e, cold, 2);
  emit(e, enc_lsl_w(2, 4, 5));
  emit(e, enc_lsr_w(2, 2, 5));
  emit(e, enc_cmp_w_reg(1, 2));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_add_x_reg(3, 3, 1, 2));
  emit(e, enc_str_w(6, 3, 4));
  uint32_t done_br = e->len;
  emit(e, enc_b());

  /* HJ_TYPED_ARRAY: regular U8 plus inline raw ptr/slice small int writes. */
  uint32_t typed_idx = e->len;
  fixup_local(e, typed_br, typed_idx, FIX_BCC);
  emit(e, enc_ldr_w(2, 3, 4));
  emit(e, enc_cmp_w_imm(2, NUM_U8));
  uint32_t typed_u8_br = e->len;
  emit(e, enc_b_cond(CC_EQ));

  /* Raw marker validation: pointer/slice + inline element kind. */
  emit(e, enc_cmp_w_imm(2, HJ_RAW_PTR_MARK));
  emit_cold_bcc(e, cold, CC_CC);
  emit(e, enc_sub_w_imm(5, 2, HJ_RAW_PTR_MARK));
  emit(e, enc_cmp_w_imm(5,
                        HJ_RAW_SLICE_MARK + NUM_F64 - HJ_RAW_PTR_MARK));
  emit_cold_bcc(e, cold, CC_HI);
  emit(e, enc_lsr_w(8, 2, 8));
  emit(e, enc_sub_w_imm(8, 8, 2));
  emit(e, enc_cmp_w_imm(8, 1));
  emit_cold_bcc(e, cold, CC_HI);
  emit(e, enc_lsl_w(5, 2, 28));
  emit(e, enc_lsr_w(5, 5, 28));

  /* Fast path accepts non-negative tag-0 int indices only. */
  emit(e, enc_lsr_w(7, 1, 29));
  emit_cold_cbnz(e, cold, 7);
  emit(e, enc_lsl_w(7, 1, 3));
  emit(e, enc_asr_w(7, 7, 3));
  emit(e, enc_cmp_w_imm(7, 0));
  emit_cold_bcc(e, cold, CC_LT);

  /* raw_slice bounds check; raw_ptr skips it. */
  emit(e, enc_cmp_w_imm(8, 0));
  uint32_t raw_no_bounds_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_ldr_w(0, 3, 0));
  emit(e, enc_lsl_w(0, 0, 5));
  emit(e, enc_lsr_w(0, 0, 5));
  emit(e, enc_cmp_w_reg(7, 0));
  emit_cold_bcc(e, cold, CC_CS);
  uint32_t raw_bounds_done = e->len;
  fixup_local(e, raw_no_bounds_br, raw_bounds_done, FIX_BCC);

  /* Reconstruct the 64-bit raw address and reject null pointers. */
  emit(e, enc_ldr_w(4, 3, 8));
  emit(e, enc_ldr_w(2, 3, 12));
  emit(e, enc_lsl_x(2, 2, 32));
  emit(e, enc_orr_x(4, 4, 2));
  emit(e, enc_cmp_x_imm(4, 0));
  emit_cold_bcc(e, cold, CC_EQ);

  /* Dispatch on concrete element kind (w5); value stays in w6. */
  emit(e, enc_cmp_w_imm(5, NUM_INT29));
  uint32_t raw_int_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(5, NUM_I8));
  uint32_t raw_i8_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(5, NUM_I16));
  uint32_t raw_i16_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(5, NUM_U8));
  uint32_t raw_u8_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(5, NUM_U16));
  uint32_t raw_u16_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(5, NUM_I32));
  uint32_t raw_i32_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(5, NUM_U32));
  uint32_t raw_u32_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(5, NUM_F32));
  uint32_t raw_f32_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit_cold_b(e, cold);

  uint32_t raw_done_brs[12];
  uint32_t raw_ndone = 0;

  /* NUM_INT29: require tag-0 value, store sign-extended int32. */
  fixup_local(e, raw_int_br, e->len, FIX_BCC);
  emit(e, enc_lsr_w(8, 6, 29));
  emit_cold_cbnz(e, cold, 8);
  emit(e, enc_lsl_w(8, 6, 3));
  emit(e, enc_asr_w(8, 8, 3));
  emit(e, enc_lsl_x(7, 7, 2));
  emit(e, enc_adds_x_reg(4, 4, 7));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_str_w(8, 4, 0));
  raw_done_brs[raw_ndone++] = e->len;
  emit(e, enc_b());

  /* NUM_I8: require matching sign-extended small-int subkind. */
  fixup_local(e, raw_i8_br, e->len, FIX_BCC);
  emit(e, enc_lsr_w(8, 6, 27));
  emit(e, enc_cmp_w_imm(8, 12u + TJ_SMALL_I8));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_adds_x_reg(4, 4, 7));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_strb_w(6, 4, 0));
  raw_done_brs[raw_ndone++] = e->len;
  emit(e, enc_b());

  /* NUM_I16 */
  fixup_local(e, raw_i16_br, e->len, FIX_BCC);
  emit(e, enc_lsr_w(8, 6, 27));
  emit(e, enc_cmp_w_imm(8, 12u + TJ_SMALL_I16));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_lsl_x(7, 7, 1));
  emit(e, enc_adds_x_reg(4, 4, 7));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_strh_w(6, 4, 0));
  raw_done_brs[raw_ndone++] = e->len;
  emit(e, enc_b());

  /* NUM_U8 */
  fixup_local(e, raw_u8_br, e->len, FIX_BCC);
  emit(e, enc_lsr_w(8, 6, 27));
  emit(e, enc_cmp_w_imm(8, 12u + TJ_SMALL_U8));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_adds_x_reg(4, 4, 7));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_strb_w(6, 4, 0));
  raw_done_brs[raw_ndone++] = e->len;
  emit(e, enc_b());

  /* NUM_U16 */
  fixup_local(e, raw_u16_br, e->len, FIX_BCC);
  emit(e, enc_lsr_w(8, 6, 27));
  emit(e, enc_cmp_w_imm(8, 12u + TJ_SMALL_U16));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_lsl_x(7, 7, 1));
  emit(e, enc_adds_x_reg(4, 4, 7));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_strh_w(6, 4, 0));
  raw_done_brs[raw_ndone++] = e->len;
  emit(e, enc_b());

  /* NUM_I32: accept tag-0 int or a matching HJ_I32 numeric object. */
  fixup_local(e, raw_i32_br, e->len, FIX_BCC);
  emit(e, enc_lsl_x(7, 7, 2));
  emit(e, enc_adds_x_reg(4, 4, 7));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_lsr_w(8, 6, 29));
  emit(e, enc_cmp_w_imm(8, 0));
  uint32_t i32_int_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(8, 2));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_lsl_w(8, 6, 3));
  emit(e, enc_lsr_w(8, 8, 3));
  emit(e, enc_ldr_x(5, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(5, 5, 8, 2));
  emit(e, enc_ldr_w(8, 5, 0));
  emit(e, enc_lsr_w(8, 8, 27));
  emit(e, enc_cmp_w_imm(8, HJ_I32));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_ldr_w(8, 5, 4));
  emit(e, enc_str_w(8, 4, 0));
  raw_done_brs[raw_ndone++] = e->len;
  emit(e, enc_b());
  fixup_local(e, i32_int_br, e->len, FIX_BCC);
  emit(e, enc_lsl_w(8, 6, 3));
  emit(e, enc_asr_w(8, 8, 3));
  emit(e, enc_str_w(8, 4, 0));
  raw_done_brs[raw_ndone++] = e->len;
  emit(e, enc_b());

  /* NUM_U32: accept non-negative tag-0 int or matching HJ_U32 object. */
  fixup_local(e, raw_u32_br, e->len, FIX_BCC);
  emit(e, enc_lsl_x(7, 7, 2));
  emit(e, enc_adds_x_reg(4, 4, 7));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_lsr_w(8, 6, 29));
  emit(e, enc_cmp_w_imm(8, 0));
  uint32_t u32_int_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(8, 2));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_lsl_w(8, 6, 3));
  emit(e, enc_lsr_w(8, 8, 3));
  emit(e, enc_ldr_x(5, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(5, 5, 8, 2));
  emit(e, enc_ldr_w(8, 5, 0));
  emit(e, enc_lsr_w(8, 8, 27));
  emit(e, enc_cmp_w_imm(8, HJ_U32));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_ldr_w(8, 5, 4));
  emit(e, enc_str_w(8, 4, 0));
  raw_done_brs[raw_ndone++] = e->len;
  emit(e, enc_b());
  fixup_local(e, u32_int_br, e->len, FIX_BCC);
  emit(e, enc_lsl_w(8, 6, 3));
  emit(e, enc_asr_w(8, 8, 3));
  emit(e, enc_cmp_w_imm(8, 0));
  emit_cold_bcc(e, cold, CC_LT);
  emit(e, enc_str_w(8, 4, 0));
  raw_done_brs[raw_ndone++] = e->len;
  emit(e, enc_b());

  /* NUM_F32: copy payload bits from a matching HJ_F32 object. */
  fixup_local(e, raw_f32_br, e->len, FIX_BCC);
  emit(e, enc_lsl_x(7, 7, 2));
  emit(e, enc_adds_x_reg(4, 4, 7));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_lsr_w(8, 6, 29));
  emit(e, enc_cmp_w_imm(8, 2));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_lsl_w(8, 6, 3));
  emit(e, enc_lsr_w(8, 8, 3));
  emit(e, enc_ldr_x(5, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(5, 5, 8, 2));
  emit(e, enc_ldr_w(8, 5, 0));
  emit(e, enc_lsr_w(8, 8, 27));
  emit(e, enc_cmp_w_imm(8, HJ_F32));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_ldr_w(8, 5, 4));
  emit(e, enc_str_w(8, 4, 0));
  raw_done_brs[raw_ndone++] = e->len;
  emit(e, enc_b());

  /* Existing regular U8 typed-array fast path. */
  uint32_t typed_u8_idx = e->len;
  fixup_local(e, typed_u8_br, typed_u8_idx, FIX_BCC);
  emit(e, enc_lsr_w(7, 1, 29));
  emit_cold_cbnz(e, cold, 7);
  emit(e, enc_lsl_w(7, 4, 5));
  emit(e, enc_lsr_w(7, 7, 5));
  emit(e, enc_cmp_w_reg(1, 7));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_lsr_w(7, 6, 29));
  emit_cold_cbnz(e, cold, 7);
  emit(e, enc_cmp_w_imm(6, 256));
  emit_cold_bcc(e, cold, CC_CS);
  emit(e, enc_add_x_reg(3, 3, 1, 0));
  emit(e, enc_strb_w(6, 3, 8));

  uint32_t done_idx = e->len;
  fixup_local(e, done_br, done_idx, FIX_B);
  for (uint32_t i = 0; i < raw_ndone; i++) {
    fixup_local(e, raw_done_brs[i], done_idx, FIX_B);
  }
}

/*
 * Inline monomorphic-shape property lookup.  Compact 1..2 field objects
 * encode both 12-bit key ids in the header and keep values immediately
 * after it; legacy larger objects keep packed u16 key cells before values.
 * Maps and missing/error cases use the out-of-line cold block.
 */
static void emit_getprop_fast(JE *e, VLoc dst, VLoc obj, uint32_t key,
                              int32_t resume_bc) {
  uint32_t cold = cold_add(e, COLD_GETPROP, resume_bc);
  if (e->oom) return;
  JColdBlock *cb = &e->colds[cold];
  cb->a = obj.slot;
  cb->b = dst.slot;
  cb->la = vloc_code(obj);
  cb->ld = vloc_code(dst);
  cb->imm = key;

  emit_vload(e, 0, obj);
  emit(e, enc_lsr_w(2, 0, 29));
  emit(e, enc_cmp_w_imm(2, TJ_TAG_HEAP));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_lsl_w(2, 0, 3));
  emit(e, enc_lsr_w(2, 2, 3));
  emit(e, enc_ldr_x(3, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(3, 3, 2, 2));
  emit(e, enc_ldr_w(4, 3, 0));
  emit(e, enc_lsr_w(5, 4, 27));
  emit(e, enc_cmp_w_imm(5, HJ_OBJECT));
  emit_cold_bcc(e, cold, CC_NE);
  emit_mov_w_imm(e, 1, key);

  /* Compact flag lives at header bit 26. */
  emit(e, enc_lsl_w(5, 4, 5));
  emit(e, enc_lsr_w(5, 5, 31));
  uint32_t not_compact_br = e->len;
  emit(e, enc_cbz_w(5));

  emit(e, enc_ubfm_w(5, 4, 24, 25)); /* count */
  emit(e, enc_ubfm_w(6, 4, 12, 23)); /* key0 */
  emit(e, enc_ubfm_w(7, 4, 0, 11));  /* key1 */
  emit(e, enc_cmp_w_imm(5, 1));
  emit_cold_bcc(e, cold, CC_CC);
  emit(e, enc_cmp_w_reg(6, 1));
  uint32_t ck1_br = e->len;
  emit(e, enc_b_cond(CC_NE));
  emit(e, enc_ldr_w(7, 3, 4));
  emit_vstore(e, 7, dst);
  uint32_t cdone0_br = e->len;
  emit(e, enc_b());
  uint32_t ck1 = e->len;
  fixup_local(e, ck1_br, ck1, FIX_BCC);
  emit(e, enc_cmp_w_imm(5, 2));
  emit_cold_bcc(e, cold, CC_CC);
  emit(e, enc_cmp_w_reg(7, 1));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_ldr_w(7, 3, 8));
  emit_vstore(e, 7, dst);
  uint32_t cdone_br = e->len;
  emit(e, enc_b());

  /* Legacy 1..4-field inline key-cell layout. */
  uint32_t legacy_idx = e->len;
  fixup_local(e, not_compact_br, legacy_idx, FIX_CBZ);
  emit(e, enc_lsl_w(5, 4, 5));
  emit(e, enc_lsr_w(5, 5, 5));
  emit(e, enc_cmp_w_imm(5, 4));
  emit_cold_bcc(e, cold, CC_HI);
  emit_cold_cbz(e, cold, 5);
  emit(e, enc_ldr_w(6, 3, 4));
  emit(e, enc_add_w_imm(7, 5, 1));
  emit(e, enc_lsr_w(7, 7, 1));
  emit(e, enc_add_w_imm(7, 7, 1));
  emit(e, enc_add_x_reg(8, 3, 7, 2));

  emit(e, enc_lsl_w(7, 6, 16));
  emit(e, enc_lsr_w(7, 7, 16));
  emit(e, enc_cmp_w_reg(7, 1));
  uint32_t f1_br = e->len;
  emit(e, enc_b_cond(CC_NE));
  emit(e, enc_ldr_w(7, 8, 0));
  emit_vstore(e, 7, dst);
  uint32_t ldone0_br = e->len;
  emit(e, enc_b());

  uint32_t f1 = e->len;
  fixup_local(e, f1_br, f1, FIX_BCC);
  emit(e, enc_cmp_w_imm(5, 2));
  emit_cold_bcc(e, cold, CC_CC);
  emit(e, enc_lsr_w(7, 6, 16));
  emit(e, enc_cmp_w_reg(7, 1));
  uint32_t f2_br = e->len;
  emit(e, enc_b_cond(CC_NE));
  emit(e, enc_ldr_w(7, 8, 4));
  emit_vstore(e, 7, dst);
  uint32_t ldone1_br = e->len;
  emit(e, enc_b());

  uint32_t f2 = e->len;
  fixup_local(e, f2_br, f2, FIX_BCC);
  emit(e, enc_cmp_w_imm(5, 3));
  emit_cold_bcc(e, cold, CC_CC);
  emit(e, enc_ldr_w(6, 3, 8));
  emit(e, enc_lsl_w(7, 6, 16));
  emit(e, enc_lsr_w(7, 7, 16));
  emit(e, enc_cmp_w_reg(7, 1));
  uint32_t f3_br = e->len;
  emit(e, enc_b_cond(CC_NE));
  emit(e, enc_ldr_w(7, 8, 8));
  emit_vstore(e, 7, dst);
  uint32_t ldone2_br = e->len;
  emit(e, enc_b());

  uint32_t f3 = e->len;
  fixup_local(e, f3_br, f3, FIX_BCC);
  emit(e, enc_cmp_w_imm(5, 4));
  emit_cold_bcc(e, cold, CC_CC);
  emit(e, enc_lsr_w(7, 6, 16));
  emit(e, enc_cmp_w_reg(7, 1));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_ldr_w(7, 8, 12));
  emit_vstore(e, 7, dst);

  uint32_t done_idx = e->len;
  fixup_local(e, cdone0_br, done_idx, FIX_B);
  fixup_local(e, cdone_br, done_idx, FIX_B);
  fixup_local(e, ldone0_br, done_idx, FIX_B);
  fixup_local(e, ldone1_br, done_idx, FIX_B);
  fixup_local(e, ldone2_br, done_idx, FIX_B);
}

static void emit_setprop_fast(JE *e, VLoc obj, VLoc val, uint32_t key,
                              int32_t resume_bc) {
  uint32_t cold = cold_add(e, COLD_SETPROP, resume_bc);
  if (e->oom) return;
  JColdBlock *cb = &e->colds[cold];
  cb->a = obj.slot;
  cb->b = val.slot;
  cb->la = vloc_code(obj);
  cb->lb = vloc_code(val);
  cb->imm = key;

  emit_vload(e, 0, obj);
  emit_vload(e, 6, val);
  emit(e, enc_lsr_w(2, 0, 29));
  emit(e, enc_cmp_w_imm(2, TJ_TAG_HEAP));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_lsl_w(2, 0, 3));
  emit(e, enc_lsr_w(2, 2, 3));
  emit(e, enc_ldr_x(3, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(3, 3, 2, 2));
  emit(e, enc_ldr_w(4, 3, 0));
  emit(e, enc_lsr_w(5, 4, 27));
  emit(e, enc_cmp_w_imm(5, HJ_OBJECT));
  emit_cold_bcc(e, cold, CC_NE);
  emit_mov_w_imm(e, 1, key);

  emit(e, enc_lsl_w(5, 4, 5));
  emit(e, enc_lsr_w(5, 5, 31));
  uint32_t not_compact_br = e->len;
  emit(e, enc_cbz_w(5));

  emit(e, enc_ubfm_w(5, 4, 24, 25));
  emit(e, enc_ubfm_w(7, 4, 12, 23));
  emit(e, enc_cmp_w_imm(5, 1));
  emit_cold_bcc(e, cold, CC_CC);
  emit(e, enc_cmp_w_reg(7, 1));
  uint32_t ck1_br = e->len;
  emit(e, enc_b_cond(CC_NE));
  emit(e, enc_str_w(6, 3, 4));
  uint32_t cdone_br = e->len;
  emit(e, enc_b());
  uint32_t ck1 = e->len;
  fixup_local(e, ck1_br, ck1, FIX_BCC);
  emit(e, enc_cmp_w_imm(5, 2));
  emit_cold_bcc(e, cold, CC_CC);
  emit(e, enc_ubfm_w(7, 4, 0, 11));
  emit(e, enc_cmp_w_reg(7, 1));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_str_w(6, 3, 8));
  uint32_t cdone2_br = e->len;
  emit(e, enc_b());

  uint32_t legacy_idx = e->len;
  fixup_local(e, not_compact_br, legacy_idx, FIX_CBZ);
  emit(e, enc_lsl_w(5, 4, 5));
  emit(e, enc_lsr_w(5, 5, 5));
  emit(e, enc_cmp_w_imm(5, 4));
  emit_cold_bcc(e, cold, CC_HI);
  emit_cold_cbz(e, cold, 5);
  emit(e, enc_ldr_w(7, 3, 4));
  emit(e, enc_add_w_imm(2, 5, 1));
  emit(e, enc_lsr_w(2, 2, 1));
  emit(e, enc_add_w_imm(2, 2, 1));
  emit(e, enc_add_x_reg(8, 3, 2, 2));
  emit(e, enc_lsl_w(2, 7, 16));
  emit(e, enc_lsr_w(2, 2, 16));
  emit(e, enc_cmp_w_reg(2, 1));
  uint32_t f1_br = e->len;
  emit(e, enc_b_cond(CC_NE));
  emit(e, enc_str_w(6, 8, 0));
  uint32_t ldone0_br = e->len;
  emit(e, enc_b());
  uint32_t f1 = e->len;
  fixup_local(e, f1_br, f1, FIX_BCC);
  emit(e, enc_cmp_w_imm(5, 2));
  emit_cold_bcc(e, cold, CC_CC);
  emit(e, enc_lsr_w(2, 7, 16));
  emit(e, enc_cmp_w_reg(2, 1));
  uint32_t f2_br = e->len;
  emit(e, enc_b_cond(CC_NE));
  emit(e, enc_str_w(6, 8, 4));
  uint32_t ldone1_br = e->len;
  emit(e, enc_b());
  uint32_t f2 = e->len;
  fixup_local(e, f2_br, f2, FIX_BCC);
  emit(e, enc_cmp_w_imm(5, 3));
  emit_cold_bcc(e, cold, CC_CC);
  emit(e, enc_ldr_w(7, 3, 8));
  emit(e, enc_lsl_w(2, 7, 16));
  emit(e, enc_lsr_w(2, 2, 16));
  emit(e, enc_cmp_w_reg(2, 1));
  uint32_t f3_br = e->len;
  emit(e, enc_b_cond(CC_NE));
  emit(e, enc_str_w(6, 8, 8));
  uint32_t ldone2_br = e->len;
  emit(e, enc_b());
  uint32_t f3 = e->len;
  fixup_local(e, f3_br, f3, FIX_BCC);
  emit(e, enc_cmp_w_imm(5, 4));
  emit_cold_bcc(e, cold, CC_CC);
  emit(e, enc_lsr_w(2, 7, 16));
  emit(e, enc_cmp_w_reg(2, 1));
  emit_cold_bcc(e, cold, CC_NE);
  emit(e, enc_str_w(6, 8, 12));

  uint32_t done_idx = e->len;
  fixup_local(e, cdone_br, done_idx, FIX_B);
  fixup_local(e, cdone2_br, done_idx, FIX_B);
  fixup_local(e, ldone0_br, done_idx, FIX_B);
  fixup_local(e, ldone1_br, done_idx, FIX_B);
  fixup_local(e, ldone2_br, done_idx, FIX_B);
}

/* ========================================================================= */
/* Type-feedback driven guarded loop specialization                          */
/* ========================================================================= */

static int bc_instr_len(uint8_t op) {
  switch ((TjOp)op) {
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
      return 4;
    case OP_MOV:
    case OP_NEG:
    case OP_NOT:
    case OP_JMP:
    case OP_TRY:
    case OP_GETCAP:
    case OP_SETCAP:
      return 3;
    case OP_CALL:
    case OP_CLOSURE:
    case OP_ASM:
      return 6;
    case OP_GETPROP:
    case OP_SETPROP:
    case OP_CALLV:
      return 5;
    case OP_RET:
    case OP_THROW:
    case OP_GETEXC:
      return 2;
    case OP_RETNIL:
    case OP_TRY_END:
      return 1;
    default:
      return -1;
  }
}

static bool bc_branch_info(const uint8_t *c, uint32_t pc, int32_t *target) {
  uint8_t op = c[0];
  int len = bc_instr_len(op);
  if (len <= 0) {
    return false;
  }
  if (op == OP_JMP) {
    *target = (int32_t)((int64_t)pc + len + bc_i16(c + 1));
    return true;
  }
  if (op == OP_JZ || op == OP_JNZ) {
    *target = (int32_t)((int64_t)pc + len + bc_i16(c + 2));
    return true;
  }
  return false;
}

static bool fb_loop_kind_supported(uint8_t v) {
  if (v == TJ_FB_ARRAY) {
    return true;
  }
  uint8_t hi = v & 0xF0u;
  uint32_t ek = v & 0x0Fu;
  if (hi == TJ_FB_TYPED_BASE) {
    return ek == NUM_U8 || ek == NUM_I8 || ek == NUM_U16 ||
           ek == NUM_I16 || ek == NUM_I32 || ek == NUM_U32 ||
           ek == NUM_F32;
  }
  if (hi == TJ_FB_RAW_PTR_BASE || hi == TJ_FB_RAW_SLICE_BASE) {
    return ek == NUM_INT29 || ek == NUM_I8 || ek == NUM_I16 ||
           ek == NUM_U8 || ek == NUM_U16 || ek == NUM_I32 ||
           ek == NUM_U32 || ek == NUM_F32;
  }
  return false;
}

static uint8_t fb_loop_kind_normalize(uint8_t kv) {
  uint8_t hi = kv & 0xF0u;
  if (kv == TJ_FB_ARRAY) {
    return TJ_FB_ARRAY;
  }
  if (hi == TJ_FB_TYPED_BASE || hi == TJ_FB_RAW_PTR_BASE ||
      hi == TJ_FB_RAW_SLICE_BASE) {
    return (uint8_t)(hi | (kv & 0x0Fu));
  }
  return 0;
}

static bool fb_raw_fast_kind_supported(uint8_t v) {
  uint8_t hi = v & 0xF0u;
  uint32_t ek = v & 0x0Fu;
  if (hi != TJ_FB_RAW_PTR_BASE && hi != TJ_FB_RAW_SLICE_BASE) {
    return false;
  }
  return ek == NUM_INT29 || ek == NUM_I8 || ek == NUM_I16 ||
         ek == NUM_U8 || ek == NUM_U16 || ek == NUM_I32 ||
         ek == NUM_U32 || ek == NUM_F32;
}

static int bc_dst_reg(uint8_t op, const uint8_t *c) {
  switch ((TjOp)op) {
    case OP_CONST:
    case OP_KEY:
    case OP_MOV:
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
    case OP_NEG:
    case OP_NOT:
    case OP_CALL:
    case OP_ARRAY:
    case OP_OBJ:
    case OP_GETIDX:
    case OP_GETPROP:
    case OP_ASM:
    case OP_CLOSURE:
    case OP_GETCAP:
    case OP_CALLV:
    case OP_CALLVA:
    case OP_GETGLOBAL:
      return (int)c[1];
    default:
      return -1;
  }
}

/*
 * Function-entry raw wrapper hoisting.
 *
 * If type feedback shows that one function parameter is consistently used as
 * a raw_ptr/raw_slice receiver and is never rewritten, validate its wrapper
 * once at function entry and keep its 64-bit base address in x22, slice
 * length in w23, and a validity flag in w24.  GETIDX/SETIDX on that parameter
 * then skip marker/kind/address/null decoding on every access; if the entry
 * guard fails, w24=0 makes those sites fall back to the normal cold helper.
 */
static void analyze_raw_hoist(JE *e) {
  e->hoist_valid = 0;
  e->hoist_sites = NULL;
  const TjFunc *fn = e->fn;
  if (fn->arity == 0 || fn->arity > 4u ||
      (fn->flags & (F_CLOSURE | F_COROUTINE | F_DEFAULT_ARGS |
                    F_VARIADIC)) ||
      (fn->reserved & (TJ_FUNC_PTHREAD | TJ_FUNC_META_FFI_CTOR |
                       TJ_FUNC_META_FFI_FN))) {
    return;
  }
  uint8_t *fb = tj_vm_feedback(e->vm, e->fid, false);
  if (!fb) {
    return;
  }
  uint8_t param_written[4] = {0, 0, 0, 0};
  uint8_t param_kind[4] = {0, 0, 0, 0};
  uint32_t param_sites[4] = {0, 0, 0, 0};
  bool param_bad[4] = {false, false, false, false};
  const uint8_t *bc = e->bc;
  uint32_t bc_len = e->bc_len;
  uint8_t *targets = calloc((size_t)bc_len + 1u, 1u);
  int8_t *site_param = malloc((size_t)bc_len + 1u);
  if (!targets || !site_param) {
    free(targets);
    free(site_param);
    return;
  }
  memset(site_param, -1, (size_t)bc_len + 1u);
  bool safe_calls = true;

  /* First pass: validate lengths, collect branch targets, find param writes. */
  for (uint32_t pc = 0; pc < bc_len;) {
    const uint8_t *c = bc + pc;
    int len = bc_instr_len(c[0]);
    if (len <= 0 || pc + (uint32_t)len > bc_len) {
      free(targets);
      free(site_param);
      return;
    }
    int dst = bc_dst_reg(c[0], c);
    if (dst >= 0 && (uint32_t)dst < fn->arity) {
      param_written[dst] = 1;
    }
    /*
     * Hoisted raw base/length are only valid while the wrapper object is
     * not mutated.  raw_free_memory clears a wrapper's address/count, and
     * any non-self call (builtin or user function) could invoke it directly
     * or through an alias.  Only direct self-recursion is safe to hoist
     * across; everything else falls back to the per-access wrapper checks.
     */
    if (c[0] == OP_CALL) {
      if (bc_u16(c + 4) != (uint16_t)e->fid) {
        safe_calls = false;
      }
    } else if (c[0] == OP_CALLV || c[0] == OP_CALLVA) {
      safe_calls = false;
    }
    if (c[0] == OP_JMP || c[0] == OP_JZ || c[0] == OP_JNZ) {
      int32_t t = 0;
      if (bc_branch_info(c, pc, &t) && t >= 0 && (uint32_t)t <= bc_len) {
        targets[t] = 1;
      }
    }
    pc += (uint32_t)len;
  }
  if (!safe_calls) {
    free(targets);
    free(site_param);
    return;
  }

  /* Second pass: linear must-alias tracking through MOV copies. */
  int8_t origin[256];
  uint8_t reset[256];
  (void)reset;
  for (uint32_t i = 0; i < 256u; i++) {
    origin[i] = (i < fn->arity) ? (int8_t)i : -1;
  }
  for (uint32_t pc = 0; pc < bc_len;) {
    const uint8_t *c = bc + pc;
    int len = bc_instr_len(c[0]);
    if (targets[pc]) {
      for (uint32_t i = fn->arity; i < 256u; i++) {
        origin[i] = -1;
      }
    }
    if (c[0] == OP_MOV) {
      uint32_t dst = c[1], src = c[2];
      int8_t o = origin[src];
      if (dst < fn->arity) {
        param_written[dst] = (o != (int8_t)dst) ? 1 : param_written[dst];
      }
      origin[dst] = o;
    } else {
      uint32_t arr = UINT32_MAX;
      if (c[0] == OP_GETIDX && len == 4) {
        arr = c[2];
      } else if (c[0] == OP_SETIDX && len == 4) {
        arr = c[1];
      }
      if (arr != UINT32_MAX && arr < 256u && origin[arr] >= 0) {
        uint32_t p = (uint32_t)origin[arr];
        if (p < fn->arity) {
          site_param[pc] = (int8_t)p;
          uint8_t kv = fb[pc];
          if (!fb_raw_fast_kind_supported(kv)) {
            if ((kv & 0xF0u) == TJ_FB_RAW_PTR_BASE ||
                (kv & 0xF0u) == TJ_FB_RAW_SLICE_BASE) {
              param_bad[p] = true;
            }
          } else if (param_kind[p] && param_kind[p] != kv) {
            param_bad[p] = true;
          } else {
            param_kind[p] = kv;
            param_sites[p]++;
          }
        }
      }
      int dst = bc_dst_reg(c[0], c);
      if (dst >= 0 && dst < 256) {
        origin[dst] = -1;
      }
    }
    if (c[0] == OP_JMP || c[0] == OP_JZ || c[0] == OP_JNZ ||
        c[0] == OP_RET || c[0] == OP_RETNIL || c[0] == OP_TRY ||
        c[0] == OP_THROW) {
      for (uint32_t i = fn->arity; i < 256u; i++) {
        origin[i] = -1;
      }
    }
    pc += (uint32_t)len;
  }
  int best = -1;
  uint32_t best_sites = 0;
  for (uint32_t p = 0; p < fn->arity; p++) {
    if (param_written[p] || param_bad[p] || !param_kind[p] ||
        !param_sites[p]) {
      continue;
    }
    if (param_sites[p] > best_sites) {
      best_sites = param_sites[p];
      best = (int)p;
    }
  }
  if (best >= 0) {
    e->hoist_valid = 1;
    e->hoist_param = (uint8_t)best;
    e->hoist_kind = param_kind[best];
    e->hoist_sites = calloc((size_t)bc_len + 1u, 1u);
    if (!e->hoist_sites) {
      e->hoist_valid = 0;
    } else {
      for (uint32_t pc = 0; pc < bc_len; pc++) {
        if (site_param[pc] == (int8_t)best) {
          e->hoist_sites[pc] = 1;
        }
      }
    }
  }
  free(targets);
  free(site_param);
}

static bool bc_uses_reg(uint8_t op, const uint8_t *c, uint32_t r) {
  switch ((TjOp)op) {
    case OP_MOV:
    case OP_NEG:
    case OP_NOT:
      return c[2] == r;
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
      return c[2] == r || c[3] == r;
    case OP_JZ:
    case OP_JNZ:
      return c[1] == r;
    case OP_CALL: {
      uint32_t base = c[2], argc = c[3];
      return r >= base && r < base + argc;
    }
    case OP_CALLV: {
      uint32_t base = c[3], argc = c[4];
      return c[2] == r || (r >= base && r < base + argc);
    }
    case OP_CALLVA:
      return c[2] == r || c[3] == r;
    case OP_ARRAY: {
      uint32_t base = c[2], count = c[3];
      return r >= base && r < base + count;
    }
    case OP_OBJ: {
      uint32_t base = c[2], count = (uint32_t)c[3] * 2u;
      return r >= base && r < base + count;
    }
    case OP_GETIDX:
      return c[2] == r || c[3] == r;
    case OP_SETIDX:
      return c[1] == r || c[2] == r || c[3] == r;
    case OP_GETPROP:
      return c[2] == r;
    case OP_SETPROP:
      return c[1] == r || c[2] == r;
    case OP_CLOSURE: {
      uint32_t base = c[2], count = c[3];
      return r >= base && r < base + count;
    }
    case OP_ASM: {
      uint32_t base = c[2], argc = c[3];
      return r >= base && r < base + argc;
    }
    case OP_RET:
    case OP_THROW:
      return c[1] == r;
    case OP_SETGLOBAL:
      return c[3] == r;
    case OP_GETCAP:
    case OP_SETCAP:
      return true;
    default:
      return false;
  }
}

/*
 * Return true when every bytecode register read in the forward-DAG function is
 * definitely assigned on every path from entry (args are defined at entry).
 * Such a native-fast function does not need per-call nil-fill of its native
 * local slots: uninitialized slots can never be observed by the interpreter
 * after a deopt, while deopt root materialization already replaces every
 * heap-tagged native slot with the fresh raw-wrapper root.
 */
static bool fast_nilfill_elidable(JE *e) {
  const uint8_t *bc = e->bc;
  uint32_t bc_len = e->bc_len;
  uint32_t nregs = e->fn->nregs;
  if (nregs == 0 || nregs > 64u || bc_len == 0) {
    return false;
  }
  uint64_t *def = calloc((size_t)bc_len + 1u, sizeof(uint64_t));
  uint8_t *seen = calloc((size_t)bc_len + 1u, 1u);
  if (!def || !seen) {
    free(def);
    free(seen);
    return false;
  }
  uint64_t argmask = 0;
  for (uint32_t r = 0; r < e->fn->arity && r < 64u; r++) {
    argmask |= 1ull << r;
  }
  def[0] = argmask;
  seen[0] = 1;
  bool ok = true;
  for (uint32_t pc = 0; pc < bc_len && ok;) {
    const uint8_t *c = bc + pc;
    int len = bc_instr_len(c[0]);
    if (len <= 0 || pc + (uint32_t)len > bc_len) {
      ok = false;
      break;
    }
    if (!seen[pc]) {
      pc += (uint32_t)len;
      continue;
    }
    uint64_t m = def[pc];
    for (uint32_t r = 0; r < nregs; r++) {
      if (bc_uses_reg(c[0], c, r) && !(m & (1ull << r))) {
        ok = false;
        break;
      }
    }
    if (!ok) break;
    int dst = bc_dst_reg(c[0], c);
    if (dst >= 0 && (uint32_t)dst < nregs) {
      m |= 1ull << (uint32_t)dst;
    }
    TjOp op = (TjOp)c[0];
    uint32_t targets[2];
    uint32_t nt = 0;
    if (op == OP_JMP) {
      int32_t t = 0;
      if (!bc_branch_info(c, pc, &t) || t <= (int32_t)pc ||
          (uint32_t)t > bc_len) {
        ok = false;
        break;
      }
      if ((uint32_t)t < bc_len) targets[nt++] = (uint32_t)t;
    } else if (op == OP_JZ || op == OP_JNZ) {
      int32_t t = 0;
      if (!bc_branch_info(c, pc, &t) || t <= (int32_t)pc ||
          (uint32_t)t > bc_len) {
        ok = false;
        break;
      }
      if ((uint32_t)t < bc_len) targets[nt++] = (uint32_t)t;
      if (pc + (uint32_t)len < bc_len) targets[nt++] = pc + (uint32_t)len;
    } else if (op != OP_RET && op != OP_RETNIL && op != OP_THROW) {
      if (pc + (uint32_t)len < bc_len) targets[nt++] = pc + (uint32_t)len;
    }
    for (uint32_t i = 0; i < nt; i++) {
      uint32_t t = targets[i];
      if (!seen[t]) {
        def[t] = m;
        seen[t] = 1;
      } else {
        def[t] &= m;
      }
    }
    pc += (uint32_t)len;
  }
  free(def);
  free(seen);
  return ok;
}

static bool bc_reg_live_in(const uint8_t *bc, uint32_t bc_len, uint32_t reg,
                           uint32_t target_pc) {
  if (target_pc >= bc_len) {
    return false;
  }
  uint8_t *live = calloc((size_t)bc_len + 1u, 1u);
  if (!live) {
    return true; /* conservative on allocation failure */
  }
  bool changed = true;
  uint32_t guard = 0;
  while (changed && guard++ < 4096u) {
    changed = false;
    for (uint32_t pc = 0; pc < bc_len;) {
      const uint8_t *c = bc + pc;
      int len = bc_instr_len(c[0]);
      if (len <= 0 || pc + (uint32_t)len > bc_len) {
        free(live);
        return true;
      }
      uint32_t succ[2];
      uint32_t nsucc = 0;
      TjOp op = (TjOp)c[0];
      if (op == OP_JMP || op == OP_JZ || op == OP_JNZ) {
        int32_t t = 0;
        if (!bc_branch_info(c, pc, &t) || t < 0 ||
            (uint32_t)t > bc_len) {
          free(live);
          return true;
        }
        if ((uint32_t)t < bc_len) {
          succ[nsucc++] = (uint32_t)t;
        }
        if (op != OP_JMP && pc + (uint32_t)len < bc_len) {
          succ[nsucc++] = pc + (uint32_t)len;
        }
      } else if (op != OP_RET && op != OP_RETNIL && op != OP_THROW) {
        if (pc + (uint32_t)len < bc_len) {
          succ[nsucc++] = pc + (uint32_t)len;
        }
      }
      bool out = false;
      for (uint32_t i = 0; i < nsucc; i++) {
        if (live[succ[i]]) {
          out = true;
          break;
        }
      }
      bool def = bc_dst_reg(c[0], c) == (int)reg;
      bool use = bc_uses_reg(c[0], c, reg);
      bool in = use || (out && !def);
      if ((live[pc] != 0) != in) {
        live[pc] = in ? 1u : 0u;
        changed = true;
      }
      pc += (uint32_t)len;
    }
  }
  bool result = live[target_pc] != 0;
  free(live);
  return result;
}

/*
 * Peephole detection for `(raw_ptr + offset)[index]` / `(raw_ptr + offset)[index] = val`:
 *   OP_ADD tmp, base, off
 *   OP_GETIDX/SETIDX ..., tmp, ...
 * When tmp is single-use and the second instruction is not a branch target,
 * translation can fuse both into one base+scaled-index raw access and avoid
 * allocating a temporary raw_ptr wrapper on every execution.
 */
static void analyze_raw_fuse(JE *e) {
  e->fuse_sites = NULL;
  e->nfuse = 0;
  const uint8_t *bc = e->bc;
  uint32_t bc_len = e->bc_len;
  if (!bc_len) {
    return;
  }
  uint8_t *targets = calloc((size_t)bc_len + 1u, 1u);
  if (!targets) {
    free(targets);
    return;
  }
  for (uint32_t pc = 0; pc < bc_len;) {
    int len = bc_instr_len(bc[pc]);
    if (len <= 0 || pc + (uint32_t)len > bc_len) {
      free(targets);
      return;
    }
    if (bc[pc] == OP_JMP || bc[pc] == OP_JZ || bc[pc] == OP_JNZ) {
      int32_t t = 0;
      if (bc_branch_info(bc + pc, pc, &t) && t >= 0 &&
          (uint32_t)t <= bc_len) {
        targets[t] = 1;
      }
    }
    pc += (uint32_t)len;
  }
  RawFuseSite *sites = NULL;
  uint32_t nfuse = 0, cap = 0;
  uint32_t fuse_limit = 0;
  for (uint32_t pc = 0; pc < bc_len;) {
    const uint8_t *c = bc + pc;
    int len = bc_instr_len(c[0]);
    if (len <= 0 || pc + (uint32_t)len > bc_len) {
      break;
    }
    if (c[0] == OP_ADD && len == 4 && pc >= fuse_limit) {
      uint32_t tmp = c[1];
      if (tmp != c[2] && tmp != c[3]) {
          bool bad = false, found = false, is_set = false;
          uint32_t access_pc = 0;
          for (uint32_t q = pc + (uint32_t)len; q < bc_len;) {
            if (targets[q]) {
              bad = true;
              break;
            }
            const uint8_t *qc = bc + q;
            int qlen = bc_instr_len(qc[0]);
            if (qlen <= 0 || q + (uint32_t)qlen > bc_len) {
              bad = true;
              break;
            }
            if (bc_uses_reg(qc[0], qc, tmp)) {
              if (qc[0] == OP_GETIDX && qc[2] == tmp &&
                  qc[3] != tmp) {
                access_pc = q;
                is_set = false;
                found = true;
              } else if (qc[0] == OP_SETIDX && qc[1] == tmp &&
                         qc[2] != tmp && qc[3] != tmp) {
                access_pc = q;
                is_set = true;
                found = true;
              } else {
                bad = true;
              }
              break;
            }
            if (qc[0] == OP_JMP || qc[0] == OP_JZ || qc[0] == OP_JNZ ||
                qc[0] == OP_RET || qc[0] == OP_RETNIL ||
                qc[0] == OP_THROW || qc[0] == OP_TRY ||
                qc[0] == OP_TRY_END) {
              bad = true;
              break;
            }
            if (bc_dst_reg(qc[0], qc) == (int)tmp) {
              bad = true;
              break;
            }
            q += (uint32_t)qlen;
          }
          if (!bad && found) {
            const uint8_t *ac = bc + access_pc;
            bool overwrites_tmp = !is_set && ac[1] == tmp;
            bool dead_after =
                overwrites_tmp ||
                !bc_reg_live_in(bc, bc_len, tmp, access_pc + 4u);
            if (dead_after) {
              if (nfuse == cap) {
                uint32_t nc = cap ? cap * 2u : 8u;
                RawFuseSite *ns =
                    realloc(sites, (size_t)nc * sizeof(RawFuseSite));
                if (ns) {
                  sites = ns;
                  cap = nc;
                }
              }
              if (nfuse < cap) {
                sites[nfuse].add_pc = pc;
                sites[nfuse].access_pc = access_pc;
                sites[nfuse].is_set = (uint8_t)is_set;
                sites[nfuse].ek = 0;
                nfuse++;
                fuse_limit = access_pc + 4u;
              }
            }
          }
      }
    }
    pc += (uint32_t)len;
  }
  free(targets);
  e->fuse_sites = sites;
  e->nfuse = nfuse;
}

static bool fast_op_allowed(uint8_t op) {
  switch ((TjOp)op) {
    case OP_CONST:
    case OP_KEY:
    case OP_MOV:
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
    case OP_NEG:
    case OP_NOT:
    case OP_JMP:
    case OP_JZ:
    case OP_JNZ:
    case OP_GETIDX:
    case OP_SETIDX:
    case OP_CALL:
    case OP_RET:
    case OP_RETNIL:
      return true;
    default:
      return false;
  }
}

/*
 * Prove that a native-fast recursive function can keep every non-wrapper
 * local unboxed as an int32 / boolean bit.  Only raw<int> elements are
 * accepted so type identity is preserved (raw<u8/i8/...> reads produce
 * distinct typed small integers and remain on the boxed fast path).
 * The forward DAG is processed in bytecode order; branch edges always move
 * to a higher pc (enforced by fast_qualify).
 */
static bool fast_analyze_unboxed(JE *e, const uint64_t *may) {
  const TjFunc *fn = e->fn;
  const Program *p = e->vm->prog;
  const uint8_t *bc = e->bc;
  uint32_t bc_len = e->bc_len;
  uint32_t nregs = fn->nregs;
  if (nregs == 0 || nregs > 64u) {
    return false;
  }
  uint64_t *defs = calloc((size_t)bc_len + 1u, sizeof(uint64_t));
  uint64_t *bools = calloc((size_t)bc_len + 1u, sizeof(uint64_t));
  uint8_t *seen = calloc((size_t)bc_len + 1u, 1u);
  if (!defs || !bools || !seen) {
    free(defs);
    free(bools);
    free(seen);
    return false;
  }
  uint64_t entry_def = 0;
  for (uint32_t r = 1; r < fn->arity; r++) {
    entry_def |= 1ull << r;
  }
  defs[0] = entry_def;
  bools[0] = 0;
  seen[0] = 1;
  bool ok = true;

#define FK_REQUIRE_INT(r)                                                     \
  do {                                                                        \
    uint32_t _r = (uint32_t)(r);                                              \
    if (_r >= nregs || ((may[pc] >> _r) & 1u) ||                              \
        !((defs[pc] >> _r) & 1u) || ((bools[pc] >> _r) & 1u)) {               \
      ok = false;                                                             \
      break;                                                                  \
    }                                                                         \
  } while (0)
#define FK_REQUIRE_VAL(r)                                                     \
  do {                                                                        \
    uint32_t _r = (uint32_t)(r);                                              \
    if (_r >= nregs || ((may[pc] >> _r) & 1u) ||                              \
        !((defs[pc] >> _r) & 1u)) {                                           \
      ok = false;                                                             \
      break;                                                                  \
    }                                                                         \
  } while (0)
#define FK_SET_INT(r)                                                         \
  do {                                                                        \
    uint32_t _r = (uint32_t)(r);                                              \
    if (_r >= nregs) {                                                        \
      ok = false;                                                             \
      break;                                                                  \
    }                                                                         \
    out_def |= 1ull << _r;                                                    \
    out_bool &= ~(1ull << _r);                                                \
  } while (0)
#define FK_SET_BOOL(r)                                                        \
  do {                                                                        \
    uint32_t _r = (uint32_t)(r);                                              \
    if (_r >= nregs) {                                                        \
      ok = false;                                                             \
      break;                                                                  \
    }                                                                         \
    out_def |= 1ull << _r;                                                    \
    out_bool |= 1ull << _r;                                                   \
  } while (0)
#define FK_CLEAR(r)                                                           \
  do {                                                                        \
    uint32_t _r = (uint32_t)(r);                                              \
    if (_r < nregs) {                                                         \
      out_def &= ~(1ull << _r);                                               \
      out_bool &= ~(1ull << _r);                                              \
    }                                                                         \
  } while (0)

  for (uint32_t pc = 0; pc < bc_len && ok;) {
    const uint8_t *c = bc + pc;
    int len = bc_instr_len(c[0]);
    if (len <= 0 || pc + (uint32_t)len > bc_len) {
      ok = false;
      break;
    }
    if (!seen[pc]) {
      pc += (uint32_t)len;
      continue;
    }
    uint64_t out_def = defs[pc];
    uint64_t out_bool = bools[pc];
    uint8_t op = c[0];
    uint32_t targets[2];
    uint32_t nt = 0;
    switch ((TjOp)op) {
      case OP_CONST: {
        uint32_t ci = bc_u16(c + 2);
        if (ci >= p->nconsts || p->consts[ci * 2u + 1u] != UINT32_MAX) {
          ok = false;
          break;
        }
        uint32_t v = p->consts[ci * 2u];
        FK_CLEAR(c[1]);
        if (tj_is_int(v)) {
          FK_SET_INT(c[1]);
        } else if (v == TJ_TRUE || v == TJ_FALSE) {
          FK_SET_BOOL(c[1]);
        } else {
          ok = false;
        }
        break;
      }
      case OP_MOV: {
        uint32_t dst = c[1], src = c[2];
        if (dst >= nregs || src >= nregs) {
          ok = false;
          break;
        }
        FK_CLEAR(dst);
        if (!((may[pc] >> src) & 1u) && ((defs[pc] >> src) & 1u)) {
          out_def |= 1ull << dst;
          if ((bools[pc] >> src) & 1u) {
            out_bool |= 1ull << dst;
          }
        }
        break;
      }
      case OP_ADD:
      case OP_SUB:
      case OP_MUL:
      case OP_DIV:
      case OP_MOD: {
        FK_REQUIRE_INT(c[2]);
        FK_REQUIRE_INT(c[3]);
        if (!ok) break;
        FK_CLEAR(c[1]);
        FK_SET_INT(c[1]);
        break;
      }
      case OP_EQ:
      case OP_NE:
      case OP_LT:
      case OP_LE:
      case OP_GT:
      case OP_GE: {
        FK_REQUIRE_INT(c[2]);
        FK_REQUIRE_INT(c[3]);
        if (!ok) break;
        FK_CLEAR(c[1]);
        FK_SET_BOOL(c[1]);
        break;
      }
      case OP_NEG: {
        FK_REQUIRE_INT(c[2]);
        if (!ok) break;
        FK_CLEAR(c[1]);
        FK_SET_INT(c[1]);
        break;
      }
      case OP_NOT: {
        FK_REQUIRE_VAL(c[2]);
        if (!ok) break;
        FK_CLEAR(c[1]);
        FK_SET_BOOL(c[1]);
        break;
      }
      case OP_GETIDX: {
        uint32_t dst = c[1], arr = c[2], idx = c[3];
        if (arr >= nregs || !((may[pc] >> arr) & 1u)) {
          ok = false;
          break;
        }
        FK_REQUIRE_INT(idx);
        if (!ok) break;
        FK_CLEAR(dst);
        FK_SET_INT(dst);
        break;
      }
      case OP_SETIDX: {
        uint32_t arr = c[1], idx = c[2], val = c[3];
        if (arr >= nregs || !((may[pc] >> arr) & 1u)) {
          ok = false;
          break;
        }
        FK_REQUIRE_INT(idx);
        FK_REQUIRE_INT(val);
        break;
      }
      case OP_CALL: {
        uint32_t dst = c[1], base = c[2], argc = c[3];
        if (base >= nregs || !((may[pc] >> base) & 1u) ||
            argc != fn->arity) {
          ok = false;
          break;
        }
        for (uint32_t i = 1; i < argc && ok; i++) {
          FK_REQUIRE_INT(base + i);
        }
        if (!ok) break;
        FK_CLEAR(dst);
        FK_SET_INT(dst);
        break;
      }
      case OP_JZ:
      case OP_JNZ: {
        FK_REQUIRE_VAL(c[1]);
        if (!ok) break;
        int32_t t = 0;
        if (!bc_branch_info(c, pc, &t) || t <= (int32_t)pc ||
            (uint32_t)t >= bc_len) {
          ok = false;
          break;
        }
        targets[nt++] = (uint32_t)t;
        if (pc + (uint32_t)len < bc_len) {
          targets[nt++] = pc + (uint32_t)len;
        }
        break;
      }
      case OP_JMP: {
        int32_t t = 0;
        if (!bc_branch_info(c, pc, &t) || t <= (int32_t)pc ||
            (uint32_t)t >= bc_len) {
          ok = false;
          break;
        }
        targets[nt++] = (uint32_t)t;
        break;
      }
      case OP_RET: {
        FK_REQUIRE_INT(c[1]);
        break;
      }
      case OP_RETNIL:
        ok = false;
        break;
      default:
        ok = false;
        break;
    }
    if (!ok) {
      break;
    }
    if (op != OP_RET && op != OP_RETNIL) {
      if (op != OP_JMP && pc + (uint32_t)len < bc_len &&
          op != OP_JZ && op != OP_JNZ) {
        targets[nt++] = pc + (uint32_t)len;
      }
      for (uint32_t i = 0; i < nt; i++) {
        uint32_t t = targets[i];
        if (t >= bc_len) {
          continue;
        }
        if (!seen[t]) {
          defs[t] = out_def;
          bools[t] = out_bool;
          seen[t] = 1;
        } else {
          uint64_t common = defs[t] & out_def;
          uint64_t mismatch = (bools[t] ^ out_bool) & common;
          common &= ~mismatch;
          defs[t] = common;
          bools[t] = bools[t] & common;
        }
      }
    }
    pc += (uint32_t)len;
  }
#undef FK_REQUIRE_INT
#undef FK_REQUIRE_VAL
#undef FK_SET_INT
#undef FK_SET_BOOL
#undef FK_CLEAR
  if (ok) {
    e->fast_unboxed_wrap =
        malloc(((size_t)bc_len + 1u) * sizeof(uint64_t));
    e->fast_unboxed_bool =
        malloc(((size_t)bc_len + 1u) * sizeof(uint64_t));
    if (!e->fast_unboxed_wrap || !e->fast_unboxed_bool) {
      free(e->fast_unboxed_wrap);
      free(e->fast_unboxed_bool);
      e->fast_unboxed_wrap = NULL;
      e->fast_unboxed_bool = NULL;
      ok = false;
    } else {
      for (uint32_t i = 0; i <= bc_len; i++) {
        e->fast_unboxed_wrap[i] = may[i];
        e->fast_unboxed_bool[i] = (seen[i] && i < bc_len) ? bools[i] : 0u;
      }
    }
  }
  free(defs);
  free(bools);
  free(seen);
  return ok;
}

static uint64_t *fast_build_liveness(JE *e) {
  const uint8_t *bc = e->bc;
  uint32_t bc_len = e->bc_len;
  uint32_t nregs = e->fn->nregs;
  if (nregs == 0 || nregs > 64u || bc_len == 0) {
    return NULL;
  }
  uint32_t *pcs = malloc(((size_t)bc_len + 1u) * sizeof(uint32_t));
  uint64_t *live = calloc((size_t)bc_len + 1u, sizeof(uint64_t));
  if (!pcs || !live) {
    free(pcs);
    free(live);
    return NULL;
  }
  uint32_t n = 0;
  for (uint32_t pc = 0; pc < bc_len;) {
    int len = bc_instr_len(bc[pc]);
    if (len <= 0 || pc + (uint32_t)len > bc_len) {
      free(pcs);
      free(live);
      return NULL;
    }
    pcs[n++] = pc;
    pc += (uint32_t)len;
  }
  for (uint32_t i = n; i-- > 0;) {
    uint32_t pc = pcs[i];
    const uint8_t *c = bc + pc;
    uint32_t len = (uint32_t)bc_instr_len(c[0]);
    uint8_t op = c[0];
    uint64_t out = 0;
    if (op == OP_JMP || op == OP_JZ || op == OP_JNZ) {
      int32_t t = 0;
      if (bc_branch_info(c, pc, &t) && t > (int32_t)pc &&
          (uint32_t)t < bc_len) {
        out |= live[t];
      }
      if (op != OP_JMP && pc + len < bc_len) {
        out |= live[pc + len];
      }
    } else if (op != OP_RET && op != OP_RETNIL) {
      if (pc + len < bc_len) {
        out |= live[pc + len];
      }
    }
    uint64_t use = 0;
    for (uint32_t r = 0; r < nregs; r++) {
      if (bc_uses_reg(op, c, r)) {
        use |= 1ull << r;
      }
    }
    uint64_t def = 0;
    int d = bc_dst_reg(op, c);
    if (d >= 0 && (uint32_t)d < nregs) {
      def |= 1ull << d;
    }
    live[pc] = use | (out & ~def);
  }
  free(pcs);
  return live;
}

/*
 * Qualify a simple self-recursive raw-memory function for the dedicated
 * native fast entry: arguments in w0..w3, decoded raw base/len in
 * x22/w23, locals in a native stack slot array (x20), no per-recursion VM
 * frame.  All heap-capable values are restricted to the raw wrapper param
 * (forwarded unchanged as self-call arg0); every cold/error edge deopts to
 * the interpreter via a materialized VM frame.
 */
static bool fast_qualify(JE *e) {
  const TjFunc *fn = e->fn;
  const Program *p = e->vm->prog;
  const uint8_t *bc = e->bc;
  uint32_t bc_len = e->bc_len;
  if (!e->hoist_valid || e->hoist_param != 0 || !e->hoist_sites) {
    return false;
  }
  if (fn->arity == 0 || fn->arity > 4u ||
      fn->nregs < fn->arity || fn->nregs > 64u ||
      bc_len == 0 || bc_len > 8192u) {
    return false;
  }
  if (fn->flags & (F_CLOSURE | F_COROUTINE | F_DEFAULT_ARGS | F_VARIADIC)) {
    return false;
  }
  if (fn->reserved & (TJ_FUNC_PTHREAD | TJ_FUNC_META_FFI_CTOR |
                      TJ_FUNC_META_FFI_FN)) {
    return false;
  }
  uint8_t hi = e->hoist_kind & 0xF0u;
  uint32_t ek = e->hoist_kind & 0x0Fu;
  if (hi != TJ_FB_RAW_PTR_BASE && hi != TJ_FB_RAW_SLICE_BASE) {
    return false;
  }
  /* Keep results non-heap: small inline element kinds only. */
  if (!(ek == NUM_INT29 || ek == NUM_I8 || ek == NUM_I16 ||
        ek == NUM_U8 || ek == NUM_U16)) {
    return false;
  }
  uint8_t *targets = calloc((size_t)bc_len + 1u, 1u);
  uint64_t *may = calloc((size_t)bc_len + 1u, sizeof(uint64_t));
  if (!targets || !may) {
    free(targets);
    free(may);
    return false;
  }
  bool ok = true;
  uint32_t self_calls = 0;
  for (uint32_t pc = 0; pc < bc_len && ok;) {
    const uint8_t *c = bc + pc;
    uint8_t op = c[0];
    int len = bc_instr_len(op);
    if (len <= 0 || pc + (uint32_t)len > bc_len ||
        !fast_op_allowed(op)) {
      ok = false;
      break;
    }
    switch ((TjOp)op) {
      case OP_JMP:
      case OP_JZ:
      case OP_JNZ: {
        int32_t t = 0;
        if (!bc_branch_info(c, pc, &t) || t <= (int32_t)pc ||
            (uint32_t)t >= bc_len) {
          ok = false;
        } else {
          targets[t] = 1;
        }
        break;
      }
      case OP_CONST: {
        uint32_t ci = bc_u16(c + 2);
        if (ci >= p->nconsts || p->consts[ci * 2u + 1u] != UINT32_MAX) {
          ok = false;
        }
        break;
      }
      case OP_GETIDX:
      case OP_SETIDX:
        if (!e->hoist_sites[pc]) {
          ok = false;
        }
        break;
      case OP_CALL: {
        uint32_t callee = bc_u16(c + 4);
        if (callee != e->fid || c[3] != fn->arity) {
          ok = false;
        } else {
          self_calls++;
        }
        break;
      }
      default:
        break;
    }
    pc += (uint32_t)len;
  }
  if (!ok || self_calls == 0) {
    free(targets);
    free(may);
    return false;
  }
  /* Linear must-alias pass: every self-call must forward arg0 unchanged. */
  int8_t origin[64];
  for (uint32_t i = 0; i < 64u; i++) {
    origin[i] = (i == 0) ? 0 : -1;
  }
  for (uint32_t pc = 0; pc < bc_len && ok;) {
    const uint8_t *c = bc + pc;
    uint8_t op = c[0];
    int len = bc_instr_len(op);
    if (targets[pc]) {
      for (uint32_t i = 1; i < fn->nregs; i++) {
        origin[i] = -1;
      }
    }
    if (op == OP_MOV) {
      uint32_t dst = c[1], src = c[2];
      if (dst < fn->nregs && src < fn->nregs) {
        origin[dst] = origin[src];
      }
    } else {
      if (op == OP_CALL) {
        uint32_t base = c[2], argc = c[3];
        if (base >= fn->nregs || origin[base] != 0 ||
            argc > fn->nregs - base) {
          ok = false;
        }
      }
      int dst = bc_dst_reg(op, c);
      if (dst >= 0 && (uint32_t)dst < fn->nregs && dst < 64) {
        origin[dst] = -1;
      }
      if (op == OP_JZ || op == OP_JNZ) {
        for (uint32_t i = 1; i < fn->nregs; i++) {
          origin[i] = -1;
        }
      }
    }
    pc += (uint32_t)len;
  }
  if (!ok) {
    free(targets);
    free(may);
    return false;
  }
  e->fast_skip_nilfill = fast_nilfill_elidable(e);
  /*
   * Forward may-alias dataflow (DAG: all branches are forward).  A register
   * that may hold the raw wrapper may only be moved, used as an array base
   * at a hoisted site, or forwarded as self-call arg0.
   */
  may[0] = 1ull;
  for (uint32_t pc = 0; pc < bc_len && ok;) {
    const uint8_t *c = bc + pc;
    uint8_t op = c[0];
    int len = bc_instr_len(op);
    uint64_t in = may[pc];
    uint64_t out = in;
    int dst = bc_dst_reg(op, c);
    if (dst >= 0 && (uint32_t)dst < fn->nregs) {
      out &= ~(1ull << (uint32_t)dst);
    }
    switch ((TjOp)op) {
      case OP_MOV: {
        uint32_t src = c[2];
        if (src < fn->nregs && (in & (1ull << src))) {
          out |= 1ull << c[1];
        }
        break;
      }
      case OP_CONST:
      case OP_KEY:
        break;
      case OP_GETIDX:
        if (in & (1ull << c[3])) {
          ok = false;
        }
        break;
      case OP_SETIDX:
        if (in & ((1ull << c[2]) | (1ull << c[3]))) {
          ok = false;
        }
        break;
      case OP_CALL: {
        uint32_t base = c[2], argc = c[3];
        if (!(in & (1ull << base))) {
          ok = false;
        }
        for (uint32_t i = 1; i < argc && ok; i++) {
          if (base + i < fn->nregs &&
              (in & (1ull << (base + i)))) {
            ok = false;
          }
        }
        break;
      }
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
        if (in & ((1ull << c[2]) | (1ull << c[3]))) {
          ok = false;
        }
        break;
      case OP_NEG:
      case OP_NOT:
        if (in & (1ull << c[2])) {
          ok = false;
        }
        break;
      case OP_RET:
        if (in & (1ull << c[1])) {
          ok = false;
        }
        break;
      case OP_JZ:
      case OP_JNZ:
        if (in & (1ull << c[1])) {
          ok = false;
        }
        break;
      case OP_JMP:
      case OP_RETNIL:
        break;
      default:
        ok = false;
        break;
    }
    if (!ok) {
      break;
    }
    if (op == OP_JMP) {
      int32_t t = 0;
      (void)bc_branch_info(c, pc, &t);
      may[t] |= out;
    } else if (op == OP_JZ || op == OP_JNZ) {
      int32_t t = 0;
      (void)bc_branch_info(c, pc, &t);
      may[t] |= out;
      if (pc + (uint32_t)len < bc_len) {
        may[pc + (uint32_t)len] |= out;
      }
    } else if (op != OP_RET && op != OP_RETNIL) {
      if (pc + (uint32_t)len < bc_len) {
        may[pc + (uint32_t)len] |= out;
      }
    }
    pc += (uint32_t)len;
  }
  if (ok && ek == NUM_INT29) {
    e->fast_unboxed = fast_analyze_unboxed(e, may);
    if (e->fast_unboxed) {
      e->fast_targets = malloc((size_t)bc_len + 1u);
      e->fast_live = fast_build_liveness(e);
      if (e->fast_targets && e->fast_live) {
        memcpy(e->fast_targets, targets, (size_t)bc_len + 1u);
        e->fast_skip_nilfill = true;
      } else {
        e->fast_unboxed = false;
        free(e->fast_unboxed_wrap);
        free(e->fast_unboxed_bool);
        free(e->fast_targets);
        free(e->fast_live);
        e->fast_unboxed_wrap = NULL;
        e->fast_unboxed_bool = NULL;
        e->fast_targets = NULL;
        e->fast_live = NULL;
      }
    }
  }
  free(targets);
  free(may);
  return ok;
}

/*
 * Tiny leaf function inlining: identity (return arg / MOV+RET) and constant
 * functions (CONST+RET) are lowered directly at the call site, avoiding the
 * native call/frame setup entirely.
 */
static int jit_leaf_inline(VM *vm, uint32_t fid, uint32_t *arg_out,
                           uint32_t *const_out) {
  if (fid >= vm->prog->nfuncs) {
    return 0;
  }
  TjFunc *fn = &vm->prog->funcs[fid];
  if (fn->arity > 4u ||
      (fn->flags & (F_CLOSURE | F_DEFAULT_ARGS | F_VARIADIC |
                    F_COROUTINE)) ||
      (fn->reserved & (TJ_FUNC_PTHREAD | TJ_FUNC_META_FFI_CTOR |
                       TJ_FUNC_META_FFI_FN))) {
    return 0;
  }
  const uint8_t *bc = vm->prog->code + fn->code_off;
  uint32_t n = fn->code_len;
  if (n == 1u && bc[0] == OP_RETNIL) {
    return 3;
  }
  if (n > 1u && bc[n - 1u] == OP_RETNIL) {
    n--;
  }
  if (n == 2u && bc[0] == OP_RET) {
    uint32_t r = bc[1];
    if (r < fn->arity) {
      *arg_out = r;
      return 1;
    }
    return 0;
  }
  if (n == 5u && bc[0] == OP_MOV && bc[3] == OP_RET) {
    uint32_t dst = bc[1], src = bc[2], r = bc[4];
    if (dst == r && src < fn->arity) {
      *arg_out = src;
      return 1;
    }
  }
  if (n == 6u && bc[0] == OP_CONST && bc[4] == OP_RET) {
    uint32_t dst = bc[1], ci = (uint32_t)bc[2] | ((uint32_t)bc[3] << 8);
    uint32_t r = bc[5];
    if (dst == r && ci < vm->prog->nconsts) {
      *const_out = ci;
      return 2;
    }
  }
  return 0;
}

#if 0
static bool bit_test_mask(const uint64_t m[4], uint32_t r) {
  return ((m[r >> 6] >> (r & 63u)) & 1u) != 0;
}

static bool reads_all_written(const uint64_t m[4], uint32_t base,
                              uint32_t count, uint32_t nregs) {
  if (base > nregs || count > nregs - base) {
    return false;
  }
  for (uint32_t i = 0; i < count; i++) {
    if (!bit_test_mask(m, base + i)) {
      return false;
    }
  }
  return true;
}

#endif

/*
 * Frame nil-fill elision is intentionally disabled: leaving callee slots
 * uninitialized below vm->sp lets stale heap references survive as GC roots.
 * Callers still use the paired STP nil-fill fast path, which halves the
 * stores without weakening root safety.  The old definite-assignment pass is
 * kept below for reference only.
 */
static bool jit_func_skip_nilfill(VM *vm, uint32_t fid) {
  (void)vm;
  (void)fid;
  return false;
}

#if 0
static bool jit_func_skip_nilfill_analysis(VM *vm, uint32_t fid) {
  if (fid >= vm->prog->nfuncs) {
    return false;
  }
  TjFunc *fn = &vm->prog->funcs[fid];
  if (fn->reserved & TJ_FUNC_NO_NILFILL) {
    return true;
  }
  if (fn->nregs == 0 || fn->nregs > 255u ||
      (fn->flags & (F_CLOSURE | F_DEFAULT_ARGS | F_VARIADIC)) ||
      (fn->reserved & (TJ_FUNC_PTHREAD | TJ_FUNC_META_FFI_CTOR |
                       TJ_FUNC_META_FFI_FN))) {
    return false;
  }
  const uint8_t *bc = vm->prog->code + fn->code_off;
  uint32_t bc_len = fn->code_len;
  if (!bc_len) {
    return false;
  }
  uint64_t *in = malloc((size_t)bc_len * 4u * sizeof(uint64_t));
  if (!in) {
    return false;
  }
  for (uint64_t i = 0; i < (uint64_t)bc_len * 4u; i++) {
    in[i] = UINT64_MAX;
  }
  uint64_t argmask[4] = {0, 0, 0, 0};
  for (uint32_t r = 0; r < fn->arity && r < 256u; r++) {
    argmask[r >> 6] |= 1ull << (r & 63u);
  }
  for (uint32_t w = 0; w < 4; w++) {
    in[w] = argmask[w];
  }
  bool ok = true;
  bool changed = true;
  uint32_t guard = 0;
  while (changed && ok && guard++ < 4096u) {
    changed = false;
    for (uint32_t pc = 0; pc < bc_len && ok;) {
      const uint8_t *c = bc + pc;
      int len = bc_instr_len(c[0]);
      if (len <= 0 || pc + (uint32_t)len > bc_len) {
        ok = false;
        break;
      }
      uint64_t curm[4];
      for (uint32_t w = 0; w < 4; w++) {
        curm[w] = in[(size_t)pc * 4u + w];
      }
      int dst = -1;
      bool check_base = false;
      uint32_t base = 0, count = 0;
      switch ((TjOp)c[0]) {
        case OP_CONST:
        case OP_KEY:
        case OP_GETGLOBAL:
          dst = c[1];
          break;
        case OP_MOV:
        case OP_NEG:
        case OP_NOT:
          if (!bit_test_mask(curm, c[2])) ok = false;
          dst = c[1];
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
        case OP_GE:
          if (!bit_test_mask(curm, c[2]) ||
              !bit_test_mask(curm, c[3])) {
            ok = false;
          }
          dst = c[1];
          break;
        case OP_JMP:
          break;
        case OP_JZ:
        case OP_JNZ:
          if (!bit_test_mask(curm, c[1])) ok = false;
          break;
        case OP_CALL:
          check_base = true;
          base = c[2];
          count = c[3];
          dst = c[1];
          break;
        case OP_CALLV:
          if (!bit_test_mask(curm, c[2])) ok = false;
          check_base = true;
          base = c[3];
          count = c[4];
          dst = c[1];
          break;
        case OP_CALLVA:
          if (!bit_test_mask(curm, c[2]) ||
              !bit_test_mask(curm, c[3])) {
            ok = false;
          }
          dst = c[1];
          break;
        case OP_ARRAY:
          check_base = true;
          base = c[2];
          count = c[3];
          dst = c[1];
          break;
        case OP_OBJ:
          check_base = true;
          base = c[2];
          count = (uint32_t)c[3] * 2u;
          dst = c[1];
          break;
        case OP_GETIDX:
          if (!bit_test_mask(curm, c[2]) ||
              !bit_test_mask(curm, c[3])) {
            ok = false;
          }
          dst = c[1];
          break;
        case OP_SETIDX:
          if (!bit_test_mask(curm, c[1]) ||
              !bit_test_mask(curm, c[2]) ||
              !bit_test_mask(curm, c[3])) {
            ok = false;
          }
          break;
        case OP_GETPROP:
          if (!bit_test_mask(curm, c[2])) ok = false;
          dst = c[1];
          break;
        case OP_SETPROP:
          if (!bit_test_mask(curm, c[1]) ||
              !bit_test_mask(curm, c[2])) {
            ok = false;
          }
          break;
        case OP_CLOSURE:
          check_base = true;
          base = c[2];
          count = c[3];
          dst = c[1];
          break;
        case OP_ASM:
          check_base = true;
          base = c[2];
          count = c[3];
          dst = c[1];
          break;
        case OP_RET:
          if (!bit_test_mask(curm, c[1])) ok = false;
          break;
        case OP_RETNIL:
          break;
        case OP_GETEXC:
          dst = c[1];
          break;
        case OP_THROW:
          if (!bit_test_mask(curm, c[1])) ok = false;
          break;
        default:
          ok = false;
          break;
      }
      if (!ok) {
        break;
      }
      if (check_base &&
          !reads_all_written(curm, base, count, fn->nregs)) {
        ok = false;
        break;
      }
      uint64_t out[4] = {curm[0], curm[1], curm[2], curm[3]};
      if (dst >= 0 && (uint32_t)dst < fn->nregs) {
        out[dst >> 6] |= 1ull << (dst & 63u);
      }
      TjOp op = (TjOp)c[0];
      if (op == OP_JMP || op == OP_JZ || op == OP_JNZ) {
        int32_t t = 0;
        if (!bc_branch_info(c, pc, &t) || t < 0 ||
            (uint32_t)t > bc_len) {
          ok = false;
          break;
        }
        uint32_t targets[2];
        uint32_t ntargets = 0;
        if ((uint32_t)t < bc_len) {
          targets[ntargets++] = (uint32_t)t;
        }
        if (op != OP_JMP && pc + (uint32_t)len < bc_len) {
          targets[ntargets++] = pc + (uint32_t)len;
        }
        for (uint32_t ti = 0; ti < ntargets; ti++) {
          uint32_t tp = targets[ti];
          bool diff = false;
          for (uint32_t w = 0; w < 4; w++) {
            uint64_t nv = in[(size_t)tp * 4u + w] & out[w];
            if (nv != in[(size_t)tp * 4u + w]) {
              in[(size_t)tp * 4u + w] = nv;
              diff = true;
            }
          }
          if (diff) {
            changed = true;
          }
        }
      } else if (op != OP_RET && op != OP_RETNIL && op != OP_THROW) {
        uint32_t tp = pc + (uint32_t)len;
        if (tp < bc_len) {
          bool diff = false;
          for (uint32_t w = 0; w < 4; w++) {
            uint64_t nv = in[(size_t)tp * 4u + w] & out[w];
            if (nv != in[(size_t)tp * 4u + w]) {
              in[(size_t)tp * 4u + w] = nv;
              diff = true;
            }
          }
          if (diff) {
            changed = true;
          }
        }
      }
      pc += (uint32_t)len;
    }
  }
  free(in);
  if (ok) {
    fn->reserved |= TJ_FUNC_NO_NILFILL;
  }
  return ok;
}
#endif

static bool loop_site_push(LoopSpec *ls, uint32_t pc, uint8_t root,
                           uint8_t kind) {
  if (ls->nsites == ls->cap_sites) {
    uint32_t nc = ls->cap_sites ? ls->cap_sites * 2u : 8u;
    LoopSite *ns = realloc(ls->sites, (size_t)nc * sizeof(LoopSite));
    if (!ns) {
      return false;
    }
    ls->sites = ns;
    ls->cap_sites = nc;
  }
  LoopSite *s = &ls->sites[ls->nsites++];
  s->pc = pc;
  s->root = root;
  s->meta = 0;
  s->kind = kind;
  return true;
}

typedef struct {
  uint32_t header;
  uint32_t end_pc;
} LoopCand;

typedef struct {
  uint32_t start;
  uint32_t end;
  uint32_t last_pc;
  uint8_t last_op;
  uint8_t nsucc;
  uint32_t succ[2];
} LoopBlk;

static bool loop_analyze_candidate(JE *e, const uint8_t *bc, uint32_t bc_len,
                                   const uint8_t *leader,
                                   const uint32_t *blk_start,
                                   const uint8_t *fb, uint32_t header,
                                   uint32_t end_pc, LoopSpec *out) {
  if (header >= end_pc || end_pc > bc_len || !fb) {
    return false;
  }
  memset(out, 0, sizeof(*out));
  out->header = header;
  out->end_pc = end_pc;
  uint8_t written[256];
  memset(written, 0, sizeof(written));

  /* First pass: verify allowed opcodes, collect sites and written regs. */
  uint32_t pc = header;
  while (pc < end_pc) {
    const uint8_t *c = bc + pc;
    int len = bc_instr_len(c[0]);
    if (len <= 0 || pc + (uint32_t)len > end_pc) {
      goto fail;
    }
    switch ((TjOp)c[0]) {
      case OP_CONST:
      case OP_KEY:
      case OP_MOV:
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
      case OP_NEG:
      case OP_NOT:
        if ((uint32_t)c[1] >= e->fn->nregs) {
          goto fail;
        }
        written[c[1]] = 1;
        break;
      case OP_JMP:
      case OP_JZ:
      case OP_JNZ:
        break;
      case OP_GETIDX: {
        uint32_t dst = c[1], arr = c[2], idx = c[3];
        if (dst >= e->fn->nregs || arr >= e->fn->nregs ||
            idx >= e->fn->nregs) {
          goto fail;
        }
        written[dst] = 1;
        uint8_t kv = fb[pc];
        if (!fb_loop_kind_supported(kv)) {
          goto fail;
        }
        uint8_t norm_kind = fb_loop_kind_normalize(kv);
        if (!loop_site_push(out, pc, (uint8_t)arr, norm_kind)) {
          goto fail;
        }
        break;
      }
      case OP_SETIDX: {
        uint32_t arr = c[1], idx = c[2], val = c[3];
        if (arr >= e->fn->nregs || idx >= e->fn->nregs ||
            val >= e->fn->nregs) {
          goto fail;
        }
        uint8_t kv = fb[pc];
        if (!fb_loop_kind_supported(kv)) {
          goto fail;
        }
        uint8_t norm_kind = fb_loop_kind_normalize(kv);
        if (!loop_site_push(out, pc, (uint8_t)arr, norm_kind)) {
          goto fail;
        }
        break;
      }
      default:
        goto fail;
    }
    pc += (uint32_t)len;
  }
  if (out->nsites == 0) {
    goto fail;
  }

  /* Second pass: resolve loop-invariant array roots and build meta guards. */
  for (uint32_t si = 0; si < out->nsites; si++) {
    LoopSite *site = &out->sites[si];
    const uint8_t *c = bc + site->pc;
    uint32_t arr_reg = (c[0] == OP_GETIDX) ? c[2] : c[1];
    uint32_t bstart = blk_start[site->pc];
    uint8_t alias[256];
    for (uint32_t i = 0; i < 256u; i++) {
      alias[i] = (uint8_t)i;
    }
    for (uint32_t q = bstart; q < site->pc;) {
      const uint8_t *qc = bc + q;
      int qlen = bc_instr_len(qc[0]);
      if (qlen <= 0 || q + (uint32_t)qlen > site->pc) {
        goto fail;
      }
      if (qc[0] == OP_MOV) {
        alias[qc[1]] = alias[qc[2]];
      } else if (qc[0] == OP_CONST || qc[0] == OP_KEY ||
                 (qc[0] >= OP_ADD && qc[0] <= OP_GE) ||
                 qc[0] == OP_NEG || qc[0] == OP_NOT ||
                 qc[0] == OP_GETIDX) {
        alias[qc[1]] = 0xFFu;
      }
      q += (uint32_t)qlen;
    }
    uint8_t root = alias[arr_reg];
    if (root == 0xFFu || root >= e->fn->nregs || written[root]) {
      goto fail;
    }
    int mi = -1;
    for (uint8_t m = 0; m < out->nmeta; m++) {
      if (out->meta[m].root == root) {
        if (out->meta[m].kind != site->kind) {
          goto fail;
        }
        mi = m;
        break;
      }
    }
    if (mi < 0) {
      if (out->nmeta >= 4) {
        goto fail;
      }
      mi = out->nmeta++;
      out->meta[mi].root = root;
      out->meta[mi].kind = site->kind;
    }
    site->root = root;
    site->meta = (uint8_t)mi;
  }
  (void)leader;
  return true;

fail:
  free(out->sites);
  memset(out, 0, sizeof(*out));
  return false;
}

static void analyze_loops(JE *e) {
  const uint8_t *bc = e->bc;
  uint32_t bc_len = e->bc_len;
  if (bc_len == 0) {
    return;
  }
  uint8_t *fb = tj_vm_feedback(e->vm, e->fid, false);
  if (!fb) {
    return;
  }
  uint8_t *leader = calloc((size_t)bc_len + 1u, 1u);
  uint32_t *blk_start = malloc(((size_t)bc_len + 1u) * sizeof(uint32_t));
  if (!leader || !blk_start) {
    free(leader);
    free(blk_start);
    return;
  }
  leader[0] = 1;
  leader[bc_len] = 1;
  uint32_t pc = 0;
  bool valid = true;
  while (pc < bc_len) {
    const uint8_t *c = bc + pc;
    int len = bc_instr_len(c[0]);
    if (len <= 0 || pc + (uint32_t)len > bc_len) {
      valid = false;
      break;
    }
    if ((TjOp)c[0] == OP_JMP || (TjOp)c[0] == OP_JZ ||
        (TjOp)c[0] == OP_JNZ) {
      int32_t target = 0;
      if (!bc_branch_info(c, pc, &target) || target < 0 ||
          (uint32_t)target > bc_len) {
        valid = false;
        break;
      }
      leader[target] = 1;
      leader[pc + (uint32_t)len] = 1;
    } else if ((TjOp)c[0] == OP_RET || (TjOp)c[0] == OP_RETNIL) {
      leader[pc + (uint32_t)len] = 1;
    }
    pc += (uint32_t)len;
  }
  if (!valid) {
    free(leader);
    free(blk_start);
    return;
  }

  uint32_t nblk = 0;
  for (uint32_t p = 0; p < bc_len;) {
    if (!leader[p]) {
      p++;
      continue;
    }
    uint32_t end = p + 1u;
    while (end < bc_len && !leader[end]) {
      end++;
    }
    nblk++;
    p = end;
  }
  LoopBlk *blks = calloc(nblk ? nblk : 1u, sizeof(LoopBlk));
  uint32_t *blk_id_of_leader =
      malloc(((size_t)bc_len + 1u) * sizeof(uint32_t));
  if (!blks || !blk_id_of_leader) {
    free(leader);
    free(blk_start);
    free(blks);
    free(blk_id_of_leader);
    return;
  }
  for (uint32_t i = 0; i <= bc_len; i++) {
    blk_id_of_leader[i] = UINT32_MAX;
  }
  uint32_t bi = 0;
  for (uint32_t p = 0; p < bc_len;) {
    if (!leader[p]) {
      p++;
      continue;
    }
    uint32_t end = p + 1u;
    while (end < bc_len && !leader[end]) {
      end++;
    }
    blk_id_of_leader[p] = bi;
    for (uint32_t q = p; q < end; q++) {
      blk_start[q] = p;
    }
    blks[bi].start = p;
    blks[bi].end = end;
    uint32_t q = p;
    while (q < end) {
      int len = bc_instr_len(bc[q]);
      if (len <= 0 || q + (uint32_t)len > end) {
        valid = false;
        break;
      }
      blks[bi].last_pc = q;
      blks[bi].last_op = bc[q];
      q += (uint32_t)len;
    }
    if (!valid) {
      break;
    }
    bi++;
    p = end;
  }
  if (valid) {
    for (uint32_t i = 0; i < nblk; i++) {
      LoopBlk *b = &blks[i];
      b->nsucc = 0;
      uint8_t op = b->last_op;
      if (op == OP_JMP || op == OP_JZ || op == OP_JNZ) {
        int32_t target = 0;
        if (!bc_branch_info(bc + b->last_pc, b->last_pc, &target) ||
            target < 0 || (uint32_t)target > bc_len ||
            blk_id_of_leader[target] == UINT32_MAX) {
          valid = false;
          break;
        }
        b->succ[b->nsucc++] = blk_id_of_leader[target];
        if (op != OP_JMP && b->end < bc_len &&
            blk_id_of_leader[b->end] != UINT32_MAX) {
          b->succ[b->nsucc++] = blk_id_of_leader[b->end];
        }
      } else if (op != OP_RET && op != OP_RETNIL && b->end < bc_len) {
        if (blk_id_of_leader[b->end] != UINT32_MAX) {
          b->succ[b->nsucc++] = blk_id_of_leader[b->end];
        }
      }
    }
  }

  LoopCand *cands = NULL;
  uint32_t ncand = 0, capcand = 0;
  if (valid) {
    for (uint32_t i = 0; i < nblk; i++) {
      LoopBlk *b = &blks[i];
      uint8_t op = b->last_op;
      if (op != OP_JMP && op != OP_JZ && op != OP_JNZ) {
        continue;
      }
      int32_t target = 0;
      if (!bc_branch_info(bc + b->last_pc, b->last_pc, &target) ||
          target < 0 || target > (int32_t)b->last_pc) {
        continue;
      }
      uint32_t header = (uint32_t)target;
      uint32_t end_pc = b->end;
      bool found = false;
      for (uint32_t ci = 0; ci < ncand; ci++) {
        if (cands[ci].header == header) {
          if (end_pc > cands[ci].end_pc) {
            cands[ci].end_pc = end_pc;
          }
          found = true;
          break;
        }
      }
      if (!found) {
        if (ncand == capcand) {
          uint32_t ncap = capcand ? capcand * 2u : 8u;
          LoopCand *nc =
              realloc(cands, (size_t)ncap * sizeof(LoopCand));
          if (!nc) {
            valid = false;
            break;
          }
          cands = nc;
          capcand = ncap;
        }
        cands[ncand].header = header;
        cands[ncand].end_pc = end_pc;
        ncand++;
      }
    }
  }

  /* Outer (larger) loops first so an outer specialization subsumes inner. */
  for (uint32_t i = 0; i < ncand; i++) {
    for (uint32_t j = i + 1; j < ncand; j++) {
      uint32_t si = cands[i].end_pc - cands[i].header;
      uint32_t sj = cands[j].end_pc - cands[j].header;
      if (sj > si) {
        LoopCand tmp = cands[i];
        cands[i] = cands[j];
        cands[j] = tmp;
      }
    }
  }

  if (valid) {
    for (uint32_t ci = 0; ci < ncand; ci++) {
      uint32_t header = cands[ci].header;
      uint32_t end_pc = cands[ci].end_pc;
      if (header >= end_pc || end_pc > bc_len) {
        continue;
      }
      bool covered = false;
      for (uint32_t li = 0; li < e->nloops; li++) {
        LoopSpec *ls = &e->loops[li];
        if (header >= ls->header && end_pc <= ls->end_pc) {
          covered = true;
          break;
        }
      }
      if (covered) {
        continue;
      }
      /* Reject any branch entering the middle of the loop from outside. */
      bool bad_entry = false;
      for (uint32_t q = 0; q < bc_len;) {
        int len = bc_instr_len(bc[q]);
        if (len <= 0) {
          break;
        }
        uint8_t op = bc[q];
        if ((op == OP_JMP || op == OP_JZ || op == OP_JNZ) &&
            !(q >= header && q < end_pc)) {
          int32_t t = 0;
          if (bc_branch_info(bc + q, q, &t) && t > (int32_t)header &&
              t < (int32_t)end_pc) {
            bad_entry = true;
            break;
          }
        }
        q += (uint32_t)len;
      }
      if (bad_entry) {
        continue;
      }
      LoopSpec spec;
      if (!loop_analyze_candidate(e, bc, bc_len, leader, blk_start, fb,
                                  header, end_pc, &spec)) {
        continue;
      }
      if (e->nloops == e->cap_loops) {
        uint32_t nc = e->cap_loops ? e->cap_loops * 2u : 4u;
        LoopSpec *nl = realloc(e->loops, (size_t)nc * sizeof(LoopSpec));
        if (!nl) {
          free(spec.sites);
          break;
        }
        e->loops = nl;
        e->cap_loops = nc;
      }
      e->loops[e->nloops++] = spec;
    }
  }
  free(leader);
  free(blk_start);
  free(blks);
  free(blk_id_of_leader);
  free(cands);
}

/* ========================================================================= */
/* Guarded f64 loop promotion (native double shadow slots)                   */
/* ========================================================================= */

#define FL_LIVE_WORDS 4u
#define FL_TM_F64 1u
#define FL_TM_INT 2u
#define FL_TM_OTHER 4u
#define FL_TM_NUM (FL_TM_F64 | FL_TM_INT)
#define FL_TM_ANY (FL_TM_F64 | FL_TM_INT | FL_TM_OTHER)
#define FL_MAX_SHADOW 32u
#define FL_DREG_COUNT 8u

typedef struct {
  uint64_t w[FL_LIVE_WORDS];
} FLiveBits;

static void flb_set(FLiveBits *b, uint32_t slot) {
  b->w[slot >> 6] |= 1ull << (slot & 63u);
}

static bool flb_test(const FLiveBits *b, uint32_t slot) {
  return (b->w[slot >> 6] & (1ull << (slot & 63u))) != 0;
}

static void flb_or(FLiveBits *dst, const FLiveBits *src) {
  for (uint32_t i = 0; i < FL_LIVE_WORDS; i++) {
    dst->w[i] |= src->w[i];
  }
}

static bool flb_eq(const FLiveBits *a, const FLiveBits *b) {
  for (uint32_t i = 0; i < FL_LIVE_WORDS; i++) {
    if (a->w[i] != b->w[i]) {
      return false;
    }
  }
  return true;
}

typedef struct {
  uint32_t pc;
  uint8_t len;
} FInstr;

typedef struct {
  uint32_t nins;
  FInstr *ins;
  uint32_t *idx_of_pc;
  FLiveBits *live_in;
  FLiveBits *live_out;
} FLiveness;

static void fliveness_free(FLiveness *lv) {
  free(lv->ins);
  free(lv->idx_of_pc);
  free(lv->live_in);
  free(lv->live_out);
  memset(lv, 0, sizeof(*lv));
}

static bool fl_use_def(const uint8_t *c, uint32_t nregs, FLiveBits *use,
                       FLiveBits *def) {
  memset(use, 0, sizeof(*use));
  memset(def, 0, sizeof(*def));
  uint8_t op = c[0];
#define FL_USE(r)                                                             \
  do {                                                                        \
    uint32_t _r = (r);                                                        \
    if (_r >= nregs) return false;                                            \
    flb_set(use, _r);                                                         \
  } while (0)
#define FL_DEF(r)                                                             \
  do {                                                                        \
    uint32_t _r = (r);                                                        \
    if (_r >= nregs) return false;                                            \
    flb_set(def, _r);                                                         \
  } while (0)
  switch ((TjOp)op) {
    case OP_CONST:
    case OP_KEY:
    case OP_GETCAP:
    case OP_GETGLOBAL:
      FL_DEF(c[1]);
      return true;
    case OP_MOV:
    case OP_NEG:
    case OP_NOT:
      FL_USE(c[2]);
      FL_DEF(c[1]);
      return true;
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
      FL_USE(c[2]);
      FL_USE(c[3]);
      FL_DEF(c[1]);
      return true;
    case OP_JMP:
      return true;
    case OP_JZ:
    case OP_JNZ:
      FL_USE(c[1]);
      return true;
    case OP_CALL: {
      uint32_t base = c[2];
      uint32_t argc = c[3];
      for (uint32_t i = 0; i < argc; i++) FL_USE(base + i);
      FL_DEF(c[1]);
      return true;
    }
    case OP_CALLV: {
      uint32_t base = c[3];
      uint32_t argc = c[4];
      FL_USE(c[2]);
      for (uint32_t i = 0; i < argc; i++) FL_USE(base + i);
      FL_DEF(c[1]);
      return true;
    }
    case OP_CALLVA:
      FL_USE(c[2]);
      FL_USE(c[3]);
      FL_DEF(c[1]);
      return true;
    case OP_ARRAY: {
      uint32_t base = c[2];
      uint32_t count = c[3];
      for (uint32_t i = 0; i < count; i++) FL_USE(base + i);
      FL_DEF(c[1]);
      return true;
    }
    case OP_OBJ: {
      uint32_t base = c[2];
      uint32_t pairs = c[3];
      for (uint32_t i = 0; i < pairs * 2u; i++) FL_USE(base + i);
      FL_DEF(c[1]);
      return true;
    }
    case OP_GETIDX:
      FL_USE(c[2]);
      FL_USE(c[3]);
      FL_DEF(c[1]);
      return true;
    case OP_SETIDX:
      FL_USE(c[1]);
      FL_USE(c[2]);
      FL_USE(c[3]);
      return true;
    case OP_GETPROP:
      FL_USE(c[2]);
      FL_DEF(c[1]);
      return true;
    case OP_SETPROP:
      FL_USE(c[1]);
      FL_USE(c[2]);
      return true;
    case OP_ASM: {
      uint32_t base = c[2];
      uint32_t argc = c[3];
      for (uint32_t i = 0; i < argc; i++) FL_USE(base + i);
      FL_DEF(c[1]);
      return true;
    }
    case OP_CLOSURE: {
      uint32_t base = c[2];
      uint32_t count = c[3];
      for (uint32_t i = 0; i < count; i++) FL_USE(base + i);
      FL_DEF(c[1]);
      return true;
    }
    case OP_SETCAP:
      FL_USE(c[2]);
      return true;
    case OP_GETEXC:
      FL_DEF(c[1]);
      return true;
    case OP_RET:
    case OP_THROW:
      FL_USE(c[1]);
      return true;
    case OP_RETNIL:
    case OP_TRY_END:
      return true;
    case OP_TRY:
      for (uint32_t i = 0; i < nregs; i++) flb_set(use, i);
      return true;
    case OP_SETGLOBAL:
      FL_USE(c[3]);
      return true;
    default:
      return false;
  }
#undef FL_USE
#undef FL_DEF
}

static bool fliveness_build(JE *e, FLiveness *lv) {
  memset(lv, 0, sizeof(*lv));
  const uint8_t *bc = e->bc;
  uint32_t bc_len = e->bc_len;
  uint32_t nregs = e->fn->nregs;
  if (bc_len == 0 || nregs == 0 || nregs > 255u) {
    return false;
  }
  FInstr *ins = malloc(((size_t)bc_len + 1u) * sizeof(FInstr));
  uint32_t *idx = malloc(((size_t)bc_len + 1u) * sizeof(uint32_t));
  if (!ins || !idx) {
    free(ins);
    free(idx);
    return false;
  }
  for (uint32_t i = 0; i <= bc_len; i++) {
    idx[i] = UINT32_MAX;
  }
  uint32_t nins = 0;
  for (uint32_t pc = 0; pc < bc_len;) {
    int len = bc_instr_len(bc[pc]);
    if (len <= 0 || pc + (uint32_t)len > bc_len) {
      free(ins);
      free(idx);
      return false;
    }
    idx[pc] = nins;
    ins[nins].pc = pc;
    ins[nins].len = (uint8_t)len;
    nins++;
    pc += (uint32_t)len;
  }
  if (idx[bc_len] == UINT32_MAX) {
    idx[bc_len] = nins;
  }
  FLiveBits *use = calloc(nins, sizeof(FLiveBits));
  FLiveBits *def = calloc(nins, sizeof(FLiveBits));
  FLiveBits *live_in = calloc(nins, sizeof(FLiveBits));
  FLiveBits *live_out = calloc(nins, sizeof(FLiveBits));
  uint32_t *succ0 = malloc((size_t)nins * sizeof(uint32_t));
  uint32_t *succ1 = malloc((size_t)nins * sizeof(uint32_t));
  if (!use || !def || !live_in || !live_out || !succ0 || !succ1) {
    free(ins);
    free(idx);
    free(use);
    free(def);
    free(live_in);
    free(live_out);
    free(succ0);
    free(succ1);
    return false;
  }
  bool ok = true;
  for (uint32_t i = 0; i < nins && ok; i++) {
    uint32_t pc = ins[i].pc;
    const uint8_t *c = bc + pc;
    uint32_t len = ins[i].len;
    if (!fl_use_def(c, nregs, &use[i], &def[i])) {
      ok = false;
      break;
    }
    succ0[i] = succ1[i] = UINT32_MAX;
    int32_t target = -1;
    bool is_branch = (c[0] == OP_JMP || c[0] == OP_JZ ||
                      c[0] == OP_JNZ);
    if (is_branch) {
      if (!bc_branch_info(c, pc, &target) || target < 0 ||
          (uint32_t)target > bc_len) {
        ok = false;
        break;
      }
      if ((uint32_t)target < bc_len && idx[target] == UINT32_MAX) {
        ok = false;
        break;
      }
      if ((uint32_t)target < bc_len) {
        succ0[i] = idx[target];
      }
    } else if (c[0] == OP_TRY) {
      target = (int32_t)((int64_t)pc + len + bc_i16(c + 1));
      if (target < 0 || (uint32_t)target > bc_len ||
          ((uint32_t)target < bc_len && idx[target] == UINT32_MAX)) {
        ok = false;
        break;
      }
      if ((uint32_t)target < bc_len) {
        succ0[i] = idx[target];
      }
      if (pc + len < bc_len) {
        if (succ0[i] == UINT32_MAX) succ0[i] = i + 1u;
        else succ1[i] = i + 1u;
      }
      continue;
    }
    if (c[0] == OP_RET || c[0] == OP_RETNIL || c[0] == OP_THROW) {
      continue;
    }
    if (is_branch && c[0] == OP_JMP) {
      continue;
    }
    if (pc + len < bc_len) {
      if (idx[pc + len] != i + 1u) {
        ok = false;
        break;
      }
      if (succ0[i] == UINT32_MAX) succ0[i] = i + 1u;
      else succ1[i] = i + 1u;
    }
  }
  if (ok) {
    for (uint32_t i = 0; i < nins; i++) {
      live_in[i] = use[i];
    }
    bool changed = true;
    uint32_t guard_iters = 0;
    while (changed && guard_iters++ <= nins + 4u) {
      changed = false;
      for (uint32_t ii = nins; ii-- > 0;) {
        FLiveBits out;
        memset(&out, 0, sizeof(out));
        if (succ0[ii] != UINT32_MAX) flb_or(&out, &live_in[succ0[ii]]);
        if (succ1[ii] != UINT32_MAX) flb_or(&out, &live_in[succ1[ii]]);
        FLiveBits in = use[ii];
        for (uint32_t w = 0; w < FL_LIVE_WORDS; w++) {
          in.w[w] |= out.w[w] & ~def[ii].w[w];
        }
        if (!flb_eq(&in, &live_in[ii]) || !flb_eq(&out, &live_out[ii])) {
          live_in[ii] = in;
          live_out[ii] = out;
          changed = true;
        }
      }
    }
    if (changed) {
      ok = false;
    }
  }
  free(use);
  free(def);
  free(succ0);
  free(succ1);
  if (!ok) {
    free(ins);
    free(idx);
    free(live_in);
    free(live_out);
    return false;
  }
  lv->nins = nins;
  lv->ins = ins;
  lv->idx_of_pc = idx;
  lv->live_in = live_in;
  lv->live_out = live_out;
  return true;
}

typedef struct {
  uint32_t *parent;
  uint8_t *rank;
  uint8_t *mask;
  uint32_t count;
} FUnion;

static void funion_free(FUnion *u) {
  free(u->parent);
  free(u->rank);
  free(u->mask);
  memset(u, 0, sizeof(*u));
}

static uint32_t funion_root(FUnion *u, uint32_t x) {
  while (u->parent[x] != x) {
    u->parent[x] = u->parent[u->parent[x]];
    x = u->parent[x];
  }
  return x;
}

static bool funion_union(FUnion *u, uint32_t a, uint32_t b) {
  a = funion_root(u, a);
  b = funion_root(u, b);
  if (a == b) {
    return u->mask[a] != 0;
  }
  if (u->rank[a] < u->rank[b]) {
    uint32_t t = a;
    a = b;
    b = t;
  }
  u->parent[b] = a;
  u->mask[a] &= u->mask[b];
  if (u->rank[a] == u->rank[b]) {
    u->rank[a]++;
  }
  return u->mask[a] != 0;
}

static bool funion_restrict(FUnion *u, uint32_t node, uint8_t mask) {
  uint32_t r = funion_root(u, node);
  u->mask[r] &= mask;
  return u->mask[r] != 0;
}

static uint8_t funion_mask(FUnion *u, uint32_t node) {
  return u->mask[funion_root(u, node)];
}

static bool fl_const_info(JE *e, uint16_t ci, uint8_t *mask, uint64_t *bits) {
  const Program *p = e->vm->prog;
  if (ci >= p->nconsts) {
    return false;
  }
  uint32_t w0 = p->consts[ci * 2u];
  uint32_t w1 = p->consts[ci * 2u + 1u];
  *bits = 0;
  if (w1 == UINT32_MAX) {
    TjValue v = w0;
    if (tj_is_int(v) || tj_is_small_int(v)) {
      *mask = FL_TM_INT;
    } else {
      *mask = FL_TM_OTHER;
    }
    return true;
  }
  if ((w1 & TJ_CONST_NUM_FLAG) == 0) {
    *mask = FL_TM_OTHER;
    return true;
  }
  uint32_t kind = (w1 >> TJ_CONST_NUM_KIND_SHIFT) & TJ_CONST_NUM_KIND_MASK;
  if (kind != NUM_F64) {
    *mask = FL_TM_OTHER;
    return true;
  }
  if ((uint64_t)w0 + 8u > p->strings_len) {
    return false;
  }
  const uint8_t *q = p->strings + w0;
  *bits = (uint64_t)q[0] | ((uint64_t)q[1] << 8) |
          ((uint64_t)q[2] << 16) | ((uint64_t)q[3] << 24) |
          ((uint64_t)q[4] << 32) | ((uint64_t)q[5] << 40) |
          ((uint64_t)q[6] << 48) | ((uint64_t)q[7] << 56);
  *mask = FL_TM_F64;
  return true;
}

static bool flive_live_idx(FLiveness *lv, uint32_t idx, uint32_t slot,
                           bool *live) {
  if (idx == UINT32_MAX) {
    return false;
  }
  *live = idx < lv->nins && flb_test(&lv->live_in[idx], slot);
  return true;
}

static bool floop_find_exit_pc(FLoopSpec *fl, uint32_t pc,
                               FLoopExitBox **out) {
  for (uint32_t i = 0; i < fl->nexits; i++) {
    if (fl->exits[i].pc == pc) {
      *out = &fl->exits[i];
      return true;
    }
  }
  return false;
}

static int fl_dst_slot(uint8_t op, const uint8_t *c) {
  switch ((TjOp)op) {
    case OP_CONST:
    case OP_MOV:
    case OP_ADD:
    case OP_SUB:
    case OP_MUL:
    case OP_DIV:
    case OP_EQ:
    case OP_NE:
    case OP_LT:
    case OP_LE:
    case OP_GT:
    case OP_GE:
    case OP_NEG:
      return (int)c[1];
    default:
      return -1;
  }
}

/*
 * Recompute liveness for one candidate loop with already-dead f64
 * instructions treated as no-ops.  Exit edges reuse the whole-function
 * liveness at their destination, so values live after the loop remain
 * protected.
 */
static bool floop_liveness(JE *e, const FLiveness *lv, uint32_t i0,
                           uint32_t nins, uint32_t header,
                           const uint8_t *iclass, const uint32_t *exit_pc,
                           const uint32_t *succ0, const uint32_t *succ1,
                           FLiveBits **in_out, FLiveBits **out_out) {
  uint32_t nregs = e->fn->nregs;
  FLiveBits *use = calloc(nins, sizeof(FLiveBits));
  FLiveBits *def = calloc(nins, sizeof(FLiveBits));
  FLiveBits *live_in = calloc(nins, sizeof(FLiveBits));
  FLiveBits *live_out = calloc(nins, sizeof(FLiveBits));
  if (!use || !def || !live_in || !live_out) {
    free(use);
    free(def);
    free(live_in);
    free(live_out);
    return false;
  }
  for (uint32_t li = 0; li < nins; li++) {
    uint32_t pc = lv->ins[i0 + li].pc;
    if (iclass[pc - header] & FL_IC_DEAD_FLAG) {
      continue;
    }
    const uint8_t *c = e->bc + pc;
    FLiveBits u;
    FLiveBits d;
    if (!fl_use_def(c, nregs, &u, &d)) {
      free(use);
      free(def);
      free(live_in);
      free(live_out);
      return false;
    }
    use[li] = u;
    def[li] = d;
    live_in[li] = u;
  }
  bool changed = true;
  uint32_t guard = 0;
  while (changed && guard++ < 4096u) {
    changed = false;
    for (uint32_t ii = nins; ii-- > 0;) {
      FLiveBits out;
      memset(&out, 0, sizeof(out));
      if (succ0[ii] != UINT32_MAX) flb_or(&out, &live_in[succ0[ii]]);
      if (succ1[ii] != UINT32_MAX) flb_or(&out, &live_in[succ1[ii]]);
      if (exit_pc[ii] != UINT32_MAX) {
        uint32_t tpc = exit_pc[ii];
        if (tpc < e->bc_len) {
          uint32_t tidx = lv->idx_of_pc[tpc];
          if (tidx != UINT32_MAX) {
            flb_or(&out, &lv->live_in[tidx]);
          }
        }
      }
      FLiveBits in = use[ii];
      for (uint32_t w = 0; w < FL_LIVE_WORDS; w++) {
        in.w[w] |= out.w[w] & ~def[ii].w[w];
      }
      if (!flb_eq(&in, &live_in[ii]) || !flb_eq(&out, &live_out[ii])) {
        live_in[ii] = in;
        live_out[ii] = out;
        changed = true;
      }
    }
  }
  free(use);
  free(def);
  if (changed) {
    free(live_in);
    free(live_out);
    return false;
  }
  *in_out = live_in;
  *out_out = live_out;
  return true;
}

/*
 * Straight-line copy propagation for f64 temporaries.  A MOV whose
 * destination is dead at the end of its basic block is removed after all
 * in-block f64 reads are redirected to the source shadow slot.  Loop-carried
 * destinations stay materialized, and the pass is deliberately conservative:
 * any non-f64 read, source clobber while the copy is still live, or live
 * destination at a block boundary leaves the MOV untouched.
 */
static bool floop_copy_propagate(JE *e, FLiveness *lv, uint32_t i0,
                                 uint32_t nins, uint32_t header,
                                 uint32_t end_pc, const int16_t *dst_slot,
                                 uint8_t *iclass, uint8_t *op_a,
                                 uint8_t *op_b, const FLiveBits *fl_out) {
  const uint8_t *bc = e->bc;
  uint32_t span = end_pc - header;
  uint8_t *leader = calloc(span, 1u);
  uint32_t *rew = malloc((size_t)nins * 2u * sizeof(uint32_t));
  if (!leader || !rew) {
    free(leader);
    free(rew);
    return false;
  }
  leader[0] = 1;
  for (uint32_t li = 0; li < nins; li++) {
    uint32_t pc = lv->ins[i0 + li].pc;
    const uint8_t *c = bc + pc;
    if (c[0] != OP_JMP && c[0] != OP_JZ && c[0] != OP_JNZ) {
      continue;
    }
    int32_t target = 0;
    if (!bc_branch_info(c, pc, &target) || target < 0) {
      free(leader);
      free(rew);
      return false;
    }
    if ((uint32_t)target >= header && (uint32_t)target < end_pc) {
      leader[(uint32_t)target - header] = 1;
    }
    uint32_t next = pc + lv->ins[i0 + li].len;
    if (next >= header && next < end_pc) {
      leader[next - header] = 1;
    }
  }

  for (uint32_t li = 0; li < nins; li++) {
    uint32_t pc = lv->ins[i0 + li].pc;
    uint32_t off = pc - header;
    uint8_t raw = iclass[off];
    if ((raw & FL_IC_DEAD_FLAG) ||
        (raw & (uint8_t)~FL_IC_DEAD_FLAG) != FL_IC_MOV_F64) {
      continue;
    }
    const uint8_t *c = bc + pc;
    uint32_t dst = c[1];
    uint32_t src = op_a[off] != 0xFFu ? op_a[off] : c[2];
    if (src == dst) {
      iclass[off] |= FL_IC_DEAD_FLAG;
      continue;
    }
    uint32_t nrew = 0;
    bool folded = false;
    bool aborted = false;
    if ((uint32_t)(int32_t)dst_slot[li] != dst) {
      continue;
    }

    for (uint32_t j = li + 1; j < nins; j++) {
      uint32_t pcj = lv->ins[i0 + j].pc;
      uint32_t offj = pcj - header;
      if (leader[offj]) {
        if (!flb_test(&fl_out[j - 1], dst)) {
          folded = true;
        } else {
          aborted = true;
        }
        break;
      }
      const uint8_t *cj = bc + pcj;
      uint8_t opj = cj[0];
      uint8_t rawj = iclass[offj];
      if (rawj & FL_IC_DEAD_FLAG) {
        continue;
      }
      uint8_t clsj = rawj & (uint8_t)~FL_IC_DEAD_FLAG;
      bool is_f64 = clsj != FL_IC_NORMAL;
      bool is_branch =
          opj == OP_JMP || opj == OP_JZ || opj == OP_JNZ;
#define FL_READ(r, which)                                                     \
  do {                                                                        \
    uint32_t _s = (r);                                                        \
    if (_s == dst) {                                                          \
      if (!is_f64 || nrew >= nins * 2u) {                                    \
        aborted = true;                                                       \
      } else {                                                                \
        rew[nrew++] = (j << 2) | (uint32_t)(which);                           \
      }                                                                       \
    }                                                                         \
  } while (0)
#define FL_WRITE(w)                                                           \
  do {                                                                        \
    uint32_t _w = (w);                                                        \
    if (_w == dst) {                                                          \
      folded = true;                                                          \
    } else if (_w == src) {                                                   \
      if (flb_test(&fl_out[j], dst)) {                                        \
        aborted = true;                                                       \
      } else {                                                                \
        folded = true;                                                        \
      }                                                                       \
    }                                                                         \
  } while (0)

      if (clsj == FL_IC_MOV_F64) {
        uint32_t a = op_a[offj] != 0xFFu ? op_a[offj] : cj[2];
        FL_READ(a, 1);
        if (!aborted) FL_WRITE(cj[1]);
      } else if (clsj == FL_IC_BIN_F64) {
        uint32_t a = op_a[offj] != 0xFFu ? op_a[offj] : cj[2];
        uint32_t b = op_b[offj] != 0xFFu ? op_b[offj] : cj[3];
        FL_READ(a, 1);
        FL_READ(b, 2);
        if (!aborted) FL_WRITE(cj[1]);
      } else if (clsj == FL_IC_CMP_F64) {
        uint32_t a = op_a[offj] != 0xFFu ? op_a[offj] : cj[2];
        uint32_t b = op_b[offj] != 0xFFu ? op_b[offj] : cj[3];
        FL_READ(a, 1);
        FL_READ(b, 2);
        if (!aborted) FL_WRITE(cj[1]);
      } else if (clsj == FL_IC_NEG_F64) {
        uint32_t a = op_a[offj] != 0xFFu ? op_a[offj] : cj[2];
        FL_READ(a, 1);
        if (!aborted) FL_WRITE(cj[1]);
      } else if (clsj == FL_IC_CONST_F64) {
        FL_WRITE(cj[1]);
      } else {
        switch ((TjOp)opj) {
          case OP_CONST:
            FL_WRITE(cj[1]);
            break;
          case OP_MOV:
            FL_READ(cj[2], 1);
            if (!aborted) FL_WRITE(cj[1]);
            break;
          case OP_ADD:
          case OP_SUB:
          case OP_MUL:
          case OP_DIV:
          case OP_EQ:
          case OP_NE:
          case OP_LT:
          case OP_LE:
          case OP_GT:
          case OP_GE:
            FL_READ(cj[2], 1);
            FL_READ(cj[3], 2);
            if (!aborted) FL_WRITE(cj[1]);
            break;
          case OP_NEG:
            FL_READ(cj[2], 1);
            if (!aborted) FL_WRITE(cj[1]);
            break;
          case OP_JZ:
          case OP_JNZ:
            FL_READ(cj[1], 1);
            break;
          case OP_JMP:
            break;
          default:
            aborted = true;
            break;
        }
      }
#undef FL_READ
#undef FL_WRITE
      if (aborted || folded) {
        break;
      }
      if (is_branch) {
        if (!flb_test(&fl_out[j], dst)) {
          folded = true;
        } else {
          aborted = true;
        }
        break;
      }
    }
    if (!folded && !aborted) {
      if (!flb_test(&fl_out[nins - 1], dst)) {
        folded = true;
      } else {
        aborted = true;
      }
    }
    if (folded) {
      iclass[off] |= FL_IC_DEAD_FLAG;
      for (uint32_t k = 0; k < nrew; k++) {
        uint32_t entry = rew[k];
        uint32_t jj = entry >> 2;
        uint32_t which = entry & 3u;
        uint32_t offj = lv->ins[i0 + jj].pc - header;
        if (which == 1u) {
          op_a[offj] = (uint8_t)src;
        } else {
          op_b[offj] = (uint8_t)src;
        }
      }
    }
  }
  free(leader);
  free(rew);
  return true;
}

/*
 * Coalesce `producer tmp; MOV dst, tmp` when tmp dies at the MOV.  The
 * producer writes dst's shadow directly and the MOV disappears.  This is the
 * common assignment pattern emitted for `zr = tr - ti + cr` and friends.
 */
static bool floop_coalesce_moves(JE *e, FLiveness *lv, uint32_t i0,
                                 uint32_t nins, uint32_t header,
                                 uint32_t end_pc, uint8_t *iclass,
                                 uint8_t *op_a, uint8_t *op_d,
                                 const FLiveBits *fl_out) {
  const uint8_t *bc = e->bc;
  uint32_t span = end_pc - header;
  uint8_t *leader = calloc(span, 1u);
  if (!leader) {
    return false;
  }
  leader[0] = 1;
  for (uint32_t li = 0; li < nins; li++) {
    uint32_t pc = lv->ins[i0 + li].pc;
    const uint8_t *c = bc + pc;
    if (c[0] != OP_JMP && c[0] != OP_JZ && c[0] != OP_JNZ) {
      continue;
    }
    int32_t target = 0;
    if (!bc_branch_info(c, pc, &target) || target < 0) {
      free(leader);
      return false;
    }
    if ((uint32_t)target >= header && (uint32_t)target < end_pc) {
      leader[(uint32_t)target - header] = 1;
    }
    uint32_t next = pc + lv->ins[i0 + li].len;
    if (next >= header && next < end_pc) {
      leader[next - header] = 1;
    }
  }

  for (uint32_t j = 1; j < nins; j++) {
    uint32_t pcj = lv->ins[i0 + j].pc;
    uint32_t offj = pcj - header;
    uint8_t rawj = iclass[offj];
    if ((rawj & FL_IC_DEAD_FLAG) ||
        (rawj & (uint8_t)~FL_IC_DEAD_FLAG) != FL_IC_MOV_F64 ||
        leader[offj]) {
      continue;
    }
    const uint8_t *cj = bc + pcj;
    uint32_t dst = cj[1];
    uint32_t src = op_a[offj] != 0xFFu ? op_a[offj] : cj[2];
    if (src == dst || flb_test(&fl_out[j], src)) {
      continue;
    }
    int64_t p = (int64_t)j - 1;
    while (p >= 0) {
      uint32_t offp = lv->ins[i0 + (uint32_t)p].pc - header;
      if (!(iclass[offp] & FL_IC_DEAD_FLAG)) {
        break;
      }
      p--;
    }
    if (p < 0) {
      continue;
    }
    bool crossed_leader = false;
    for (uint32_t k = (uint32_t)p + 1u; k <= j; k++) {
      if (leader[lv->ins[i0 + k].pc - header]) {
        crossed_leader = true;
        break;
      }
    }
    if (crossed_leader) {
      continue;
    }
    uint32_t offp = lv->ins[i0 + (uint32_t)p].pc - header;
    uint8_t rawp = iclass[offp] & (uint8_t)~FL_IC_DEAD_FLAG;
    if (rawp != FL_IC_CONST_F64 && rawp != FL_IC_MOV_F64 &&
        rawp != FL_IC_BIN_F64 && rawp != FL_IC_NEG_F64) {
      continue;
    }
    const uint8_t *cp = bc + lv->ins[i0 + (uint32_t)p].pc;
    uint32_t pd = op_d[offp] != 0xFFu ? op_d[offp] : cp[1];
    if (pd != src) {
      continue;
    }
    op_d[offp] = (uint8_t)dst;
    iclass[offj] |= FL_IC_DEAD_FLAG;
  }
  free(leader);
  return true;
}

/*
 * Fuse `CMP_F64 temp, a, b; JZ/JNZ temp, target` into fcmp + b.cond when
 * temp is dead after the branch and the branch has no other predecessor.
 */
static bool floop_fuse_cmp_branches(JE *e, FLiveness *lv, uint32_t i0,
                                    uint32_t nins, uint32_t header,
                                    uint32_t end_pc, uint8_t *iclass,
                                    const FLiveBits *fl_out) {
  const uint8_t *bc = e->bc;
  for (uint32_t li = 0; li < nins; li++) {
    uint32_t pc = lv->ins[i0 + li].pc;
    uint32_t off = pc - header;
    uint8_t raw = iclass[off];
    if ((raw & FL_IC_DEAD_FLAG) ||
        (raw & (uint8_t)~FL_IC_DEAD_FLAG) != FL_IC_CMP_F64) {
      continue;
    }
    uint32_t len = lv->ins[i0 + li].len;
    uint32_t pcj = pc + len;
    if (pcj >= end_pc || (pcj - header) >= (end_pc - header)) {
      continue;
    }
    uint32_t offj = pcj - header;
    if (iclass[offj] != FL_IC_NORMAL) {
      continue;
    }
    const uint8_t *cj = bc + pcj;
    if (cj[0] != OP_JZ && cj[0] != OP_JNZ) {
      continue;
    }
    const uint8_t *cc = bc + pc;
    if (cj[1] != cc[1]) {
      continue;
    }
    bool is_target = false;
    for (uint32_t k = 0; k < nins; k++) {
      uint32_t pck = lv->ins[i0 + k].pc;
      const uint8_t *ck = bc + pck;
      if (ck[0] != OP_JMP && ck[0] != OP_JZ && ck[0] != OP_JNZ) {
        continue;
      }
      int32_t t = 0;
      if (bc_branch_info(ck, pck, &t) && (uint32_t)t == pcj) {
        is_target = true;
        break;
      }
    }
    if (is_target) {
      continue;
    }
    uint32_t jidx = lv->idx_of_pc[pcj];
    if (jidx == UINT32_MAX || jidx < i0 || jidx >= i0 + nins) {
      continue;
    }
    if (flb_test(&fl_out[jidx - i0], cc[1])) {
      continue;
    }
    iclass[offj] = FL_IC_SKIP_FLAG;
  }
  return true;
}

static bool try_build_f64_loop(JE *e, FLiveness *lv, uint32_t header,
                               uint32_t end_pc, FLoopSpec *out) {
  memset(out, 0, sizeof(*out));
  const uint8_t *bc = e->bc;
  uint32_t bc_len = e->bc_len;
  uint32_t nregs = e->fn->nregs;
  if (header >= end_pc || end_pc > bc_len || nregs == 0 || nregs > 255u) {
    return false;
  }
  uint32_t i0 = lv->idx_of_pc[header];
  uint32_t iend = end_pc == bc_len ? lv->nins : lv->idx_of_pc[end_pc];
  if (i0 == UINT32_MAX || iend == UINT32_MAX || iend <= i0) {
    return false;
  }
  uint32_t nins = iend - i0;
  if (lv->ins[iend - 1u].pc + lv->ins[iend - 1u].len != end_pc) {
    return false;
  }
  uint32_t span = end_pc - header;
  uint32_t *succ0 = malloc((size_t)nins * sizeof(uint32_t));
  uint32_t *succ1 = malloc((size_t)nins * sizeof(uint32_t));
  uint32_t *exit_pc = malloc((size_t)nins * sizeof(uint32_t));
  int16_t *dst_slot = malloc((size_t)nins * sizeof(int16_t));
  uint8_t *seen = calloc(nins, 1u);
  uint32_t *queue = malloc((size_t)nins * sizeof(uint32_t));
  if (!succ0 || !succ1 || !exit_pc || !dst_slot || !seen || !queue) {
    goto fail_early;
  }
  for (uint32_t i = 0; i < nins; i++) {
    succ0[i] = succ1[i] = UINT32_MAX;
    exit_pc[i] = UINT32_MAX;
    dst_slot[i] = -1;
  }

  bool ok = true;
  for (uint32_t li = 0; li < nins && ok; li++) {
    uint32_t pc = lv->ins[i0 + li].pc;
    uint32_t len = lv->ins[i0 + li].len;
    const uint8_t *c = bc + pc;
    uint8_t op = c[0];
    int dst = fl_dst_slot(op, c);
    dst_slot[li] = (int16_t)dst;
    bool is_branch = false;
    switch ((TjOp)op) {
      case OP_CONST: {
        uint16_t ci = bc_u16(c + 2);
        if ((uint32_t)dst >= nregs || ci >= e->vm->prog->nconsts) {
          ok = false;
        }
        break;
      }
      case OP_MOV:
        if ((uint32_t)dst >= nregs || c[2] >= nregs) ok = false;
        break;
      case OP_ADD:
      case OP_SUB:
      case OP_MUL:
      case OP_DIV:
      case OP_EQ:
      case OP_NE:
      case OP_LT:
      case OP_LE:
      case OP_GT:
      case OP_GE:
        if ((uint32_t)dst >= nregs || c[2] >= nregs || c[3] >= nregs) {
          ok = false;
        }
        break;
      case OP_NEG:
        if ((uint32_t)dst >= nregs || c[2] >= nregs) ok = false;
        break;
      case OP_JMP:
        is_branch = true;
        break;
      case OP_JZ:
      case OP_JNZ:
        if (c[1] >= nregs) ok = false;
        is_branch = true;
        break;
      default:
        ok = false;
        break;
    }
    if (!ok) {
      break;
    }
    if (is_branch) {
      int32_t target = 0;
      if (!bc_branch_info(c, pc, &target) || target < 0 ||
          (uint32_t)target > bc_len) {
        ok = false;
        break;
      }
      if (target >= (int32_t)header && target < (int32_t)end_pc) {
        uint32_t ti = lv->idx_of_pc[target];
        if (ti == UINT32_MAX || ti < i0 || ti >= iend) {
          ok = false;
          break;
        }
        succ0[li] = ti - i0;
      } else {
        exit_pc[li] = (uint32_t)target;
      }
      if (op != OP_JMP) {
        uint32_t next_pc = pc + len;
        if (next_pc >= end_pc) {
          ok = false;
          break;
        }
        uint32_t ni = lv->idx_of_pc[next_pc];
        if (ni == UINT32_MAX || ni < i0 || ni >= iend) {
          ok = false;
          break;
        }
        if (succ0[li] == UINT32_MAX) succ0[li] = ni - i0;
        else succ1[li] = ni - i0;
      }
    } else {
      uint32_t next_pc = pc + len;
      if (next_pc >= end_pc) {
        ok = false;
        break;
      }
      uint32_t ni = lv->idx_of_pc[next_pc];
      if (ni == UINT32_MAX || ni < i0 || ni >= iend) {
        ok = false;
        break;
      }
      succ0[li] = ni - i0;
    }
  }
  if (!ok) {
    goto fail_arrays;
  }
  uint32_t qh = 0, qt = 0;
  seen[0] = 1;
  queue[qt++] = 0;
  while (qh < qt) {
    uint32_t x = queue[qh++];
    if (succ0[x] != UINT32_MAX && !seen[succ0[x]]) {
      seen[succ0[x]] = 1;
      queue[qt++] = succ0[x];
    }
    if (succ1[x] != UINT32_MAX && !seen[succ1[x]]) {
      seen[succ1[x]] = 1;
      queue[qt++] = succ1[x];
    }
  }
  if (qt != nins) {
    goto fail_arrays;
  }

  uint64_t nodes64 = (uint64_t)nins * (uint64_t)(nregs + 1u);
  if (nodes64 > 200000u) {
    goto fail_arrays;
  }
  uint32_t nodes = (uint32_t)nodes64;
  FUnion uf;
  memset(&uf, 0, sizeof(uf));
  uf.count = nodes;
  uf.parent = malloc((size_t)nodes * sizeof(uint32_t));
  uf.rank = calloc(nodes, 1u);
  uf.mask = malloc(nodes);
  if (!uf.parent || !uf.rank || !uf.mask) {
    funion_free(&uf);
    goto fail_arrays;
  }
  for (uint32_t i = 0; i < nodes; i++) {
    uf.parent[i] = i;
    uf.mask[i] = FL_TM_ANY;
  }
#define FL_IN(li, s) ((li) * nregs + (s))
#define FL_RN(li) (nins * nregs + (li))
  ok = true;
  for (uint32_t li = 0; li < nins && ok; li++) {
    uint32_t pc = lv->ins[i0 + li].pc;
    const uint8_t *c = bc + pc;
    uint8_t op = c[0];
    uint32_t rn = FL_RN(li);
    switch ((TjOp)op) {
      case OP_CONST: {
        uint8_t cm = 0;
        uint64_t bits = 0;
        if (!fl_const_info(e, bc_u16(c + 2), &cm, &bits) ||
            !funion_restrict(&uf, rn, cm)) {
          ok = false;
        }
        break;
      }
      case OP_MOV:
        if (!funion_union(&uf, rn, FL_IN(li, c[2]))) ok = false;
        break;
      case OP_ADD:
      case OP_SUB:
      case OP_MUL:
      case OP_DIV: {
        uint32_t a = FL_IN(li, c[2]);
        uint32_t b = FL_IN(li, c[3]);
        if (!funion_restrict(&uf, rn, FL_TM_NUM) ||
            !funion_restrict(&uf, a, FL_TM_NUM) ||
            !funion_restrict(&uf, b, FL_TM_NUM) ||
            !funion_union(&uf, rn, a) || !funion_union(&uf, rn, b)) {
          ok = false;
        }
        break;
      }
      case OP_EQ:
      case OP_NE:
      case OP_LT:
      case OP_LE:
      case OP_GT:
      case OP_GE: {
        uint32_t a = FL_IN(li, c[2]);
        uint32_t b = FL_IN(li, c[3]);
        if (!funion_restrict(&uf, a, FL_TM_NUM) ||
            !funion_restrict(&uf, b, FL_TM_NUM) ||
            !funion_union(&uf, a, b) ||
            !funion_restrict(&uf, rn, FL_TM_OTHER)) {
          ok = false;
        }
        break;
      }
      case OP_NEG: {
        uint32_t s = FL_IN(li, c[2]);
        if (!funion_restrict(&uf, rn, FL_TM_NUM) ||
            !funion_restrict(&uf, s, FL_TM_NUM) ||
            !funion_union(&uf, rn, s)) {
          ok = false;
        }
        break;
      }
      case OP_JMP:
      case OP_JZ:
      case OP_JNZ:
        break;
      default:
        ok = false;
        break;
    }
  }
  for (uint32_t li = 0; li < nins && ok; li++) {
    uint32_t succs[2] = {succ0[li], succ1[li]};
    uint32_t dst = (uint32_t)dst_slot[li];
    for (uint32_t si = 0; si < 2u && ok; si++) {
      if (succs[si] == UINT32_MAX) continue;
      for (uint32_t s = 0; s < nregs; s++) {
        uint32_t outn = (dst < nregs && dst == s) ? FL_RN(li)
                                                  : FL_IN(li, s);
        if (!funion_union(&uf, outn, FL_IN(succs[si], s))) {
          ok = false;
          break;
        }
      }
    }
  }
  uint8_t *iclass = NULL;
  uint8_t *op_a = NULL;
  uint8_t *op_b = NULL;
  uint8_t *op_d = NULL;
  int16_t shadow[256];
  FLoopExitBox *exits = NULL;
  if (!ok) {
    funion_free(&uf);
    goto fail_arrays;
  }
  iclass = calloc(span, 1u);
  op_a = malloc(span);
  op_b = malloc(span);
  op_d = malloc(span);
  exits = calloc(nins, sizeof(FLoopExitBox));
  if (!iclass || !op_a || !op_b || !op_d || !exits) {
    free(iclass);
    free(op_a);
    free(op_b);
    free(op_d);
    free(exits);
    funion_free(&uf);
    goto fail_arrays;
  }
  memset(op_a, 0xFF, span);
  memset(op_b, 0xFF, span);
  memset(op_d, 0xFF, span);
  for (uint32_t s = 0; s < 256u; s++) shadow[s] = -1;
  uint8_t written[256];
  uint8_t need_shadow[256];
  uint32_t use_count[256];
  memset(written, 0, sizeof(written));
  memset(need_shadow, 0, sizeof(need_shadow));
  memset(use_count, 0, sizeof(use_count));

  for (uint32_t li = 0; li < nins && ok; li++) {
    uint32_t pc = lv->ins[i0 + li].pc;
    const uint8_t *c = bc + pc;
    uint8_t op = c[0];
    uint32_t rn = FL_RN(li);
    uint32_t dst = (uint32_t)dst_slot[li];
    uint8_t cls = FL_IC_NORMAL;
    switch ((TjOp)op) {
      case OP_CONST: {
        uint8_t cm = 0;
        uint64_t bits = 0;
        if (!fl_const_info(e, bc_u16(c + 2), &cm, &bits)) {
          ok = false;
          break;
        }
        uint8_t rm = funion_mask(&uf, rn);
        if (rm == FL_TM_F64) {
          if (cm != FL_TM_F64) {
            ok = false;
            break;
          }
          cls = FL_IC_CONST_F64;
        } else if ((rm & FL_TM_F64) != 0 && rm != FL_TM_ANY) {
          ok = false;
        }
        break;
      }
      case OP_MOV: {
        uint32_t src = c[2];
        uint8_t dm = funion_mask(&uf, rn);
        uint8_t sm = funion_mask(&uf, FL_IN(li, src));
        if (dm == FL_TM_F64 && sm == FL_TM_F64) {
          cls = FL_IC_MOV_F64;
        } else if ((dm & FL_TM_F64) != 0 && dm != FL_TM_ANY) {
          ok = false;
        } else if ((sm & FL_TM_F64) != 0 && sm != FL_TM_ANY) {
          ok = false;
        }
        break;
      }
      case OP_ADD:
      case OP_SUB:
      case OP_MUL:
      case OP_DIV: {
        uint32_t a = c[2], b = c[3];
        uint8_t am = funion_mask(&uf, FL_IN(li, a));
        uint8_t bm = funion_mask(&uf, FL_IN(li, b));
        uint8_t dm = funion_mask(&uf, rn);
        if (am == FL_TM_F64 && bm == FL_TM_F64 && dm == FL_TM_F64) {
          cls = FL_IC_BIN_F64;
        } else if (!(am == FL_TM_INT && bm == FL_TM_INT &&
                     dm == FL_TM_INT)) {
          ok = false;
        }
        break;
      }
      case OP_EQ:
      case OP_NE:
      case OP_LT:
      case OP_LE:
      case OP_GT:
      case OP_GE: {
        uint32_t a = c[2], b = c[3];
        uint8_t am = funion_mask(&uf, FL_IN(li, a));
        uint8_t bm = funion_mask(&uf, FL_IN(li, b));
        if (am == FL_TM_F64 && bm == FL_TM_F64) {
          cls = FL_IC_CMP_F64;
        } else if (!(am == FL_TM_INT && bm == FL_TM_INT)) {
          ok = false;
        }
        break;
      }
      case OP_NEG: {
        uint32_t src = c[2];
        uint8_t sm = funion_mask(&uf, FL_IN(li, src));
        uint8_t dm = funion_mask(&uf, rn);
        if (sm == FL_TM_F64 && dm == FL_TM_F64) {
          cls = FL_IC_NEG_F64;
        } else if (!(sm == FL_TM_INT && dm == FL_TM_INT)) {
          ok = false;
        }
        break;
      }
      case OP_JZ:
      case OP_JNZ: {
        uint8_t cm = funion_mask(&uf, FL_IN(li, c[1]));
        if (cm == FL_TM_F64 ||
            (cm != FL_TM_ANY && (cm & FL_TM_F64) != 0)) {
          ok = false;
        }
        break;
      }
      case OP_JMP:
        break;
      default:
        ok = false;
        break;
    }
    if (ok) {
      if (cls != FL_IC_NORMAL &&
          !flb_test(&lv->live_out[i0 + li], dst)) {
        cls |= FL_IC_DEAD_FLAG;
      }
      iclass[pc - header] = cls;
    }
  }
  if (!ok) {
    free(iclass);
    free(op_a);
    free(op_b);
    free(op_d);
    free(exits);
    funion_free(&uf);
    goto fail_arrays;
  }
  FLiveBits *fl_in = NULL;
  FLiveBits *fl_out = NULL;
  if (!floop_liveness(e, lv, i0, nins, header, iclass, exit_pc, succ0,
                      succ1, &fl_in, &fl_out)) {
    free(iclass);
    free(op_a);
    free(op_b);
    free(op_d);
    free(exits);
    funion_free(&uf);
    goto fail_arrays;
  }
  if (!floop_copy_propagate(e, lv, i0, nins, header, end_pc, dst_slot,
                            iclass, op_a, op_b, fl_out)) {
    free(iclass);
    free(op_a);
    free(op_b);
    free(op_d);
    free(exits);
    free(fl_in);
    free(fl_out);
    funion_free(&uf);
    goto fail_arrays;
  }
  if (!floop_coalesce_moves(e, lv, i0, nins, header, end_pc, iclass,
                            op_a, op_d, fl_out)) {
    free(iclass);
    free(op_a);
    free(op_b);
    free(op_d);
    free(exits);
    free(fl_in);
    free(fl_out);
    funion_free(&uf);
    goto fail_arrays;
  }
  if (!floop_fuse_cmp_branches(e, lv, i0, nins, header, end_pc, iclass,
                               fl_out)) {
    free(iclass);
    free(op_a);
    free(op_b);
    free(op_d);
    free(exits);
    free(fl_in);
    free(fl_out);
    funion_free(&uf);
    goto fail_arrays;
  }
  for (uint32_t li = 0; li < nins; li++) {
    uint32_t pc = lv->ins[i0 + li].pc;
    uint32_t off = pc - header;
    const uint8_t *c = bc + pc;
    uint8_t raw = iclass[off];
    if (raw & FL_IC_DEAD_FLAG) {
      continue;
    }
    uint8_t cls = raw & (uint8_t)~FL_IC_DEAD_FLAG;
    uint32_t dst =
        op_d[off] != 0xFFu ? op_d[off] : (uint32_t)dst_slot[li];
    switch (cls) {
      case FL_IC_CONST_F64:
        need_shadow[dst] = 1;
        written[dst] = 1;
        use_count[dst]++;
        break;
      case FL_IC_MOV_F64:
        {
        uint32_t a = op_a[off] != 0xFFu ? op_a[off] : c[2];
        need_shadow[dst] = 1;
        need_shadow[a] = 1;
        written[dst] = 1;
        use_count[a] += 3u;
        }
        break;
      case FL_IC_BIN_F64:
        {
        uint32_t a = op_a[off] != 0xFFu ? op_a[off] : c[2];
        uint32_t b = op_b[off] != 0xFFu ? op_b[off] : c[3];
        need_shadow[dst] = 1;
        need_shadow[a] = 1;
        need_shadow[b] = 1;
        written[dst] = 1;
        use_count[dst] += 2u;
        use_count[a] += 3u;
        use_count[b] += 3u;
        }
        break;
      case FL_IC_CMP_F64:
        {
        uint32_t a = op_a[off] != 0xFFu ? op_a[off] : c[2];
        uint32_t b = op_b[off] != 0xFFu ? op_b[off] : c[3];
        need_shadow[a] = 1;
        need_shadow[b] = 1;
        use_count[a] += 3u;
        use_count[b] += 3u;
        }
        break;
      case FL_IC_NEG_F64:
        {
        uint32_t a = op_a[off] != 0xFFu ? op_a[off] : c[2];
        need_shadow[dst] = 1;
        need_shadow[a] = 1;
        written[dst] = 1;
        use_count[dst] += 2u;
        use_count[a] += 3u;
        }
        break;
      default:
        break;
    }
  }
  uint8_t shadow_count = 0;
  for (uint32_t s = 0; s < nregs; s++) {
    if (need_shadow[s]) {
      if (shadow_count >= FL_MAX_SHADOW) {
        ok = false;
        break;
      }
      shadow_count++;
    }
  }
  if (ok) {
    bool taken[256];
    memset(taken, 0, sizeof(taken));
    for (uint32_t idx = 0; idx < shadow_count; idx++) {
      int best = -1;
      uint32_t best_uses = 0;
      for (uint32_t s = 0; s < nregs; s++) {
        if (!need_shadow[s] || taken[s]) continue;
        if (best < 0 || use_count[s] > best_uses) {
          best = (int)s;
          best_uses = use_count[s];
        }
      }
      if (best < 0) {
        ok = false;
        break;
      }
      taken[best] = true;
      shadow[best] = (int16_t)idx;
    }
  }
  uint8_t nguard = 0;
  uint8_t guards[32];
  if (ok && shadow_count == 0) {
    ok = false;
  }
  for (uint32_t s = 0; s < nregs && ok; s++) {
    bool live = flb_test(&lv->live_in[i0], s);
    uint8_t hm = funion_mask(&uf, FL_IN(0, s));
    if (live && shadow[s] >= 0) {
      if (hm != FL_TM_F64 || nguard >= 32u) {
        ok = false;
        break;
      }
      guards[nguard++] = (uint8_t)s;
    }
  }
  uint32_t nexits = 0;
  for (uint32_t li = 0; li < nins && ok; li++) {
    if (exit_pc[li] == UINT32_MAX) continue;
    uint32_t target_pc = exit_pc[li];
    uint32_t tidx = target_pc == bc_len ? UINT32_MAX
                                        : lv->idx_of_pc[target_pc];
    if (target_pc < bc_len && tidx == UINT32_MAX) {
      ok = false;
      break;
    }
    FLoopExitBox eb;
    memset(&eb, 0, sizeof(eb));
    eb.pc = lv->ins[i0 + li].pc;
    uint32_t dst = (uint32_t)dst_slot[li];
    for (uint32_t s = 0; s < nregs; s++) {
      bool live = false;
      if (tidx != UINT32_MAX && !flive_live_idx(lv, tidx, s, &live)) {
        ok = false;
        break;
      }
      if (!live) continue;
      uint32_t outn = (dst < nregs && dst == s) ? FL_RN(li)
                                                : FL_IN(li, s);
      uint8_t om = funion_mask(&uf, outn);
      if (om == FL_TM_F64) {
        if (written[s]) {
          if (shadow[s] < 0 || eb.nbox >= FL_MAX_SHADOW) {
            ok = false;
            break;
          }
          eb.box_slots[eb.nbox++] = (uint8_t)s;
        }
      } else if ((om & FL_TM_F64) != 0 && om != FL_TM_ANY) {
        ok = false;
        break;
      }
    }
    if (ok && eb.nbox > 0) {
      exits[nexits++] = eb;
    }
  }
  funion_free(&uf);
  if (!ok) {
    free(iclass);
    free(op_a);
    free(op_b);
    free(op_d);
    free(exits);
    free(fl_in);
    free(fl_out);
    goto fail_arrays;
  }
  out->header = header;
  out->end_pc = end_pc;
  out->span = span;
  out->iclass = iclass;
  out->op_a = op_a;
  out->op_b = op_b;
  out->op_d = op_d;
  memcpy(out->slot_shadow, shadow, sizeof(shadow));
  out->shadow_count = shadow_count;
  out->dreg_count =
      (uint8_t)(shadow_count < FL_DREG_COUNT ? shadow_count : FL_DREG_COUNT);
  out->nguard = nguard;
  memcpy(out->guard_slots, guards, nguard);
  out->exits = exits;
  out->nexits = nexits;
  free(fl_in);
  free(fl_out);
  free(succ0);
  free(succ1);
  free(exit_pc);
  free(dst_slot);
  free(seen);
  free(queue);
  return true;

fail_arrays:
  free(succ0);
  free(succ1);
  free(exit_pc);
  free(dst_slot);
  free(seen);
  free(queue);
fail_early:
  return false;
#undef FL_IN
#undef FL_RN
}

typedef struct {
  uint32_t header;
  uint32_t end_pc;
} FLoopCand;

static void analyze_f64_loops(JE *e) {
  FLiveness lv;
  if (!fliveness_build(e, &lv)) {
    return;
  }
  FLoopCand *cands = NULL;
  uint32_t ncand = 0, capcand = 0;
  for (uint32_t i = 0; i < lv.nins; i++) {
    uint32_t pc = lv.ins[i].pc;
    const uint8_t *c = e->bc + pc;
    if (c[0] != OP_JMP && c[0] != OP_JZ && c[0] != OP_JNZ) {
      continue;
    }
    int32_t target = 0;
    if (!bc_branch_info(c, pc, &target) || target < 0 ||
        target > (int32_t)pc || (uint32_t)target > e->bc_len ||
        ((uint32_t)target < e->bc_len &&
         lv.idx_of_pc[target] == UINT32_MAX)) {
      continue;
    }
    uint32_t header = (uint32_t)target;
    uint32_t end_pc = pc + lv.ins[i].len;
    bool found = false;
    for (uint32_t j = 0; j < ncand; j++) {
      if (cands[j].header == header) {
        if (end_pc > cands[j].end_pc) cands[j].end_pc = end_pc;
        found = true;
        break;
      }
    }
    if (!found) {
      if (ncand == capcand) {
        uint32_t nc = capcand ? capcand * 2u : 8u;
        FLoopCand *n = realloc(cands, (size_t)nc * sizeof(FLoopCand));
        if (!n) break;
        cands = n;
        capcand = nc;
      }
      cands[ncand].header = header;
      cands[ncand].end_pc = end_pc;
      ncand++;
    }
  }
  for (uint32_t ci = 0; ci < ncand; ci++) {
    uint32_t header = cands[ci].header;
    uint32_t end_pc = cands[ci].end_pc;
    if (header >= end_pc || end_pc > e->bc_len) continue;
    if (lv.idx_of_pc[header] == UINT32_MAX ||
        (end_pc < e->bc_len && lv.idx_of_pc[end_pc] == UINT32_MAX)) {
      continue;
    }
    bool skip = false;
    for (uint32_t j = 0; j < ncand; j++) {
      if (j != ci && cands[j].header > header &&
          cands[j].header < end_pc) {
        skip = true;
        break;
      }
    }
    if (skip) continue;
    for (uint32_t li = 0; li < lv.nins && !skip; li++) {
      uint32_t pc = lv.ins[li].pc;
      const uint8_t *c = e->bc + pc;
      int32_t target = 0;
      bool has_target = false;
      if (c[0] == OP_JMP || c[0] == OP_JZ || c[0] == OP_JNZ) {
        has_target = bc_branch_info(c, pc, &target);
      } else if (c[0] == OP_TRY) {
        target = (int32_t)((int64_t)pc + lv.ins[li].len + bc_i16(c + 1));
        has_target = true;
      }
      if (!has_target) continue;
      bool inside_src = pc >= header && pc < end_pc;
      if (!inside_src && target > (int32_t)header &&
          target < (int32_t)end_pc) {
        skip = true;
        break;
      }
    }
    if (skip) continue;
    FLoopSpec spec;
    if (!try_build_f64_loop(e, &lv, header, end_pc, &spec)) {
      continue;
    }
    if (e->nfloops == e->cap_floops) {
      uint32_t nc = e->cap_floops ? e->cap_floops * 2u : 4u;
      FLoopSpec *nf =
          realloc(e->floops, (size_t)nc * sizeof(FLoopSpec));
      if (!nf) {
        free(spec.iclass);
        free(spec.exits);
        break;
      }
      e->floops = nf;
      e->cap_floops = nc;
    }
    e->floops[e->nfloops++] = spec;
  }
  free(cands);
  fliveness_free(&lv);
}

static FLoopSpec *floop_find_start(JE *e, uint32_t pc) {
  for (uint32_t i = 0; i < e->nfloops; i++) {
    if (e->floops[i].header == pc) {
      return &e->floops[i];
    }
  }
  return NULL;
}

static bool fl_shadow_is_dreg(const FLoopSpec *fl, int16_t shadow) {
  return shadow >= 0 && (uint32_t)shadow < fl->dreg_count;
}

static int fl_shadow_dreg(const FLoopSpec *fl, int16_t shadow) {
  (void)fl;
  return 8 + (int)shadow;
}

static int fl_stack_shadow_off(const JE *e, const FLoopSpec *fl,
                               int16_t shadow) {
  return 32 + (int)e->dreg_save_bytes +
         ((int)shadow - (int)fl->dreg_count) * 8;
}

static int fl_load_double(JE *e, FLoopSpec *fl, int16_t shadow,
                          int scratch_d, int scratch_x) {
  if (fl_shadow_is_dreg(fl, shadow)) {
    return fl_shadow_dreg(fl, shadow);
  }
  emit(e, enc_ldr_x(scratch_x, 31, fl_stack_shadow_off(e, fl, shadow)));
  emit(e, enc_fmov_d_x(scratch_d, scratch_x));
  return scratch_d;
}

static uint32_t cold_deopt(JE *e, uint32_t pc_rel);
static bool floop_record_branch(JE *e, FLoopSpec *fl, uint32_t pc,
                                uint32_t instr, uint8_t kind,
                                int32_t target);

/*
 * Enter a guarded f64 loop: validate the boxed live-in doubles once, copy
 * their raw IEEE-754 bits into the native-frame shadow slots, and leave all
 * loop-local arithmetic unboxed.  If a guard fails, deopt at the loop header
 * before any shadow write, so the VM frame is still exact.
 */
static void emit_fmloop_entry(JE *e, FLoopSpec *fl) {
  uint32_t deopt = cold_deopt(e, fl->header);
  if (e->oom) {
    return;
  }
  emit_mov_x_imm64(e, 9, 0);
  for (uint32_t i = 0; i < fl->dreg_count; i++) {
    emit(e, enc_fmov_d_x(8 + (int)i, 9));
  }
  for (uint32_t i = fl->dreg_count; i < fl->shadow_count; i++) {
    emit(e, enc_str_x(9, 31, fl_stack_shadow_off(e, fl, (int16_t)i)));
  }
  for (uint32_t i = 0; i < fl->nguard; i++) {
    uint32_t slot = fl->guard_slots[i];
    int16_t shadow = fl->slot_shadow[slot];
    if (shadow < 0 || slot >= e->fn->nregs) {
      e->oom = true;
      return;
    }
    emit(e, enc_ldr_w(0, 20, (int)slot * 4));
    emit(e, enc_lsr_w(1, 0, 29));
    emit(e, enc_cmp_w_imm(1, TJ_TAG_HEAP));
    emit_cold_bcc(e, deopt, CC_NE);
    emit(e, enc_lsl_w(1, 0, 3));
    emit(e, enc_lsr_w(1, 1, 3));
    emit(e, enc_ldr_x(2, 19, (int)offsetof(VM, heap)));
    emit(e, enc_add_x_reg(2, 2, 1, 2));
    emit(e, enc_ldr_w(3, 2, 0));
    emit(e, enc_lsr_w(4, 3, 27));
    emit(e, enc_cmp_w_imm(4, HJ_F64));
    emit_cold_bcc(e, deopt, CC_NE);
    emit(e, enc_ldr_w(5, 2, 4));
    emit(e, enc_ldr_w(6, 2, 8));
    if (fl_shadow_is_dreg(fl, shadow)) {
      emit(e, enc_lsl_x(7, 6, 32));
      emit(e, enc_orr_x(5, 5, 7));
      emit(e, enc_fmov_d_x(fl_shadow_dreg(fl, shadow), 5));
    } else {
      int off = fl_stack_shadow_off(e, fl, shadow);
      emit(e, enc_str_w(5, 31, off));
      emit(e, enc_str_w(6, 31, off + 4));
    }
  }
}

static bool emit_fmloop_op(JE *e, FLoopSpec *fl, uint32_t pc, uint8_t cls) {
  const uint8_t *c = e->bc + pc;
  uint8_t op = c[0];
  uint32_t off = pc - fl->header;
  uint32_t dst0 = fl->op_d[off] != 0xFFu ? fl->op_d[off] : c[1];
  switch (cls) {
    case FL_IC_CONST_F64: {
      uint8_t mask = 0;
      uint64_t bits = 0;
      uint32_t dst = dst0;
      if (!fl_const_info(e, bc_u16(c + 2), &mask, &bits) ||
          mask != FL_TM_F64 || dst >= e->fn->nregs) {
        return false;
      }
      int16_t sh = fl->slot_shadow[dst];
      if (sh < 0) return false;
      emit_mov_x_imm64(e, 9, bits);
      if (fl_shadow_is_dreg(fl, sh)) {
        emit(e, enc_fmov_d_x(fl_shadow_dreg(fl, sh), 9));
      } else {
        emit(e, enc_str_x(9, 31, fl_stack_shadow_off(e, fl, sh)));
      }
      return true;
    }
    case FL_IC_MOV_F64: {
      uint32_t dst = dst0;
      uint32_t src = fl->op_a[off] != 0xFFu ? fl->op_a[off] : c[2];
      if (dst >= e->fn->nregs || src >= e->fn->nregs) return false;
      int16_t sd = fl->slot_shadow[dst];
      int16_t ss = fl->slot_shadow[src];
      if (sd < 0 || ss < 0) return false;
      if (dst != src) {
        bool ds_dreg = fl_shadow_is_dreg(fl, ss);
        bool dd_dreg = fl_shadow_is_dreg(fl, sd);
        if (ds_dreg && dd_dreg) {
          emit(e, enc_fmov_d_d(fl_shadow_dreg(fl, sd),
                               fl_shadow_dreg(fl, ss)));
        } else if (ds_dreg) {
          emit(e, enc_fmov_x_d(9, fl_shadow_dreg(fl, ss)));
          emit(e, enc_str_x(9, 31, fl_stack_shadow_off(e, fl, sd)));
        } else if (dd_dreg) {
          emit(e, enc_ldr_x(9, 31, fl_stack_shadow_off(e, fl, ss)));
          emit(e, enc_fmov_d_x(fl_shadow_dreg(fl, sd), 9));
        } else {
          emit(e, enc_ldr_x(9, 31, fl_stack_shadow_off(e, fl, ss)));
          emit(e, enc_str_x(9, 31, fl_stack_shadow_off(e, fl, sd)));
        }
      }
      return true;
    }
    case FL_IC_BIN_F64: {
      uint32_t dst = dst0;
      uint32_t a = fl->op_a[off] != 0xFFu ? fl->op_a[off] : c[2];
      uint32_t b = fl->op_b[off] != 0xFFu ? fl->op_b[off] : c[3];
      if (dst >= e->fn->nregs || a >= e->fn->nregs ||
          b >= e->fn->nregs) {
        return false;
      }
      int16_t sd = fl->slot_shadow[dst];
      int16_t sa = fl->slot_shadow[a];
      int16_t sb = fl->slot_shadow[b];
      if (sd < 0 || sa < 0 || sb < 0) return false;
      int da = fl_load_double(e, fl, sa, 0, 9);
      int db = fl_load_double(e, fl, sb, 1, 10);
      bool dst_dreg = fl_shadow_is_dreg(fl, sd);
      int dd = dst_dreg ? fl_shadow_dreg(fl, sd) : 2;
      switch ((TjOp)op) {
        case OP_ADD: emit(e, enc_fadd_d(dd, da, db)); break;
        case OP_SUB: emit(e, enc_fsub_d(dd, da, db)); break;
        case OP_MUL: emit(e, enc_fmul_d(dd, da, db)); break;
        case OP_DIV: emit(e, enc_fdiv_d(dd, da, db)); break;
        default: return false;
      }
      if (!dst_dreg) {
        emit(e, enc_fmov_x_d(9, 2));
        emit(e, enc_str_x(9, 31, fl_stack_shadow_off(e, fl, sd)));
      }
      return true;
    }
    case FL_IC_CMP_F64: {
      uint32_t dst = dst0;
      uint32_t a = fl->op_a[off] != 0xFFu ? fl->op_a[off] : c[2];
      uint32_t b = fl->op_b[off] != 0xFFu ? fl->op_b[off] : c[3];
      if (dst >= e->fn->nregs || a >= e->fn->nregs ||
          b >= e->fn->nregs) {
        return false;
      }
      int16_t sa = fl->slot_shadow[a];
      int16_t sb = fl->slot_shadow[b];
      int cond = float_cond_for_op(op);
      if (sa < 0 || sb < 0 || cond < 0) return false;
      int da = fl_load_double(e, fl, sa, 0, 9);
      int db = fl_load_double(e, fl, sb, 1, 10);
      emit(e, enc_fcmp_d(da, db));
      uint32_t len = (uint32_t)bc_instr_len(op);
      if (len > 0 && pc + len < fl->end_pc) {
        const uint8_t *cn = e->bc + pc + len;
        uint32_t offn = (pc + len) - fl->header;
        if ((cn[0] == OP_JZ || cn[0] == OP_JNZ) &&
            (fl->iclass[offn] & FL_IC_SKIP_FLAG)) {
          int bcond = float_cond_for_op(op);
          if (cn[0] == OP_JZ) {
            bcond = float_negate_cond(bcond);
          }
          int32_t target = 0;
          if (bcond < 0 ||
              !bc_branch_info(cn, pc + len, &target) || target < 0 ||
              (uint32_t)target > e->bc_len) {
            return false;
          }
          uint32_t br = emit(e, enc_b_cond(bcond));
          if (!floop_record_branch(e, fl, pc + len, br, FIX_BCC,
                                   target)) {
            return false;
          }
          return true;
        }
      }
      emit_mov_w_imm(e, 4, TJ_TRUE);
      emit_mov_w_imm(e, 5, TJ_FALSE);
      emit(e, enc_csel_w(4, 4, 5, cond));
      emit(e, enc_str_w(4, 20, (int)dst * 4));
      return true;
    }
    case FL_IC_NEG_F64: {
      uint32_t dst = dst0;
      uint32_t src = fl->op_a[off] != 0xFFu ? fl->op_a[off] : c[2];
      if (dst >= e->fn->nregs || src >= e->fn->nregs) return false;
      int16_t sd = fl->slot_shadow[dst];
      int16_t ss = fl->slot_shadow[src];
      if (sd < 0 || ss < 0) return false;
      int da = fl_load_double(e, fl, ss, 0, 9);
      bool dst_dreg = fl_shadow_is_dreg(fl, sd);
      int dd = dst_dreg ? fl_shadow_dreg(fl, sd) : 2;
      emit(e, enc_fneg_d(dd, da));
      if (!dst_dreg) {
        emit(e, enc_fmov_x_d(9, 2));
        emit(e, enc_str_x(9, 31, fl_stack_shadow_off(e, fl, sd)));
      }
      return true;
    }
    default:
      return false;
  }
}

static bool floop_record_branch(JE *e, FLoopSpec *fl, uint32_t pc,
                                uint32_t instr, uint8_t kind,
                                int32_t target) {
  if ((uint32_t)target >= fl->header &&
      (uint32_t)target < fl->end_pc) {
    if ((uint32_t)target == fl->header) {
      fixup_local(e, instr, fl->body_idx, kind);
    } else {
      fixup_bc(e, instr, target, kind, 0);
    }
    return true;
  }
  FLoopExitBox *eb = NULL;
  if (floop_find_exit_pc(fl, pc, &eb)) {
    if (eb->branch_pending) {
      return false;
    }
    eb->branch_instr = instr;
    eb->branch_kind = kind;
    eb->branch_pending = true;
    return true;
  }
  fixup_bc(e, instr, target, kind, 0);
  return true;
}

/*
 * Exit edges live in small shared stubs at the end of the loop body: box
 * only the f64 values live at the destination back into VM slots, then jump
 * to the regular bytecode translation.  Dead temporaries cost nothing.
 */
static bool emit_fmloop_exit_stubs(JE *e, FLoopSpec *fl) {
  if (fl->nexits == 0) {
    return true;
  }
  uint32_t skip = emit(e, enc_b());
  for (uint32_t i = 0; i < fl->nexits; i++) {
    FLoopExitBox *eb = &fl->exits[i];
    eb->stub_idx = e->len;
    if (!eb->branch_pending) {
      return false;
    }
    fixup_local(e, eb->branch_instr, eb->stub_idx, eb->branch_kind);
    for (uint8_t b = 0; b < eb->nbox; b++) {
      uint32_t slot = eb->box_slots[b];
      int16_t sh = fl->slot_shadow[slot];
      if (sh < 0 || slot >= e->fn->nregs) return false;
      if (!jit_get_cold_stub(e->vm, TJ_COLD_CALL_INDIRECT)) {
        return false;
      }
      if (fl_shadow_is_dreg(fl, sh)) {
        emit(e, enc_fmov_x_d(2, fl_shadow_dreg(fl, sh)));
      } else {
        emit(e, enc_ldr_x(2, 31, fl_stack_shadow_off(e, fl, sh)));
      }
      emit(e, enc_mov_x(0, 19));
      emit_mov_w_imm(e, 1, HJ_F64);
      emit_rt_helper_load(e, 17, 19, TJ_RT_HELPER_MAKE_NUMBER_RAW);
      emit_stub_ldr(
          e, 16,
          (int)offsetof(VM, cold_stubs) +
              (int)TJ_COLD_CALL_INDIRECT * 8,
          TJ_JIT_RELOC_COLD_STUB, TJ_COLD_CALL_INDIRECT);
      emit(e, enc_blr(16));
      emit(e, enc_str_w(0, 20, (int)slot * 4));
      if (e->oom) return false;
    }
    int32_t target = 0;
    if (!bc_branch_info(e->bc + eb->pc, eb->pc, &target) || target < 0 ||
        (uint32_t)target > e->bc_len) {
      return false;
    }
    uint32_t br = emit(e, enc_b());
    fixup_bc(e, br, target, FIX_B, 0);
    if (e->oom) return false;
  }
  uint32_t after = e->len;
  fixup_local(e, skip, after, FIX_B);
  return !e->oom;
}

static LoopSpec *loop_find_start(JE *e, uint32_t pc) {
  for (uint32_t i = 0; i < e->nloops; i++) {
    if (e->loops[i].header == pc) {
      return &e->loops[i];
    }
  }
  return NULL;
}

static LoopSite *loop_find_site(LoopSpec *ls, uint32_t pc) {
  for (uint32_t i = 0; i < ls->nsites; i++) {
    if (ls->sites[i].pc == pc) {
      return &ls->sites[i];
    }
  }
  return NULL;
}

static uint32_t cold_deopt(JE *e, uint32_t pc_rel) {
  for (uint32_t i = 0; i < e->ncolds; i++) {
    if (e->colds[i].kind == COLD_DEOPT && e->colds[i].imm == pc_rel) {
      return i;
    }
  }
  uint32_t idx = cold_add(e, COLD_DEOPT, -1);
  if (!e->oom) {
    e->colds[idx].imm = pc_rel;
  }
  return idx;
}

static int loop_meta_base_reg(uint8_t m) {
  return m == 0 ? 13 : m == 1 ? 15 : m == 2 ? 17 : -1;
}

static int loop_meta_len_reg(uint8_t m) {
  return m == 0 ? 14 : m == 1 ? 16 : -1;
}

static int loop_meta_len_off(const JE *e, uint8_t m) {
  return m == 2 ? (int)e->loop_spill_off
                : m == 3 ? (int)e->loop_spill_off + 4 : -1;
}

static int loop_meta_base_off(const JE *e, uint8_t m) {
  return m == 3 ? (int)e->loop_spill_off + 8 : -1;
}

static void loop_store_len(JE *e, uint8_t m, int reg) {
  int lr = loop_meta_len_reg(m);
  if (lr >= 0) {
    if (lr != reg) {
      emit(e, enc_mov_w(lr, reg));
    }
    return;
  }
  int off = loop_meta_len_off(e, m);
  if (off < 0 || off >= 16380) {
    e->oom = true;
    return;
  }
  emit(e, enc_str_w(reg, 31, off));
}

static void loop_store_base(JE *e, uint8_t m, int reg) {
  int br = loop_meta_base_reg(m);
  if (br >= 0) {
    if (br != reg) {
      emit(e, enc_mov_x(br, reg));
    }
    return;
  }
  int off = loop_meta_base_off(e, m);
  if (off < 0 || off >= 32760) {
    e->oom = true;
    return;
  }
  emit(e, enc_str_x(reg, 31, off));
}

static void loop_load_len(JE *e, uint8_t m, int reg) {
  int off = loop_meta_len_off(e, m);
  if (off < 0 || off >= 16380) {
    e->oom = true;
    return;
  }
  emit(e, enc_ldr_w(reg, 31, off));
}

static void loop_load_base(JE *e, uint8_t m, int reg) {
  int off = loop_meta_base_off(e, m);
  if (off < 0 || off >= 32760) {
    e->oom = true;
    return;
  }
  emit(e, enc_ldr_x(reg, 31, off));
}

static void emit_loop_guard_for(JE *e, LoopSpec *ls, uint32_t deopt_pc) {
  for (uint8_t m = 0; m < ls->nmeta; m++) {
    uint32_t deopt = cold_deopt(e, deopt_pc);
    if (e->oom) {
      return;
    }
    uint8_t root = ls->meta[m].root;
    uint8_t kind = ls->meta[m].kind;
    emit(e, enc_ldr_w(0, 20, (int)root * 4));
    emit(e, enc_lsr_w(1, 0, 29));
    emit(e, enc_cmp_w_imm(1, TJ_TAG_HEAP));
    emit_cold_bcc(e, deopt, CC_NE);
    emit(e, enc_lsl_w(1, 0, 3));
    emit(e, enc_lsr_w(1, 1, 3));
    emit(e, enc_ldr_x(2, 19, (int)offsetof(VM, heap)));
    emit(e, enc_add_x_reg(2, 2, 1, 2));
    emit(e, enc_ldr_w(3, 2, 0));
    emit(e, enc_lsr_w(4, 3, 27));
    if (kind == TJ_FB_ARRAY) {
      emit(e, enc_cmp_w_imm(4, HJ_ARRAY));
      emit_cold_bcc(e, deopt, CC_NE);
      emit(e, enc_lsl_w(5, 3, 5));
      emit(e, enc_lsr_w(5, 5, 5));
      loop_store_len(e, m, 5);
      emit(e, enc_add_x_imm(5, 2, 4));
      loop_store_base(e, m, 5);
    } else {
      uint32_t ek = kind & 0x0Fu;
      uint8_t hi = kind & 0xF0u;
      emit(e, enc_cmp_w_imm(4, HJ_TYPED_ARRAY));
      emit_cold_bcc(e, deopt, CC_NE);
      if (hi == TJ_FB_RAW_PTR_BASE || hi == TJ_FB_RAW_SLICE_BASE) {
        uint32_t mark = (hi == TJ_FB_RAW_PTR_BASE)
                            ? HJ_RAW_PTR_MARK
                            : HJ_RAW_SLICE_MARK;
        emit_mov_w_imm(e, 5, mark + ek);
        emit(e, enc_ldr_w(6, 2, 4));
        emit(e, enc_cmp_w_reg(6, 5));
        emit_cold_bcc(e, deopt, CC_NE);
        emit(e, enc_ldr_w(4, 2, 8));
        emit(e, enc_ldr_w(5, 2, 12));
        emit(e, enc_lsl_x(5, 5, 32));
        emit(e, enc_orr_x(4, 4, 5));
        emit(e, enc_cmp_x_imm(4, 0));
        emit_cold_bcc(e, deopt, CC_EQ);
        loop_store_base(e, m, 4);
        if (hi == TJ_FB_RAW_SLICE_BASE) {
          emit(e, enc_lsl_w(5, 3, 5));
          emit(e, enc_lsr_w(5, 5, 5));
          loop_store_len(e, m, 5);
        }
      } else {
        emit(e, enc_ldr_w(5, 2, 4));
        emit(e, enc_cmp_w_imm(5, ek));
        emit_cold_bcc(e, deopt, CC_NE);
        emit(e, enc_lsl_w(5, 3, 5));
        emit(e, enc_lsr_w(5, 5, 5));
        loop_store_len(e, m, 5);
        emit(e, enc_add_x_imm(5, 2, 8));
        loop_store_base(e, m, 5);
      }
    }
  }
}

static void emit_loop_guard(JE *e, LoopSpec *ls) {
  emit_loop_guard_for(e, ls, ls->header);
}

static int raw_elem_shift(uint32_t ek) {
  uint32_t es = hj_typed_elem_size(ek);
  return es == 1u ? 0 : es == 2u ? 1 : es == 4u ? 2 : 3;
}

/*
 * Materialize a 2-cell heap numeric (i32/u32/f32) from the raw payload in
 * w2.  Uses scratch w3..w7 only and deopts when the young generation is full;
 * the interpreter then performs the allocation/GC safely.
 */
static void emit_spec_make_2cell_number(JE *e, uint32_t hkind,
                                        uint32_t dst, uint32_t deopt) {
  emit(e, enc_ldr_w(3, 19, (int)offsetof(VM, small_free2)));
  emit(e, enc_cmn_w_imm(3, 1));
  uint32_t bump = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_ldr_x(4, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(5, 4, 3, 2));
  emit(e, enc_ldr_w(6, 5, 4));
  emit(e, enc_str_w(6, 19, (int)offsetof(VM, small_free2)));
  emit_mov_w_imm(e, 6, hkind << HJ_KIND_SHIFT);
  emit(e, enc_str_w(6, 5, 0));
  emit(e, enc_str_w(2, 5, 4));
  emit(e, enc_ldr_w(6, 19, (int)offsetof(VM, heap_allocs)));
  emit(e, enc_add_w_imm(6, 6, 1));
  emit(e, enc_str_w(6, 19, (int)offsetof(VM, heap_allocs)));
  emit_mov_w_imm(e, 6, TJ_TAG_HEAP << TJ_TAG_SHIFT);
  emit(e, enc_orr_w(3, 3, 6));
  emit(e, enc_str_w(3, 20, (int)dst * 4));
  uint32_t done_br = e->len;
  emit(e, enc_b());

  fixup_local(e, bump, e->len, FIX_BCC);
  emit(e, enc_ldr_w(3, 19, (int)offsetof(VM, heap_used)));
  emit(e, enc_add_w_imm(4, 3, 2));
  emit(e, enc_ldr_w(5, 19, (int)offsetof(VM, gc_young_limit)));
  emit(e, enc_cmp_w_reg(4, 5));
  emit_cold_bcc(e, deopt, CC_HI);
  emit(e, enc_ldr_x(5, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(6, 5, 3, 2));
  emit_mov_w_imm(e, 7, hkind << HJ_KIND_SHIFT);
  emit(e, enc_str_w(7, 6, 0));
  emit(e, enc_str_w(2, 6, 4));
  emit(e, enc_str_w(4, 19, (int)offsetof(VM, heap_used)));
  emit(e, enc_ldr_w(7, 19, (int)offsetof(VM, heap_allocs)));
  emit(e, enc_add_w_imm(7, 7, 1));
  emit(e, enc_str_w(7, 19, (int)offsetof(VM, heap_allocs)));
  emit(e, enc_ldr_w(7, 19, (int)offsetof(VM, heap_peak_used)));
  emit(e, enc_cmp_w_reg(4, 7));
  emit(e, enc_csel_w(7, 4, 7, CC_HI));
  emit(e, enc_str_w(7, 19, (int)offsetof(VM, heap_peak_used)));
  emit_mov_w_imm(e, 7, TJ_TAG_HEAP << TJ_TAG_SHIFT);
  emit(e, enc_orr_w(3, 3, 7));
  emit(e, enc_str_w(3, 20, (int)dst * 4));
  uint32_t done_idx = e->len;
  fixup_local(e, done_br, done_idx, FIX_B);
}

/*
 * Store into an i32/u32/f32 element addressed by x1.  The TjValue is in w2.
 * Fast path accepts a matching heap numeric object or a tag-0 int; anything
 * else deopts so the interpreter can apply its full coercion/range rules.
 */
static void emit_spec_store_2cell_number(JE *e, uint32_t hkind,
                                         uint32_t deopt) {
  emit(e, enc_lsr_w(3, 2, 29));
  emit(e, enc_cmp_w_imm(3, 0));
  uint32_t int_br = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_cmp_w_imm(3, 2));
  emit_cold_bcc(e, deopt, CC_NE);
  emit(e, enc_lsl_w(3, 2, 3));
  emit(e, enc_lsr_w(3, 3, 3));
  emit(e, enc_ldr_x(4, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(4, 4, 3, 2));
  emit(e, enc_ldr_w(3, 4, 0));
  emit(e, enc_lsr_w(3, 3, 27));
  emit(e, enc_cmp_w_imm(3, hkind));
  emit_cold_bcc(e, deopt, CC_NE);
  emit(e, enc_ldr_w(3, 4, 4));
  emit(e, enc_str_w(3, 1, 0));
  uint32_t done_br = e->len;
  emit(e, enc_b());
  fixup_local(e, int_br, e->len, FIX_BCC);
  if (hkind == HJ_F32) {
    emit_cold_b(e, deopt);
  } else {
    emit(e, enc_lsl_w(3, 2, 3));
    emit(e, enc_asr_w(3, 3, 3));
    if (hkind == HJ_U32) {
      emit(e, enc_cmp_w_imm(3, 0));
      emit_cold_bcc(e, deopt, CC_LT);
    }
    emit(e, enc_str_w(3, 1, 0));
  }
  uint32_t done_idx = e->len;
  fixup_local(e, done_br, done_idx, FIX_B);
}

static void emit_spec_getidx(JE *e, const LoopSite *site, uint32_t dst,
                             uint32_t idx) {
  uint32_t deopt = cold_deopt(e, site->pc);
  if (e->oom) {
    return;
  }
  uint8_t meta = site->meta;
  int len_reg = loop_meta_len_reg(meta);
  uint8_t kind = site->kind;
  uint8_t hi = kind & 0xF0u;
  bool raw_ptr = (hi == TJ_FB_RAW_PTR_BASE);
  bool raw_slice = (hi == TJ_FB_RAW_SLICE_BASE);
  emit(e, enc_ldr_w(0, 20, (int)idx * 4));
  emit(e, enc_lsr_w(1, 0, 29));
  emit_cold_cbnz(e, deopt, 1);
  emit(e, enc_lsl_w(0, 0, 3));
  emit(e, enc_asr_w(0, 0, 3));
  emit(e, enc_cmp_w_imm(0, 0));
  emit_cold_bcc(e, deopt, CC_LT);
  if (!raw_ptr) {
    if (len_reg >= 0) {
      emit(e, enc_cmp_w_reg(0, len_reg));
    } else {
      loop_load_len(e, meta, 1);
      if (e->oom) {
        return;
      }
      emit(e, enc_cmp_w_reg(0, 1));
    }
    emit_cold_bcc(e, deopt, CC_CS);
  }
  int base_reg = loop_meta_base_reg(meta);
  if (base_reg < 0) {
    loop_load_base(e, meta, 1);
    if (e->oom) {
      return;
    }
    base_reg = 1;
  }

  if (kind == TJ_FB_ARRAY) {
    emit(e, enc_add_x_reg(1, base_reg, 0, 2));
    emit(e, enc_ldr_w(2, 1, 0));
    emit(e, enc_str_w(2, 20, (int)dst * 4));
    return;
  }
  uint32_t ek = kind & 0x0Fu;
  if (!raw_ptr && !raw_slice) {
    if (ek == NUM_I32 || ek == NUM_U32 || ek == NUM_F32) {
      uint32_t hkind = ek == NUM_I32 ? HJ_I32
                       : ek == NUM_U32 ? HJ_U32
                                       : HJ_F32;
      emit(e, enc_add_x_reg(1, base_reg, 0, 2));
      emit(e, enc_ldr_w(2, 1, 0));
      emit_spec_make_2cell_number(e, hkind, dst, deopt);
      return;
    }
    int shift = (ek == NUM_U8 || ek == NUM_I8) ? 0 : 1;
    emit(e, enc_add_x_reg(1, base_reg, 0, shift));
    if (ek == NUM_U8) {
      emit(e, enc_ldrb_w(2, 1, 0));
      emit_mov_w_imm(e, 3, 0x70000000u);
      emit(e, enc_orr_w(2, 3, 2));
    } else if (ek == NUM_I8) {
      emit(e, enc_ldrb_w(2, 1, 0));
      emit(e, enc_sbfm_w(2, 2, 0, 7));
      emit(e, enc_lsl_w(2, 2, 5));
      emit(e, enc_lsr_w(2, 2, 5));
      emit_mov_w_imm(e, 3, 0x60000000u);
      emit(e, enc_orr_w(2, 3, 2));
    } else if (ek == NUM_U16) {
      emit(e, enc_ldrh_w(2, 1, 0));
      emit_mov_w_imm(e, 3, 0x78000000u);
      emit(e, enc_orr_w(2, 3, 2));
    } else {
      emit(e, enc_ldrh_w(2, 1, 0));
      emit(e, enc_sbfm_w(2, 2, 0, 15));
      emit(e, enc_lsl_w(2, 2, 5));
      emit(e, enc_lsr_w(2, 2, 5));
      emit_mov_w_imm(e, 3, 0x68000000u);
      emit(e, enc_orr_w(2, 3, 2));
    }
    emit(e, enc_str_w(2, 20, (int)dst * 4));
    return;
  }

  /* Raw ptr/slice guarded-loop read. */
  int shift = raw_elem_shift(ek);
  emit(e, enc_add_x_reg(1, base_reg, 0, shift));
  if (ek == NUM_INT29) {
    emit(e, enc_ldr_w(2, 1, 0));
    emit(e, enc_lsl_w(2, 2, 3));
    emit(e, enc_lsr_w(2, 2, 3));
    emit(e, enc_str_w(2, 20, (int)dst * 4));
  } else if (ek == NUM_U8) {
    emit(e, enc_ldrb_w(2, 1, 0));
    emit_mov_w_imm(e, 3, 0x70000000u);
    emit(e, enc_orr_w(2, 3, 2));
    emit(e, enc_str_w(2, 20, (int)dst * 4));
  } else if (ek == NUM_I8) {
    emit(e, enc_ldrb_w(2, 1, 0));
    emit(e, enc_sbfm_w(2, 2, 0, 7));
    emit(e, enc_lsl_w(2, 2, 5));
    emit(e, enc_lsr_w(2, 2, 5));
    emit_mov_w_imm(e, 3, 0x60000000u);
    emit(e, enc_orr_w(2, 3, 2));
    emit(e, enc_str_w(2, 20, (int)dst * 4));
  } else if (ek == NUM_U16) {
    emit(e, enc_ldrh_w(2, 1, 0));
    emit_mov_w_imm(e, 3, 0x78000000u);
    emit(e, enc_orr_w(2, 3, 2));
    emit(e, enc_str_w(2, 20, (int)dst * 4));
  } else if (ek == NUM_I16) {
    emit(e, enc_ldrh_w(2, 1, 0));
    emit(e, enc_sbfm_w(2, 2, 0, 15));
    emit(e, enc_lsl_w(2, 2, 5));
    emit(e, enc_lsr_w(2, 2, 5));
    emit_mov_w_imm(e, 3, 0x68000000u);
    emit(e, enc_orr_w(2, 3, 2));
    emit(e, enc_str_w(2, 20, (int)dst * 4));
  } else {
    /* i32/u32/f32: inline 2-cell heap numeric allocation. */
    uint32_t hkind = ek == NUM_I32 ? HJ_I32
                     : ek == NUM_U32 ? HJ_U32
                                     : HJ_F32;
    emit(e, enc_ldr_w(2, 1, 0));
    emit_spec_make_2cell_number(e, hkind, dst, deopt);
  }
}

static void emit_spec_setidx(JE *e, const LoopSite *site, uint32_t idx,
                             uint32_t val) {
  uint32_t deopt = cold_deopt(e, site->pc);
  if (e->oom) {
    return;
  }
  uint8_t meta = site->meta;
  int len_reg = loop_meta_len_reg(meta);
  uint8_t kind = site->kind;
  uint8_t hi = kind & 0xF0u;
  bool raw_ptr = (hi == TJ_FB_RAW_PTR_BASE);
  bool raw_slice = (hi == TJ_FB_RAW_SLICE_BASE);
  emit(e, enc_ldr_w(0, 20, (int)idx * 4));
  emit(e, enc_lsr_w(1, 0, 29));
  emit_cold_cbnz(e, deopt, 1);
  emit(e, enc_lsl_w(0, 0, 3));
  emit(e, enc_asr_w(0, 0, 3));
  emit(e, enc_cmp_w_imm(0, 0));
  emit_cold_bcc(e, deopt, CC_LT);
  if (!raw_ptr) {
    if (len_reg >= 0) {
      emit(e, enc_cmp_w_reg(0, len_reg));
    } else {
      loop_load_len(e, meta, 1);
      if (e->oom) {
        return;
      }
      emit(e, enc_cmp_w_reg(0, 1));
    }
    emit_cold_bcc(e, deopt, CC_CS);
  }
  int base_reg = loop_meta_base_reg(meta);
  if (base_reg < 0) {
    loop_load_base(e, meta, 1);
    if (e->oom) {
      return;
    }
    base_reg = 1;
  }
  emit(e, enc_ldr_w(2, 20, (int)val * 4));

  if (kind == TJ_FB_ARRAY) {
    emit(e, enc_add_x_reg(1, base_reg, 0, 2));
    emit(e, enc_str_w(2, 1, 0));
    return;
  }
  uint32_t ek = kind & 0x0Fu;
  if (!raw_ptr && !raw_slice) {
    if (ek == NUM_I32 || ek == NUM_U32 || ek == NUM_F32) {
      uint32_t hkind = ek == NUM_I32 ? HJ_I32
                       : ek == NUM_U32 ? HJ_U32
                                       : HJ_F32;
      emit(e, enc_add_x_reg(1, base_reg, 0, 2));
      emit_spec_store_2cell_number(e, hkind, deopt);
      return;
    }
    emit(e, enc_lsr_w(3, 2, 29));
    emit_cold_cbnz(e, deopt, 3);
    if (ek == NUM_U8) {
      emit(e, enc_cmp_w_imm(2, 256));
      emit_cold_bcc(e, deopt, CC_CS);
    } else if (ek == NUM_U16) {
      emit_mov_w_imm(e, 3, 65536u);
      emit(e, enc_cmp_w_reg(2, 3));
      emit_cold_bcc(e, deopt, CC_CS);
    } else {
      emit(e, enc_lsl_w(3, 2, 3));
      emit(e, enc_asr_w(3, 3, 3));
      if (ek == NUM_I8) {
        emit(e, enc_add_w_imm(4, 3, 128));
        emit(e, enc_cmp_w_imm(4, 256));
        emit_cold_bcc(e, deopt, CC_CS);
      } else {
        emit_mov_w_imm(e, 4, 32768u);
        emit(e, enc_add_w_reg(4, 3, 4));
        emit_mov_w_imm(e, 5, 65536u);
        emit(e, enc_cmp_w_reg(4, 5));
        emit_cold_bcc(e, deopt, CC_CS);
      }
    }
    int shift = (ek == NUM_U8 || ek == NUM_I8) ? 0 : 1;
    emit(e, enc_add_x_reg(1, base_reg, 0, shift));
    if (shift == 0) {
      emit(e, enc_strb_w(2, 1, 0));
    } else {
      emit(e, enc_strh_w(2, 1, 0));
    }
    return;
  }

  /* Raw ptr/slice guarded-loop write. */
  int shift = raw_elem_shift(ek);
  emit(e, enc_add_x_reg(1, base_reg, 0, shift));
  if (ek == NUM_INT29 || ek == NUM_I8 || ek == NUM_I16 ||
      ek == NUM_U8 || ek == NUM_U16) {
    emit(e, enc_lsr_w(3, 2, 29));
    emit_cold_cbnz(e, deopt, 3);
    if (ek == NUM_U8) {
      emit(e, enc_cmp_w_imm(2, 256));
      emit_cold_bcc(e, deopt, CC_CS);
    } else if (ek == NUM_U16) {
      emit_mov_w_imm(e, 3, 65536u);
      emit(e, enc_cmp_w_reg(2, 3));
      emit_cold_bcc(e, deopt, CC_CS);
    } else if (ek != NUM_INT29) {
      emit(e, enc_lsl_w(3, 2, 3));
      emit(e, enc_asr_w(3, 3, 3));
      if (ek == NUM_I8) {
        emit(e, enc_add_w_imm(4, 3, 128));
        emit(e, enc_cmp_w_imm(4, 256));
        emit_cold_bcc(e, deopt, CC_CS);
      } else {
        emit_mov_w_imm(e, 4, 32768u);
        emit(e, enc_add_w_reg(4, 3, 4));
        emit_mov_w_imm(e, 5, 65536u);
        emit(e, enc_cmp_w_reg(4, 5));
        emit_cold_bcc(e, deopt, CC_CS);
      }
    }
    if (ek == NUM_U8 || ek == NUM_I8) {
      emit(e, enc_strb_w(2, 1, 0));
    } else if (ek == NUM_U16 || ek == NUM_I16) {
      emit(e, enc_strh_w(2, 1, 0));
    } else {
      emit(e, enc_lsl_w(3, 2, 3));
      emit(e, enc_asr_w(3, 3, 3));
      emit(e, enc_str_w(3, 1, 0));
    }
    return;
  }

  /* i32/u32/f32 guarded-loop write: matching heap kind or tag-0 int. */
  uint32_t hkind = ek == NUM_I32 ? HJ_I32
                   : ek == NUM_U32 ? HJ_U32
                                   : HJ_F32;
  emit_spec_store_2cell_number(e, hkind, deopt);
}

/*
 * Decode a numeric TjValue (int29 or small-int tag 3) into a signed 32-bit
 * integer.  Tags are validated by the caller.  Branchless: computes all four
 * small-int variants and selects by the 2-bit subkind with CSEL.
 */
static void emit_spec_decode(JE *e, int src, int tag, int out, int t0, int t1,
                             int t2, int t3, int t4, int t5) {
  emit(e, enc_lsl_w(t5, src, 3));
  emit(e, enc_asr_w(t5, t5, 3));
  emit(e, enc_lsr_w(t4, src, 27));
  emit(e, enc_ubfm_w(t4, t4, 0, 1));
  emit(e, enc_sbfm_w(t0, src, 0, 7));
  emit(e, enc_sbfm_w(t1, src, 0, 15));
  emit(e, enc_ubfm_w(t2, src, 0, 7));
  emit(e, enc_ubfm_w(t3, src, 0, 15));
  emit(e, enc_mov_w(out, t0));
  emit(e, enc_cmp_w_imm(t4, 1));
  emit(e, enc_csel_w(out, t1, out, CC_EQ));
  emit(e, enc_cmp_w_imm(t4, 2));
  emit(e, enc_csel_w(out, t2, out, CC_EQ));
  emit(e, enc_cmp_w_imm(t4, 3));
  emit(e, enc_csel_w(out, t3, out, CC_EQ));
  emit(e, enc_cmp_w_imm(tag, 3));
  emit(e, enc_csel_w(out, out, t5, CC_EQ));
}

static int cmp_cond_for_op(uint8_t op) {
  switch ((TjOp)op) {
    case OP_EQ: return CC_EQ;
    case OP_NE: return CC_NE;
    case OP_LT: return CC_LT;
    case OP_LE: return CC_LE;
    case OP_GT: return CC_GT;
    case OP_GE: return CC_GE;
    default: return -1;
  }
}

/*
 * Specialized integer arithmetic / comparison inside a guarded loop.
 * Scratch registers avoid x13/w14/x15/w16 (hoisted array metadata) and issue
 * a cold deopt to the interpreter at this opcode on any guard failure.
 */
static void emit_spec_binop(JE *e, uint8_t op, uint32_t dst, uint32_t a,
                            uint32_t b, uint32_t pc_rel) {
  uint32_t deopt = cold_deopt(e, pc_rel);
  if (e->oom) {
    return;
  }
  emit(e, enc_ldr_w(0, 20, (int)a * 4));
  emit(e, enc_ldr_w(1, 20, (int)b * 4));
  int ccond = cmp_cond_for_op(op);
  if (ccond >= 0) {
    /* Hot fast path: small u8 (tag+subkind bits == 0b01110) vs int29. */
    emit(e, enc_lsr_w(2, 0, 27));
    emit(e, enc_cmp_w_imm(2, 14));
    uint32_t fb1 = e->len;
    emit(e, enc_b_cond(CC_NE));
    emit(e, enc_lsr_w(3, 1, 29));
    emit(e, enc_cmp_w_imm(3, 0));
    uint32_t fb2 = e->len;
    emit(e, enc_b_cond(CC_NE));
    emit(e, enc_ubfm_w(2, 0, 0, 7));
    emit(e, enc_lsl_w(3, 1, 3));
    emit(e, enc_asr_w(3, 3, 3));
    emit(e, enc_cmp_w_reg(2, 3));
    emit_mov_w_imm(e, 4, TJ_TRUE);
    emit_mov_w_imm(e, 5, TJ_FALSE);
    emit(e, enc_csel_w(4, 4, 5, ccond));
    emit(e, enc_str_w(4, 20, (int)dst * 4));
    uint32_t fast_done = e->len;
    emit(e, enc_b());
    uint32_t gen_idx = e->len;
    fixup_local(e, fb1, gen_idx, FIX_BCC);
    fixup_local(e, fb2, gen_idx, FIX_BCC);

    emit(e, enc_lsr_w(2, 0, 29));
    emit(e, enc_lsr_w(3, 1, 29));
    emit(e, enc_sub_w_imm(6, 2, 1));
    emit(e, enc_cmp_w_imm(6, 1));
    emit_cold_bcc(e, deopt, CC_LS);
    emit(e, enc_sub_w_imm(7, 3, 1));
    emit(e, enc_cmp_w_imm(7, 1));
    emit_cold_bcc(e, deopt, CC_LS);
    /* decode w0 -> w4, w1 -> w5 */
    emit_spec_decode(e, 0, 2, 4, 5, 6, 7, 8, 9, 10);
    emit_spec_decode(e, 1, 3, 5, 6, 7, 8, 9, 10, 11);
    emit(e, enc_cmp_w_reg(4, 5));
    emit_mov_w_imm(e, 6, TJ_TRUE);
    emit_mov_w_imm(e, 7, TJ_FALSE);
    emit(e, enc_csel_w(6, 6, 7, ccond));
    emit(e, enc_str_w(6, 20, (int)dst * 4));
    uint32_t done_idx = e->len;
    fixup_local(e, fast_done, done_idx, FIX_B);
    return;
  }

  /* Arithmetic requires two int29 values. */
  emit(e, enc_orr_w(2, 0, 1));
  emit(e, enc_lsr_w(2, 2, 29));
  emit_cold_cbnz(e, deopt, 2);
  emit(e, enc_lsl_w(0, 0, 3));
  emit(e, enc_asr_w(0, 0, 3));
  emit(e, enc_lsl_w(1, 1, 3));
  emit(e, enc_asr_w(1, 1, 3));
  switch ((TjOp)op) {
    case OP_ADD:
      emit(e, enc_add_w_reg(2, 0, 1));
      break;
    case OP_SUB:
      emit(e, enc_sub_w_reg(2, 0, 1));
      break;
    case OP_MUL: {
      emit(e, enc_smull_x_w(2, 0, 1));
      emit_mov_w_imm(e, 3, 0x10000000u);
      emit(e, enc_add_x_reg(4, 2, 3, 0));
      emit_mov_w_imm(e, 3, 0x1FFFFFFFu);
      emit(e, enc_cmp_x_reg(4, 3));
      emit_cold_bcc(e, deopt, CC_HI);
      emit(e, enc_lsl_w(2, 2, 3));
      emit(e, enc_lsr_w(2, 2, 3));
      emit(e, enc_str_w(2, 20, (int)dst * 4));
      return;
    }
    case OP_DIV: {
      uint32_t zi = emit(e, enc_cbz_w(1));
      cold_branch(e, deopt, zi, FIX_CBZ);
      emit(e, enc_sdiv_w(2, 0, 1));
      break;
    }
    case OP_MOD: {
      uint32_t zi = emit(e, enc_cbz_w(1));
      cold_branch(e, deopt, zi, FIX_CBZ);
      emit(e, enc_sdiv_w(3, 0, 1));
      emit(e, enc_msub_w(2, 3, 1, 0));
      break;
    }
    default:
      e->oom = true;
      return;
  }
  emit(e, enc_lsl_w(3, 2, 3));
  emit(e, enc_asr_w(3, 3, 3));
  emit(e, enc_cmp_w_reg(3, 2));
  emit_cold_bcc(e, deopt, CC_NE);
  emit(e, enc_lsl_w(2, 2, 3));
  emit(e, enc_lsr_w(2, 2, 3));
  emit(e, enc_str_w(2, 20, (int)dst * 4));
}

static void emit_spec_neg(JE *e, uint32_t dst, uint32_t src,
                          uint32_t pc_rel) {
  uint32_t deopt = cold_deopt(e, pc_rel);
  if (e->oom) {
    return;
  }
  emit(e, enc_ldr_w(0, 20, (int)src * 4));
  emit(e, enc_lsr_w(1, 0, 29));
  emit_cold_cbnz(e, deopt, 1);
  emit(e, enc_lsl_w(0, 0, 3));
  emit(e, enc_asr_w(0, 0, 3));
  emit(e, enc_sub_w_reg(1, 31, 0));
  emit(e, enc_lsl_w(2, 1, 3));
  emit(e, enc_asr_w(2, 2, 3));
  emit(e, enc_cmp_w_reg(2, 1));
  emit_cold_bcc(e, deopt, CC_NE);
  emit(e, enc_lsl_w(1, 1, 3));
  emit(e, enc_lsr_w(1, 1, 3));
  emit(e, enc_str_w(1, 20, (int)dst * 4));
}

static uint8_t op_dst_slot(uint8_t op, const uint8_t *c) {
  switch ((TjOp)op) {
    case OP_CONST:
    case OP_KEY:
    case OP_MOV:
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
    case OP_NEG:
    case OP_NOT:
    case OP_CALL:
    case OP_ARRAY:
    case OP_OBJ:
    case OP_GETIDX:
    case OP_GETPROP:
    case OP_ASM:
    case OP_CLOSURE:
    case OP_GETCAP:
    case OP_CALLV:
    case OP_CALLVA:
    case OP_GETGLOBAL:
      return c[1];
    default:
      return 0xFF;
  }
}

static void ir_apply_pre_events(JE *e, const IRPlan *plan, uint32_t *evp,
                                uint32_t pc, VLoc *cur,
                                uint8_t *dst_reg_out) {
  *dst_reg_out = 0;
  if (!plan) {
    return;
  }
  while (*evp < plan->nevents) {
    const IREvent *ev = &plan->events[*evp];
    if (ev->pc < pc) {
      (*evp)++;
      continue;
    }
    if (ev->pc != pc || ev->phase != 0) {
      break;
    }
    if (ev->kind == IR_EV_LOAD) {
      if (!(cur[ev->slot].kind == IR_LOC_REG &&
            cur[ev->slot].reg == ev->reg)) {
        emit(e, enc_ldr_w(ev->reg, 20, (int)ev->slot * 4));
        cur[ev->slot] = vloc_reg(ev->reg, ev->slot);
      }
    } else if (ev->kind == IR_EV_DEFREG) {
      *dst_reg_out = ev->reg;
    }
    (*evp)++;
  }
}

static void ir_apply_post_events(JE *e, const IRPlan *plan, uint32_t *evp,
                                 uint32_t pc, VLoc *cur) {
  if (!plan) {
    return;
  }
  while (*evp < plan->nevents) {
    const IREvent *ev = &plan->events[*evp];
    if (ev->pc != pc || ev->phase != 1) {
      break;
    }
    if (ev->kind == IR_EV_STORE) {
      emit(e, enc_str_w(ev->reg, 20, (int)ev->slot * 4));
      cur[ev->slot] = vloc_slot(ev->slot);
    }
    (*evp)++;
  }
}

static void ir_reset_locs(VLoc *cur, uint32_t nregs) {
  for (uint32_t i = 0; i < nregs; i++) {
    cur[i] = vloc_slot((uint8_t)i);
  }
}

static void emit_raw_hoist_entry(JE *e) {
  if (!e->hoist_valid) {
    return;
  }
  uint8_t kind = e->hoist_kind;
  uint8_t hi = kind & 0xF0u;
  uint32_t ek = kind & 0x0Fu;
  bool slice = (hi == TJ_FB_RAW_SLICE_BASE);
  uint32_t mark = (slice ? HJ_RAW_SLICE_MARK : HJ_RAW_PTR_MARK) + ek;
  uint32_t fail[10];
  uint32_t nfail = 0;

  emit(e, enc_ldr_w(0, 20, (int)e->hoist_param * 4));
  emit(e, enc_lsr_w(1, 0, 29));
  emit(e, enc_cmp_w_imm(1, TJ_TAG_HEAP));
  fail[nfail++] = e->len;
  emit(e, enc_b_cond(CC_NE));
  emit(e, enc_lsl_w(1, 0, 3));
  emit(e, enc_lsr_w(1, 1, 3));
  emit(e, enc_ldr_x(2, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(2, 2, 1, 2));
  emit(e, enc_ldr_w(3, 2, 0));
  emit(e, enc_lsr_w(4, 3, 27));
  emit(e, enc_cmp_w_imm(4, HJ_TYPED_ARRAY));
  fail[nfail++] = e->len;
  emit(e, enc_b_cond(CC_NE));
  emit_mov_w_imm(e, 5, mark);
  emit(e, enc_ldr_w(6, 2, 4));
  emit(e, enc_cmp_w_reg(6, 5));
  fail[nfail++] = e->len;
  emit(e, enc_b_cond(CC_NE));
  emit(e, enc_ldr_w(4, 2, 8));
  emit(e, enc_ldr_w(5, 2, 12));
  emit(e, enc_lsl_x(5, 5, 32));
  emit(e, enc_orr_x(4, 4, 5));
  emit(e, enc_cmp_x_imm(4, 0));
  fail[nfail++] = e->len;
  emit(e, enc_b_cond(CC_EQ));
  emit(e, enc_mov_x(22, 4));
  if (slice) {
    emit(e, enc_lsl_w(4, 3, 5));
    emit(e, enc_lsr_w(4, 4, 5));
    emit(e, enc_mov_w(23, 4));
  } else {
    emit_mov_w_imm(e, 23, 0);
  }
  emit_mov_w_imm(e, 24, 1);
  uint32_t done_br = e->len;
  emit(e, enc_b());

  uint32_t fail_idx = e->len;
  for (uint32_t i = 0; i < nfail; i++) {
    fixup_local(e, fail[i], fail_idx, FIX_BCC);
  }
  emit_mov_w_imm(e, 24, 0);
  fixup_local(e, done_br, e->len, FIX_B);
}

static uint8_t emit_call_spill_cur(JE *e, VLoc *cur, uint32_t nregs,
                                   uint8_t *sregs, uint8_t *sslots) {
  uint8_t n = 0;
  for (uint32_t slot = 0; slot < nregs && slot < 256u; slot++) {
    if (cur[slot].kind != IR_LOC_REG) {
      continue;
    }
    uint8_t reg = cur[slot].reg;
    emit(e, enc_str_w(reg, 20, (int)slot * 4));
    if (n < 16u) {
      sregs[n] = reg;
      sslots[n] = (uint8_t)slot;
      n++;
    }
  }
  return n;
}

static void emit_call_reload_cur(JE *e, const uint8_t *sregs,
                                 const uint8_t *sslots, uint8_t n) {
  for (uint8_t i = 0; i < n; i++) {
    emit(e, enc_ldr_w(sregs[i], 20, (int)sslots[i] * 4));
  }
}

static void fast_record_fail(JE *e, uint32_t instr) {
  if (e->nfast_fail >=
      (uint8_t)(sizeof(e->fast_fail) / sizeof(e->fast_fail[0]))) {
    e->oom = true;
    return;
  }
  e->fast_fail[e->nfast_fail++] = instr;
}

static uint32_t fast_bcond(JE *e, int cc) {
  uint32_t instr = emit(e, enc_b_cond(cc));
  fast_record_fail(e, instr);
  return instr;
}

/*
 * Normal-ABI entry for a fast recursive function:
 *   x0 = VM *, x1 = TjValue *regs (caller VM frame with args)
 * Decodes the raw wrapper parameter once, checks non-heap scalar args,
 * pushes one VM-stack root slot for the wrapper, and calls the internal
 * register-argument entry.  Any guard failure runs the interpreter on the
 * existing VM frame via tj_rt_deopt().
 */
static void emit_fast_boundary_entry(JE *e) {
  const TjFunc *fn = e->fn;
  if (fn->arity == 0 || fn->arity > 4u) {
    e->oom = true;
    return;
  }
  emit(e, enc_sub_sp_imm(64u));
  emit(e, enc_stp_x(19, 22, 31, 0));
  emit(e, enc_stp_x(30, 25, 31, 16));
  emit(e, enc_stp_x(23, 24, 31, 32));
  emit(e, enc_mov_x(19, 0));
  emit(e, enc_mov_x(2, 1));
  for (uint32_t i = 0; i < fn->arity; i++) {
    emit(e, enc_ldr_w((int)(9u + i), 2, (int)i * 4));
  }
  uint8_t kind = e->hoist_kind;
  uint32_t ek = kind & 0x0Fu;
  bool slice = (kind & 0xF0u) == TJ_FB_RAW_SLICE_BASE;
  uint32_t mark = (slice ? HJ_RAW_SLICE_MARK : HJ_RAW_PTR_MARK) + ek;
  emit(e, enc_lsr_w(0, 9, 29));
  emit(e, enc_cmp_w_imm(0, TJ_TAG_HEAP));
  fast_bcond(e, CC_NE);
  emit(e, enc_lsl_w(0, 9, 3));
  emit(e, enc_lsr_w(0, 0, 3));
  emit(e, enc_ldr_x(3, 19, (int)offsetof(VM, heap)));
  emit(e, enc_add_x_reg(3, 3, 0, 2));
  emit(e, enc_ldr_w(4, 3, 0));
  emit(e, enc_lsr_w(4, 4, 27));
  emit(e, enc_cmp_w_imm(4, HJ_TYPED_ARRAY));
  fast_bcond(e, CC_NE);
  emit_mov_w_imm(e, 5, mark);
  emit(e, enc_ldr_w(6, 3, 4));
  emit(e, enc_cmp_w_reg(6, 5));
  fast_bcond(e, CC_NE);
  emit(e, enc_ldr_w(4, 3, 8));
  emit(e, enc_ldr_w(5, 3, 12));
  emit(e, enc_lsl_x(5, 5, 32));
  emit(e, enc_orr_x(4, 4, 5));
  emit(e, enc_cmp_x_imm(4, 0));
  fast_bcond(e, CC_EQ);
  emit(e, enc_mov_x(22, 4));
  if (slice) {
    emit(e, enc_ldr_w(4, 3, 0));
    emit(e, enc_lsl_w(4, 4, 5));
    emit(e, enc_lsr_w(4, 4, 5));
    emit(e, enc_mov_w(23, 4));
  } else {
    emit_mov_w_imm(e, 23, 0);
  }
  emit_mov_w_imm(e, 24, 1);
  if (e->fast_unboxed) {
    for (uint32_t i = 1; i < fn->arity; i++) {
      emit(e, enc_lsr_w(0, (int)(9u + i), 29));
      emit(e, enc_cmp_w_imm(0, TJ_TAG_INT));
      fast_bcond(e, CC_NE);
      emit(e, enc_lsl_w((int)(9u + i), (int)(9u + i), 3));
      emit(e, enc_asr_w((int)(9u + i), (int)(9u + i), 3));
    }
  } else {
    for (uint32_t i = 1; i < fn->arity; i++) {
      emit(e, enc_lsr_w(0, (int)(9u + i), 29));
      emit(e, enc_cmp_w_imm(0, TJ_TAG_HEAP));
      fast_bcond(e, CC_EQ);
    }
  }
  emit(e, enc_ldr_w(13, 19, (int)offsetof(VM, sp)));
  emit(e, enc_ldr_w(14, 19, (int)offsetof(VM, stack_cap)));
  emit(e, enc_cmp_w_reg(13, 14));
  e->fast_boundary_capacity = emit(e, enc_b_cond(CC_CS));
  emit(e, enc_mov_w(25, 13));
  emit(e, enc_ldr_x(15, 19, (int)offsetof(VM, stack)));
  emit(e, enc_add_x_reg(15, 15, 13, 2));
  emit(e, enc_str_w(9, 15, 0));
  emit(e, enc_add_w_imm(14, 13, 1));
  emit(e, enc_str_w(14, 19, (int)offsetof(VM, sp)));
  emit(e, enc_ldr_w(15, 19, (int)offsetof(VM, stack_peak)));
  emit(e, enc_cmp_w_reg(14, 15));
  emit(e, enc_csel_w(15, 14, 15, CC_HI));
  emit(e, enc_str_w(15, 19, (int)offsetof(VM, stack_peak)));
  e->fast_boundary_after_root = e->len;
  for (uint32_t i = 0; i < fn->arity; i++) {
    emit(e, enc_mov_w((int)i, (int)(9u + i)));
  }
  uint32_t call = emit(e, enc_bl());
  e->fast_boundary_call = call;
  if (e->fast_unboxed) {
    emit(e, enc_lsl_w(0, 0, 3));
    emit(e, enc_lsr_w(0, 0, 3));
  }
  /* Pop the single wrapper root slot and restore the caller's registers. */
  emit(e, enc_str_w(25, 19, (int)offsetof(VM, sp)));
  emit(e, enc_ldp_x(23, 24, 31, 32));
  emit(e, enc_ldp_x(30, 25, 31, 16));
  emit(e, enc_ldp_x(19, 22, 31, 0));
  emit(e, enc_add_sp_imm(64u));
  emit(e, A64_RET);
}

/*
 * Register-argument internal entry:
 *   w0..w3 = args (arg0 is a fresh raw wrapper TjValue)
 *   x19 = VM *, x22 = decoded raw base, w23 = slice len, w25 = root slot
 * Locals live in the native frame at x20 = sp + 16; no VM frame is built.
 */
static void emit_fast_internal_entry(JE *e) {
  e->fast_internal_idx = e->len;
  fixup_local(e, e->fast_boundary_call, e->fast_internal_idx, FIX_BL);
  const TjFunc *fn = e->fn;
  uint32_t frame = e->fast_frame_bytes;
  emit(e, enc_sub_sp_imm(frame));
  emit(e, enc_stp_x(20, 30, 31, 0));
  emit(e, enc_add_x_imm(20, 31, 16));
  if (!e->fast_skip_nilfill && !e->fast_unboxed) {
    emit_mov_w_imm(e, 14, TJ_NIL);
    uint32_t pairs = (uint32_t)fn->nregs / 2u;
    for (uint32_t i = 0; i < pairs; i++) {
      emit(e, enc_stp_w(14, 14, 20, (int)i * 8));
    }
    if (fn->nregs & 1u) {
      emit(e, enc_str_w(14, 20, (int)(fn->nregs - 1u) * 4));
    }
  }
  uint32_t first_arg = e->fast_unboxed ? 1u : 0u;
  for (uint32_t i = first_arg; i < fn->arity; i++) {
    emit(e, enc_str_w((int)i, 20, (int)i * 4));
  }
}

static void emit_fast_boundary_fail(JE *e) {
  if (e->nfast_fail == 0 && e->fast_boundary_capacity == 0) {
    return;
  }
  uint32_t idx = e->len;
  for (uint32_t i = 0; i < e->nfast_fail; i++) {
    fixup_local(e, e->fast_fail[i], idx, FIX_BCC);
  }
  if (e->nfast_fail) {
    emit(e, enc_ldr_x(3, 19, (int)offsetof(VM, stack)));
    emit(e, enc_sub_x_reg(3, 2, 3));
    emit(e, enc_lsr_w(3, 3, 2));
    emit(e, enc_mov_x(0, 19));
    emit_mov_w_imm(e, 1, e->fid);
    emit_mov_w_imm(e, 2, 0);
    emit_call_rt_helper(e, TJ_RT_HELPER_DEOPT);
    emit(e, enc_ldp_x(23, 24, 31, 32));
    emit(e, enc_ldp_x(30, 25, 31, 16));
    emit(e, enc_ldp_x(19, 22, 31, 0));
    emit(e, enc_add_sp_imm(64u));
    emit(e, A64_RET);
  }
  if (e->fast_boundary_capacity) {
    uint32_t cap_idx = e->len;
    fixup_local(e, e->fast_boundary_capacity, cap_idx, FIX_BCC);
    emit(e, enc_str_w(9, 31, 48));
    emit(e, enc_str_w(10, 31, 52));
    emit(e, enc_str_w(11, 31, 56));
    emit(e, enc_str_w(12, 31, 60));
    emit(e, enc_mov_x(0, 19));
    emit(e, enc_mov_w(1, 9));
    emit_call_rt_helper(e, TJ_RT_HELPER_FAST_PUSH_ROOT);
    emit(e, enc_mov_w(25, 0));
    emit(e, enc_ldr_w(9, 31, 48));
    emit(e, enc_ldr_w(10, 31, 52));
    emit(e, enc_ldr_w(11, 31, 56));
    emit(e, enc_ldr_w(12, 31, 60));
    uint32_t br = emit(e, enc_b());
    fixup_local(e, br, e->fast_boundary_after_root, FIX_B);
  }
}

static void emit_fast_unboxed_range_check(JE *e, uint32_t cold, int rd) {
  emit(e, enc_lsl_w(3, rd, 3));
  emit(e, enc_asr_w(3, 3, 3));
  emit(e, enc_cmp_w_reg(3, rd));
  emit_cold_bcc(e, cold, CC_NE);
}

static int fast_u_load(JE *e, VLoc l, int scratch) {
  if (l.kind == IR_LOC_REG) {
    return l.reg;
  }
  emit(e, enc_ldr_w(scratch, 20, (int)l.slot * 4));
  return scratch;
}

static int fast_u_dst(JE *e, VLoc d, int fallback_w) {
  if (d.kind == IR_LOC_REG) {
    return d.reg;
  }
  (void)e;
  return fallback_w;
}

static void fast_u_store_dst(JE *e, VLoc d, int rd) {
  if (d.kind != IR_LOC_REG) {
    emit(e, enc_str_w(rd, 20, (int)d.slot * 4));
  }
}

/* Binary int29 arithmetic / comparisons on native int32 slots. */
static void emit_fast_unboxed_binop(JE *e, uint8_t op, VLoc dst, VLoc a,
                                    VLoc b, int32_t resume_bc) {
  uint32_t cold = cold_add(e, COLD_BINOP_HELPER, resume_bc);
  if (e->oom) {
    return;
  }
  int ra = fast_u_load(e, a, 0);
  int rb = fast_u_load(e, b, 1);
  int rd = fast_u_dst(e, dst, 2);
  int ccond = cmp_cond_for_op(op);
  if (ccond >= 0) {
    emit(e, enc_cmp_w_reg(ra, rb));
    emit(e, enc_cset_w(rd, ccond));
    fast_u_store_dst(e, dst, rd);
    return;
  }
  switch ((TjOp)op) {
    case OP_ADD:
      emit(e, enc_add_w_reg(rd, ra, rb));
      break;
    case OP_SUB:
      emit(e, enc_sub_w_reg(rd, ra, rb));
      break;
    case OP_MUL: {
      emit(e, enc_smull_x_w(2, ra, rb));
      emit_mov_w_imm(e, 3, 0x10000000u);
      emit(e, enc_add_x_reg(4, 2, 3, 0));
      emit_mov_w_imm(e, 3, 0x1FFFFFFFu);
      emit(e, enc_cmp_x_reg(4, 3));
      emit_cold_bcc(e, cold, CC_HI);
      if (rd != 2) {
        emit(e, enc_mov_w(rd, 2));
      }
      break;
    }
    case OP_DIV:
      emit_cold_cbz(e, cold, rb);
      emit(e, enc_sdiv_w(rd, ra, rb));
      break;
    case OP_MOD:
      emit_cold_cbz(e, cold, rb);
      emit(e, enc_sdiv_w(3, ra, rb));
      emit(e, enc_msub_w(rd, 3, rb, ra));
      break;
    default:
      e->oom = true;
      return;
  }
  if (op != OP_MUL) {
    emit_fast_unboxed_range_check(e, cold, rd);
  }
  fast_u_store_dst(e, dst, rd);
}

static void emit_fast_unboxed_neg(JE *e, VLoc dst, VLoc src,
                                  int32_t resume_bc) {
  uint32_t cold = cold_add(e, COLD_BINOP_HELPER, resume_bc);
  if (e->oom) {
    return;
  }
  int ra = fast_u_load(e, src, 0);
  int rd = fast_u_dst(e, dst, 2);
  emit(e, enc_sub_w_reg(rd, 31, ra));
  emit_fast_unboxed_range_check(e, cold, rd);
  fast_u_store_dst(e, dst, rd);
}

static void emit_fast_unboxed_not(JE *e, VLoc dst, VLoc src,
                                  bool src_is_bool) {
  int ra = fast_u_load(e, src, 0);
  int rd = fast_u_dst(e, dst, 2);
  if (src_is_bool) {
    emit(e, enc_cmp_w_imm(ra, 0));
    emit(e, enc_cset_w(rd, CC_EQ));
  } else {
    /* Every non-wrapper integer value is truthy in TinyJIT. */
    emit_mov_w_imm(e, rd, 0);
  }
  fast_u_store_dst(e, dst, rd);
}

static void emit_fast_unboxed_getidx(JE *e, VLoc dst, VLoc idx,
                                     int32_t resume_bc) {
  uint32_t cold = cold_add(e, COLD_GETIDX, resume_bc);
  if (e->oom) {
    return;
  }
  int ri = fast_u_load(e, idx, 0);
  int rd = fast_u_dst(e, dst, 2);
  emit(e, enc_cmp_w_imm(ri, 0));
  emit_cold_bcc(e, cold, CC_LT);
  bool slice = (e->hoist_kind & 0xF0u) == TJ_FB_RAW_SLICE_BASE;
  if (slice) {
    emit(e, enc_cmp_w_reg(ri, 23));
    emit_cold_bcc(e, cold, CC_CS);
  }
  emit(e, enc_add_x_reg(1, 22, ri, 2));
  emit(e, enc_ldr_w(rd, 1, 0));
  emit(e, enc_lsl_w(rd, rd, 3));
  emit(e, enc_asr_w(rd, rd, 3));
  fast_u_store_dst(e, dst, rd);
}

static void emit_fast_unboxed_setidx(JE *e, VLoc idx, VLoc val,
                                     int32_t resume_bc) {
  uint32_t cold = cold_add(e, COLD_SETIDX, resume_bc);
  if (e->oom) {
    return;
  }
  int ri = fast_u_load(e, idx, 0);
  emit(e, enc_cmp_w_imm(ri, 0));
  emit_cold_bcc(e, cold, CC_LT);
  bool slice = (e->hoist_kind & 0xF0u) == TJ_FB_RAW_SLICE_BASE;
  if (slice) {
    emit(e, enc_cmp_w_reg(ri, 23));
    emit_cold_bcc(e, cold, CC_CS);
  }
  emit(e, enc_add_x_reg(1, 22, ri, 2));
  int rv = fast_u_load(e, val, 1);
  emit(e, enc_str_w(rv, 1, 0));
}

static void ir_plan_filter_fast_regs(IRPlan *plan) {
  if (!plan || !plan->ok || !plan->events) {
    return;
  }
  uint32_t out = 0;
  for (uint32_t i = 0; i < plan->nevents; i++) {
    IREvent ev = plan->events[i];
    if (ev.reg >= 22u && ev.reg <= 28u) {
      continue;
    }
    plan->events[out++] = ev;
  }
  plan->nevents = out;
}

/*
 * Small block-local bytecode-slot cache for unboxed native-fast functions.
 * Slots 0..nregs-1 are cached in caller-saved x9..x18; hot instructions keep
 * intermediate values in registers, while branch/call boundaries flush dirty
 * slots so the x20 native frame remains the canonical deopt image.
 */
static uint32_t fast_cache_used_regs(const VLoc *cur, uint32_t nregs) {
  uint32_t used = 0;
  for (uint32_t i = 0; i < nregs; i++) {
    if (cur[i].kind == IR_LOC_REG) {
      used |= 1u << (uint32_t)(cur[i].reg - 9u);
    }
  }
  return used;
}

static void fast_cache_flush_mask(JE *e, const VLoc *cur, uint32_t nregs,
                                  uint64_t *dirty, uint64_t mask) {
  for (uint32_t i = 0; i < nregs; i++) {
    if (((mask >> i) & 1u) && cur[i].kind == IR_LOC_REG &&
        ((*dirty >> i) & 1u)) {
      emit(e, enc_str_w((int)cur[i].reg, 20, (int)i * 4));
      *dirty &= ~(1ull << i);
    }
  }
}

static void fast_cache_clear(VLoc *cur, uint32_t nregs, uint64_t *dirty) {
  for (uint32_t i = 0; i < nregs; i++) {
    cur[i] = vloc_slot((uint8_t)i);
  }
  *dirty = 0;
}

static VLoc fast_cache_dst(JE *e, VLoc *cur, uint32_t nregs,
                           uint64_t *dirty, uint32_t dst,
                           uint32_t *rr_cursor) {
  if (dst >= nregs) {
    return vloc_slot((uint8_t)dst);
  }
  if (cur[dst].kind == IR_LOC_REG) {
    return cur[dst];
  }
  uint32_t used = fast_cache_used_regs(cur, nregs);
  int reg = -1;
  for (int r = 9; r <= 18; r++) {
    if (!(used & (1u << (uint32_t)(r - 9)))) {
      reg = r;
      break;
    }
  }
  if (reg < 0) {
    for (uint32_t tries = 0; tries < nregs; tries++) {
      uint32_t slot = (*rr_cursor)++ % nregs;
      if (cur[slot].kind != IR_LOC_REG) {
        continue;
      }
      reg = cur[slot].reg;
      if ((*dirty >> slot) & 1u) {
        emit(e, enc_str_w(reg, 20, (int)slot * 4));
        *dirty &= ~(1ull << slot);
      }
      cur[slot] = vloc_slot((uint8_t)slot);
      break;
    }
  }
  if (reg < 0) {
    return vloc_slot((uint8_t)dst);
  }
  return vloc_reg((uint8_t)reg, (uint8_t)dst);
}

static bool translate_function(JE *e, const IRPlan *plan) {
  VM *vm = e->vm;
  const Program *p = vm->prog;
  const TjFunc *fn = e->fn;
  const uint8_t *bc = e->bc;
  const uint32_t bc_len = e->bc_len;
  uint32_t pc = 0;

  if (e->fast_native) {
    emit_fast_boundary_entry(e);
    emit_fast_internal_entry(e);
  } else {
    emit_prologue(e);
    emit_raw_hoist_entry(e);
  }
  LoopSpec *active_loop = NULL;
  LoopSpec *suspended_loop = NULL;
  FLoopSpec *active_floop = NULL;
  VLoc cur[256];
  for (uint32_t i = 0; i < 256u; i++) {
    cur[i] = vloc_slot((uint8_t)i);
  }
  uint32_t ev_cursor = 0;
  uint64_t fast_dirty = 0;
  uint32_t fast_rr = 0;

  while (pc < bc_len) {
    if (e->oom) {
      return false;
    }
    if (e->fast_unboxed && pc > 0 && e->fast_targets &&
        e->fast_targets[pc]) {
      uint64_t lm = e->fast_live ? e->fast_live[pc] : ~0ull;
      fast_cache_flush_mask(e, cur, fn->nregs, &fast_dirty, lm);
      fast_cache_clear(cur, fn->nregs, &fast_dirty);
      if (e->oom) {
        return false;
      }
    }
    if (active_floop && pc >= active_floop->end_pc) {
      if (!emit_fmloop_exit_stubs(e, active_floop)) {
        return false;
      }
      active_floop = NULL;
      active_loop = suspended_loop;
      suspended_loop = NULL;
      ir_reset_locs(cur, fn->nregs);
    }
    e->bc_map[pc] = e->len;
    if (active_loop && pc >= active_loop->end_pc) {
      active_loop = NULL;
    }
    if (!active_floop) {
      FLoopSpec *start_floop = floop_find_start(e, pc);
      if (start_floop) {
        active_floop = start_floop;
        suspended_loop = active_loop;
        active_loop = NULL;
        ir_reset_locs(cur, fn->nregs);
        emit_fmloop_entry(e, start_floop);
        start_floop->body_idx = e->len;
        e->vm->jit_loop_specs++;
        if (e->oom) {
          return false;
        }
      } else {
        LoopSpec *start_loop = loop_find_start(e, pc);
        if (start_loop) {
          active_loop = start_loop;
          emit_loop_guard(e, active_loop);
          active_loop->guard_after_idx = e->len;
          e->vm->jit_loop_specs++;
          if (e->oom) {
            return false;
          }
        }
      }
    }
    uint32_t ins_pc = pc;
    e->cur_pc = ins_pc;
    const uint8_t *c = bc + pc;
    uint8_t op = c[0];
    if (active_floop && pc >= active_floop->header &&
        pc < active_floop->end_pc) {
      uint8_t fraw = active_floop->iclass[pc - active_floop->header];
      if (fraw & FL_IC_SKIP_FLAG) {
        int skip_len = bc_instr_len(op);
        if (skip_len <= 0) {
          return false;
        }
        pc += (uint32_t)skip_len;
        continue;
      }
      uint8_t fcls = fraw & (uint8_t)~FL_IC_DEAD_FLAG;
      if (fcls != FL_IC_NORMAL) {
        if (!(fraw & FL_IC_DEAD_FLAG)) {
          if (!emit_fmloop_op(e, active_floop, pc, fcls)) {
            return false;
          }
        }
        int len = bc_instr_len(op);
        if (len <= 0) {
          return false;
        }
        pc += (uint32_t)len;
        if (e->oom) {
          return false;
        }
        continue;
      }
    }
    uint8_t dst_reg_ev = 0;
    ir_apply_pre_events(e, plan, &ev_cursor, ins_pc, cur, &dst_reg_ev);
    uint8_t op_dst = op_dst_slot(op, c);
    VLoc dloc;
    if (e->fast_unboxed && op_dst != 0xFF && op != OP_CALL) {
      dloc = fast_cache_dst(e, cur, fn->nregs, &fast_dirty, op_dst,
                            &fast_rr);
      if (e->oom) {
        return false;
      }
    } else {
      dloc = (dst_reg_ev && op_dst != 0xFF)
                 ? vloc_reg(dst_reg_ev, op_dst)
                 : vloc_slot(op_dst == 0xFF ? 0 : op_dst);
    }
    /*
     * Store any intervals that end at this instruction before translating
     * it.  Cold slow paths resume at the next bytecode instruction and skip
     * the hot-path epilogue, so syncing slots eagerly keeps both paths
     * consistent and costs at most one store per ending interval.
     */
    ir_apply_post_events(e, plan, &ev_cursor, ins_pc, cur);
    uint32_t cold_mark = e->ncolds;
    RawFuseSite *fuse_add =
        e->fast_native ? NULL : fuse_find_add(e, ins_pc);
    if (fuse_add) {
      emit_raw_fused_capture(e, fuse_add, cur[c[2]], cur[c[3]], c[1],
                             (int32_t)(ins_pc + 4u));
      cold_snapshot_spills(e, cold_mark, cur, fn->nregs);
      pc += 4u;
      continue;
    }
    RawFuseSite *fuse_acc =
        e->fast_native ? NULL : fuse_find_access(e, ins_pc);
    if (fuse_acc) {
      uint32_t tmp = fuse_acc->is_set ? c[1] : c[2];
      VLoc idxv = cur[fuse_acc->is_set ? c[2] : c[3]];
      VLoc valdst;
      if (fuse_acc->is_set) {
        valdst = cur[c[3]];
      } else {
        valdst = vloc_slot(c[1]);
      }
      emit_raw_fused_access(e, fuse_acc, tmp, idxv, valdst,
                            (int32_t)(ins_pc + 4u));
      if (!fuse_acc->is_set) {
        cur[c[1]] = valdst;
      }
      cold_snapshot_spills(e, cold_mark, cur, fn->nregs);
      pc += 4u;
      continue;
    }
    switch ((TjOp)op) {
      case OP_CONST: {
        if (pc + 4 > bc_len) return false;
        uint32_t dst = c[1];
        uint32_t ci = bc_u16(c + 2);
        if (!reg_ok(fn, dst) || ci >= p->nconsts) return false;
        uint32_t w0 = p->consts[ci * 2u];
        uint32_t w1 = p->consts[ci * 2u + 1u];
        if (w1 == UINT32_MAX) {
          if (e->fast_unboxed) {
            uint32_t sv;
            if (w0 == TJ_TRUE) {
              sv = 1;
            } else if (w0 == TJ_FALSE) {
              sv = 0;
            } else {
              uint32_t payload = w0 & TJ_PAYLOAD_MASK;
              if (payload & (1u << 28)) {
                payload |= ~TJ_PAYLOAD_MASK;
              }
              sv = payload;
            }
            int rd = fast_u_dst(e, dloc, 0);
            emit_mov_w_imm(e, rd, sv);
            fast_u_store_dst(e, dloc, rd);
            pc += 4;
            break;
          }
          emit_mov_w_imm(e, 0, w0);
          emit_vstore(e, 0, dloc);
          pc += 4;
          break;
        }
        emit(e, enc_ldr_x(1, 19, (int)offsetof(VM, const_vals)));
        uint32_t byte_off = ci * 4u;
        if (byte_off) {
          emit_mov_w_imm(e, 2, byte_off);
          emit(e, enc_add_x_reg(1, 1, 2, 0));
        }
        emit(e, enc_ldr_w(0, 1, 0));
        emit_vstore(e, 0, dloc);
        pc += 4;
        break;
      }
      case OP_KEY: {
        if (pc + 4 > bc_len) return false;
        uint32_t dst = c[1];
        uint32_t key = bc_u16(c + 2);
        if (!reg_ok(fn, dst) || key >= p->nkeys) return false;
        emit_mov_w_imm(e, 0, key);
        emit_vstore(e, 0, dloc);
        pc += 4;
        break;
      }
      case OP_MOV: {
        if (pc + 3 > bc_len) return false;
        uint32_t dst = c[1], src = c[2];
        if (!reg_ok(fn, dst) || !reg_ok(fn, src)) return false;
        if (e->fast_unboxed) {
          int rs = fast_u_load(e, cur[src], 0);
          int rd = fast_u_dst(e, dloc, 1);
          if (rd != rs) {
            emit(e, enc_mov_w(rd, rs));
          }
          fast_u_store_dst(e, dloc, rd);
          pc += 3;
          break;
        }
        emit_vload(e, 0, cur[src]);
        emit_vstore(e, 0, dloc);
        pc += 3;
        break;
      }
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
        if (pc + 4 > bc_len) return false;
        uint32_t dst = c[1], a = c[2], b = c[3];
        if (!reg_ok(fn, dst) || !reg_ok(fn, a) || !reg_ok(fn, b)) {
          return false;
        }
        if (active_loop) {
          emit_spec_binop(e, op, dst, a, b, pc);
          pc += 4;
          break;
        }
        if (e->fast_unboxed) {
          emit_fast_unboxed_binop(e, op, dloc, cur[a], cur[b],
                                  (int32_t)(pc + 4));
          pc += 4;
          break;
        }
        void *numeric_stub = jit_get_numeric_stub(vm, op);
        VLoc la = cur[a];
        VLoc lb = cur[b];
        uint32_t cold_h =
            cold_add(e, COLD_BINOP_HELPER, (int32_t)(pc + 4));
        if (e->oom) return false;
        JColdBlock *ch = &e->colds[cold_h];
        ch->a = (uint8_t)a;
        ch->b = (uint8_t)b;
        ch->c = (uint8_t)dst;
        ch->la = vloc_code(la);
        ch->lb = vloc_code(lb);
        ch->ld = vloc_code(dloc);
        ch->imm = op;
        uint32_t cold_n = UINT32_MAX;
        if (numeric_stub) {
          cold_n = cold_add(e, COLD_NUM_BINOP, (int32_t)(pc + 4));
          if (e->oom) return false;
          JColdBlock *cn = &e->colds[cold_n];
          cn->a = (uint8_t)a;
          cn->b = (uint8_t)b;
          cn->c = (uint8_t)dst;
          cn->la = vloc_code(la);
          cn->lb = vloc_code(lb);
          cn->ld = vloc_code(dloc);
          cn->imm = op;
        }

        emit_vload(e, 0, la);
        emit_vload(e, 1, lb);
        emit(e, enc_orr_w(2, 0, 1));
        emit(e, enc_lsr_w(2, 2, 29));
        uint32_t tag_instr = emit(e, enc_cbnz_w(2));
        cold_branch(e, numeric_stub ? cold_n : cold_h, tag_instr, FIX_CBNZ);

        if (op == OP_EQ || op == OP_NE) {
          emit(e, enc_cmp_w_reg(0, 1));
          emit_mov_w_imm(e, 4, TJ_TRUE);
          emit_mov_w_imm(e, 5, TJ_FALSE);
          emit(e, enc_csel_w(4, 4, 5, op == OP_EQ ? CC_EQ : CC_NE));
          emit_vstore(e, 4, dloc);
        } else if (op >= OP_LT && op <= OP_GE) {
          emit(e, enc_lsl_w(0, 0, 3));
          emit(e, enc_asr_w(0, 0, 3));
          emit(e, enc_lsl_w(1, 1, 3));
          emit(e, enc_asr_w(1, 1, 3));
          emit(e, enc_cmp_w_reg(0, 1));
          int cond = CC_LT;
          if (op == OP_LE) cond = CC_LE;
          else if (op == OP_GT) cond = CC_GT;
          else if (op == OP_GE) cond = CC_GE;
          emit_mov_w_imm(e, 4, TJ_TRUE);
          emit_mov_w_imm(e, 5, TJ_FALSE);
          emit(e, enc_csel_w(4, 4, 5, cond));
          emit_vstore(e, 4, dloc);
        } else {
          emit(e, enc_lsl_w(0, 0, 3));
          emit(e, enc_asr_w(0, 0, 3));
          emit(e, enc_lsl_w(1, 1, 3));
          emit(e, enc_asr_w(1, 1, 3));
          switch ((TjOp)op) {
            case OP_ADD:
              emit(e, enc_add_w_reg(2, 0, 1));
              break;
            case OP_SUB:
              emit(e, enc_sub_w_reg(2, 0, 1));
              break;
            case OP_MUL:
              /*
               * A 32-bit MUL wraps modulo 2^32, which can hide an overflow
               * (e.g. 65536 * 65536 == 0). Multiply into a 64-bit register
               * and range-check the full product.
               */
              emit(e, enc_smull_x_w(2, 0, 1));
              break;
            case OP_DIV:
              {
                uint32_t zinstr = emit(e, enc_cbz_w(1));
                cold_branch(e, cold_h, zinstr, FIX_CBZ);
              }
              emit(e, enc_sdiv_w(2, 0, 1));
              break;
            case OP_MOD:
              {
                uint32_t zinstr = emit(e, enc_cbz_w(1));
                cold_branch(e, cold_h, zinstr, FIX_CBZ);
              }
              emit(e, enc_sdiv_w(3, 0, 1));
              emit(e, enc_msub_w(2, 3, 1, 0));
              break;
            default:
              return false;
          }
          if (op == OP_MUL) {
            /*
             * Valid range check using the 64-bit product in x2:
             *   (uint64_t)(product - INT29_MIN) <= (2^29 - 1)
             */
            emit_mov_w_imm(e, 3, 0x10000000u);
            emit(e, enc_add_x_reg(4, 2, 3, 0));
            emit_mov_w_imm(e, 3, 0x1FFFFFFFu);
            emit(e, enc_cmp_x_reg(4, 3));
            uint32_t ovinstr = emit(e, enc_b_cond(CC_HI));
            cold_branch(e, cold_h, ovinstr, FIX_BCC);
            emit(e, enc_lsl_w(2, 2, 3));
            emit(e, enc_lsr_w(2, 2, 3));
          } else {
            emit(e, enc_lsl_w(3, 2, 3));
            emit(e, enc_asr_w(3, 3, 3));
            emit(e, enc_cmp_w_reg(3, 2));
            uint32_t ovinstr = emit(e, enc_b_cond(CC_NE));
            cold_branch(e, cold_h, ovinstr, FIX_BCC);
            emit(e, enc_lsl_w(2, 2, 3));
            emit(e, enc_lsr_w(2, 2, 3));
          }
          emit_vstore(e, 2, dloc);
        }
        pc += 4;
        break;
      }
      case OP_NEG: {
        if (pc + 3 > bc_len) return false;
        uint32_t dst = c[1], src = c[2];
        if (!reg_ok(fn, dst) || !reg_ok(fn, src)) return false;
        if (active_loop) {
          emit_spec_neg(e, dst, src, pc);
          pc += 3;
          break;
        }
        if (e->fast_unboxed) {
          emit_fast_unboxed_neg(e, dloc, cur[src], (int32_t)(pc + 3));
          pc += 3;
          break;
        }
        void *neg_stub = jit_get_numeric_neg_stub(vm);
        VLoc ls = cur[src];
        uint32_t cold_h = cold_add(e, COLD_NEG_HELPER, (int32_t)(pc + 3));
        if (e->oom) return false;
        JColdBlock *ch = &e->colds[cold_h];
        ch->a = (uint8_t)src;
        ch->b = (uint8_t)dst;
        ch->la = vloc_code(ls);
        ch->ld = vloc_code(dloc);
        uint32_t cold_n = UINT32_MAX;
        if (neg_stub) {
          cold_n = cold_add(e, COLD_NUM_NEG, (int32_t)(pc + 3));
          if (e->oom) return false;
          JColdBlock *cn = &e->colds[cold_n];
          cn->a = (uint8_t)src;
          cn->b = (uint8_t)dst;
          cn->la = vloc_code(ls);
          cn->ld = vloc_code(dloc);
        }
        emit_vload(e, 0, ls);
        emit(e, enc_lsr_w(1, 0, 29));
        uint32_t tag_instr = emit(e, enc_cbnz_w(1));
        cold_branch(e, neg_stub ? cold_n : cold_h, tag_instr, FIX_CBNZ);
        emit(e, enc_lsl_w(0, 0, 3));
        emit(e, enc_asr_w(0, 0, 3));
        emit(e, enc_sub_w_reg(1, 31, 0));
        emit(e, enc_lsl_w(2, 1, 3));
        emit(e, enc_asr_w(2, 2, 3));
        emit(e, enc_cmp_w_reg(2, 1));
        uint32_t ovinstr = emit(e, enc_b_cond(CC_NE));
        cold_branch(e, cold_h, ovinstr, FIX_BCC);
        emit(e, enc_lsl_w(1, 1, 3));
        emit(e, enc_lsr_w(1, 1, 3));
        emit_vstore(e, 1, dloc);
        pc += 3;
        break;
      }
      case OP_NOT: {
        if (pc + 3 > bc_len) return false;
        uint32_t dst = c[1], src = c[2];
        if (!reg_ok(fn, dst) || !reg_ok(fn, src)) return false;
        if (e->fast_unboxed) {
          bool src_is_bool = false;
          if (e->fast_unboxed_bool && pc <= e->bc_len) {
            src_is_bool =
                ((e->fast_unboxed_bool[pc] >> src) & 1u) != 0;
          }
          emit_fast_unboxed_not(e, dloc, cur[src], src_is_bool);
          pc += 3;
          break;
        }
        emit_vload(e, 0, cur[src]);
        emit_mov_w_imm(e, 1, TJ_NIL);
        emit(e, enc_eor_w(1, 0, 1));
        emit(e, enc_cmp_w_imm(1, 1));
        emit_mov_w_imm(e, 2, TJ_TRUE);
        emit_mov_w_imm(e, 3, TJ_FALSE);
        emit(e, enc_csel_w(4, 2, 3, CC_LS));
        emit_vstore(e, 4, dloc);
        pc += 3;
        break;
      }
      case OP_JMP: {
        if (pc + 3 > bc_len) return false;
        int64_t target = (int64_t)pc + 3 + bc_i16(c + 1);
        if (target < 0 || target > (int64_t)bc_len) return false;
        if (e->fast_unboxed) {
          uint64_t lm = (e->fast_live && target < (int64_t)e->bc_len)
                            ? e->fast_live[target]
                            : ~0ull;
          fast_cache_flush_mask(e, cur, fn->nregs, &fast_dirty, lm);
          fast_cache_clear(cur, fn->nregs, &fast_dirty);
          if (e->oom) return false;
        }
        uint32_t br = e->len;
        emit(e, enc_b());
        if (active_floop) {
          if (!floop_record_branch(e, active_floop, pc, br, FIX_B,
                                   (int32_t)target)) {
            return false;
          }
        } else if (active_loop && target == (int64_t)active_loop->header &&
            pc > active_loop->header) {
          fixup_local(e, br, active_loop->guard_after_idx, FIX_B);
        } else {
          fixup_bc(e, br, (int32_t)target, FIX_B, 0);
        }
        pc += 3;
        break;
      }
      case OP_JZ:
      case OP_JNZ: {
        if (pc + 4 > bc_len) return false;
        uint32_t cond_reg = c[1];
        if (!reg_ok(fn, cond_reg)) return false;
        int64_t target = (int64_t)pc + 4 + bc_i16(c + 2);
        if (target < 0 || target > (int64_t)bc_len) return false;
        if (e->fast_unboxed) {
          bool cond_bool = false;
          if (e->fast_unboxed_bool && pc <= e->bc_len) {
            cond_bool =
                ((e->fast_unboxed_bool[pc] >> cond_reg) & 1u) != 0;
          }
          uint64_t lm = (e->fast_live && target < (int64_t)e->bc_len)
                            ? e->fast_live[target]
                            : ~0ull;
          fast_cache_flush_mask(e, cur, fn->nregs, &fast_dirty, lm);
          if (e->oom) return false;
          if (cond_bool) {
            int rc = fast_u_load(e, cur[cond_reg], 0);
            emit(e, enc_cmp_w_imm(rc, 0));
            int cc = (op == OP_JZ) ? CC_EQ : CC_NE;
            uint32_t br = e->len;
            emit(e, enc_b_cond(cc));
            fixup_bc(e, br, (int32_t)target, FIX_BCC, (uint8_t)cc);
          } else if (op == OP_JNZ) {
            /* Non-wrapper integers are always truthy. */
            fast_cache_clear(cur, fn->nregs, &fast_dirty);
            uint32_t br = e->len;
            emit(e, enc_b());
            fixup_bc(e, br, (int32_t)target, FIX_B, 0);
          }
          pc += 4;
          break;
        }
        emit_vload(e, 0, cur[cond_reg]);
        emit_mov_w_imm(e, 1, TJ_NIL);
        emit(e, enc_eor_w(1, 0, 1));
        emit(e, enc_cmp_w_imm(1, 1));
        int cc = (op == OP_JZ) ? CC_LS : CC_HI;
        uint32_t br = e->len;
        emit(e, enc_b_cond(cc));
        if (active_floop) {
          if (!floop_record_branch(e, active_floop, pc, br, FIX_BCC,
                                   (int32_t)target)) {
            return false;
          }
        } else if (active_loop && target == (int64_t)active_loop->header &&
            pc > active_loop->header) {
          fixup_local(e, br, active_loop->guard_after_idx, FIX_BCC);
        } else {
          fixup_bc(e, br, (int32_t)target, FIX_BCC, (uint8_t)cc);
        }
        pc += 4;
        break;
      }
      case OP_CALL: {
        if (e->fast_native) {
          if (pc + 6 > bc_len) return false;
          uint32_t dst = c[1], base = c[2], argc = c[3];
          if (!reg_ok(fn, dst) || base > fn->nregs ||
              argc > (uint32_t)fn->nregs - base) {
            return false;
          }
          if (e->fast_unboxed) {
            uint32_t resume_pc = pc + 6u;
            uint64_t lm = (e->fast_live && resume_pc < e->bc_len)
                              ? e->fast_live[resume_pc]
                              : ~0ull;
            fast_cache_flush_mask(e, cur, fn->nregs, &fast_dirty, lm);
            if (e->oom) return false;
            for (uint32_t i = 1; i < argc; i++) {
              emit_vload(e, (int)i, cur[base + i]);
            }
            uint32_t call = emit(e, enc_bl());
            fixup_local(e, call, e->fast_internal_idx, FIX_BL);
            fast_cache_clear(cur, fn->nregs, &fast_dirty);
            emit(e, enc_mov_w(9, 0));
            dloc = vloc_reg(9, (uint8_t)dst);
          } else {
            emit(e, enc_ldr_x(0, 19, (int)offsetof(VM, stack)));
            emit(e, enc_add_x_reg(10, 0, 25, 2));
            emit(e, enc_ldr_w(0, 10, 0));
            for (uint32_t i = 1; i < argc; i++) {
              emit_vload(e, (int)i, cur[base + i]);
            }
            uint32_t call = emit(e, enc_bl());
            fixup_local(e, call, e->fast_internal_idx, FIX_BL);
            emit_vstore(e, 0, dloc);
          }
          pc += 6;
          break;
        }
        if (pc + 6 > bc_len) return false;
        uint32_t dst = c[1], base = c[2], argc = c[3];
        uint32_t callee = bc_u16(c + 4);
        if (!reg_ok(fn, dst) || base > fn->nregs ||
            argc > (uint32_t)fn->nregs - base) {
          return false;
        }
        bool is_builtin = callee >= TJ_BUILTIN_BASE;
        uint32_t id = callee;
        if (is_builtin) {
          id = callee & 0x7FFFu;
          if (id >= BI_COUNT) return false;
        } else if (callee >= p->nfuncs) {
          return false;
        }
        if (!is_builtin && p->funcs[callee].arity == argc) {
          uint32_t leaf_arg = 0, leaf_ci = 0;
          int lk = jit_leaf_inline(vm, callee, &leaf_arg, &leaf_ci);
          if (lk == 1) {
            emit_vload(e, 0, cur[base + leaf_arg]);
            emit_vstore(e, 0, dloc);
            pc += 6;
            break;
          }
          if (lk == 2) {
            uint32_t w0 = p->consts[leaf_ci * 2u];
            uint32_t w1 = p->consts[leaf_ci * 2u + 1u];
            if (w1 == UINT32_MAX) {
              emit_mov_w_imm(e, 0, w0);
            } else {
              emit(e, enc_ldr_x(1, 19, (int)offsetof(VM, const_vals)));
              uint32_t byte_off = leaf_ci * 4u;
              if (byte_off) {
                emit_mov_w_imm(e, 2, byte_off);
                emit(e, enc_add_x_reg(1, 1, 2, 0));
              }
              emit(e, enc_ldr_w(0, 1, 0));
            }
            emit_vstore(e, 0, dloc);
            pc += 6;
            break;
          }
          if (lk == 3) {
            emit_mov_w_imm(e, 0, TJ_NIL);
            emit_vstore(e, 0, dloc);
            pc += 6;
            break;
          }
        }
        if (is_builtin && id == BI_SQRT && argc == 1u) {
          void *sqrt_stub = jit_get_numeric_sqrt_stub(vm);
          if (sqrt_stub) {
            uint32_t cold = cold_add(e, COLD_NUM_SQRT, (int32_t)(pc + 6));
            if (e->oom) return false;
            JColdBlock *cb = &e->colds[cold];
            cb->a = (uint8_t)base;
            cb->b = (uint8_t)dst;
            cb->ld = vloc_code(dloc);
            emit_cold_b(e, cold);
            pc += 6;
            break;
          }
        }
        if (is_builtin && id == BI_LEN && argc == 1u) {
          /*
           * Inline len(x) for the common heap container kinds:
           * string/array/object/map/typed-array header count is already the
           * requested length. Non-container/error values fall back to the
           * generic builtin helper so diagnostics stay unchanged.
           */
          uint32_t cold = cold_add(e, COLD_BUILTIN, (int32_t)(pc + 6));
          if (e->oom) return false;
          JColdBlock *cb = &e->colds[cold];
          cb->a = (uint8_t)base;
          cb->b = (uint8_t)argc;
          cb->c = (uint8_t)dst;
          cb->imm = id;
          cb->ld = vloc_code(dloc);
          emit(e, enc_ldr_w(0, 20, (int)base * 4));
          emit(e, enc_lsr_w(1, 0, 29));
          emit(e, enc_cmp_w_imm(1, TJ_TAG_HEAP));
          emit_cold_bcc(e, cold, CC_NE);
          emit(e, enc_lsl_w(1, 0, 3));
          emit(e, enc_lsr_w(1, 1, 3));
          emit(e, enc_ldr_x(2, 19, (int)offsetof(VM, heap)));
          emit(e, enc_add_x_reg(2, 2, 1, 2));
          emit(e, enc_ldr_w(3, 2, 0));
          emit(e, enc_lsr_w(4, 3, 27));
          uint32_t kind_brs[4];
          uint32_t nkind = 0;
          emit(e, enc_cmp_w_imm(4, HJ_STRING));
          kind_brs[nkind++] = e->len;
          emit(e, enc_b_cond(CC_EQ));
          emit(e, enc_cmp_w_imm(4, HJ_ARRAY));
          kind_brs[nkind++] = e->len;
          emit(e, enc_b_cond(CC_EQ));
          emit(e, enc_cmp_w_imm(4, HJ_OBJECT));
          uint32_t obj_kind_br = e->len;
          emit(e, enc_b_cond(CC_EQ));
          emit(e, enc_cmp_w_imm(4, HJ_MAP));
          kind_brs[nkind++] = e->len;
          emit(e, enc_b_cond(CC_EQ));
          emit(e, enc_cmp_w_imm(4, HJ_TYPED_ARRAY));
          emit_cold_bcc(e, cold, CC_NE);
          /*
           * Raw wrappers use HJ_TYPED_ARRAY headers. raw_slice length is
           * still the header count, but raw_ptr has count 0 and must take
           * the helper path so len(raw_ptr) reports the same error as the
           * interpreter. Normal typed arrays store a small TjNumKind in
           * heap[cell + 1]; raw markers are 0x200+/0x300+.
           */
          emit(e, enc_ldr_w(6, 2, 4));
          emit(e, enc_cmp_w_imm(6, NUM_F64 + 1));
          uint32_t elem_ok_br = e->len;
          emit(e, enc_b_cond(CC_CC));
          emit(e, enc_cmp_w_imm(6, HJ_RAW_SLICE_MARK));
          emit_cold_bcc(e, cold, CC_CC);
          emit(e, enc_cmp_w_imm(6, HJ_RAW_SLICE_MARK + NUM_F64));
          emit_cold_bcc(e, cold, CC_HI);
          uint32_t len_ok = e->len;
          fixup_local(e, elem_ok_br, len_ok, FIX_BCC);
          emit(e, enc_lsl_w(5, 3, 5));
          emit(e, enc_lsr_w(5, 5, 5));
          for (uint32_t i = 0; i < nkind; i++) {
            fixup_local(e, kind_brs[i], len_ok, FIX_BCC);
          }
          emit_vstore(e, 5, dloc);
          uint32_t len_done_br = e->len;
          emit(e, enc_b());

          uint32_t obj_len_idx = e->len;
          fixup_local(e, obj_kind_br, obj_len_idx, FIX_BCC);
          emit(e, enc_lsl_w(5, 3, 5));
          emit(e, enc_lsr_w(5, 5, 31));
          uint32_t obj_legacy_br = e->len;
          emit(e, enc_cbz_w(5));
          emit(e, enc_ubfm_w(5, 3, 24, 25));
          uint32_t obj_len_done = e->len;
          emit(e, enc_b());
          uint32_t obj_legacy = e->len;
          fixup_local(e, obj_legacy_br, obj_legacy, FIX_CBZ);
          emit(e, enc_lsl_w(5, 3, 5));
          emit(e, enc_lsr_w(5, 5, 5));
          uint32_t obj_len_store = e->len;
          fixup_local(e, obj_len_done, obj_len_store, FIX_B);
          emit_vstore(e, 5, dloc);
          uint32_t len_done = e->len;
          fixup_local(e, len_done_br, len_done, FIX_B);
          pc += 6;
          break;
        }
        /*
         * Direct self-recursion fast path: allocate the callee frame on the
         * VM value stack, copy arguments, nil-fill the rest, and BL straight
         * to this function's native entry. The C runtime is only needed when
         * the value stack must grow. This removes the helper/vm_call round
         * trip from recursive tree walks and fib-style functions while still
         * keeping every live value in the compact 4-byte VM slots.
         */
        bool fast_self = !is_builtin && callee == e->fid && argc <= 4u &&
                         fn->nregs <= 24u &&
                         !(fn->reserved & TJ_FUNC_PTHREAD) &&
                         !(fn->flags &
                           (F_CLOSURE | F_DEFAULT_ARGS | F_VARIADIC));
        if (fast_self) {
          uint32_t cold =
              cold_add(e, COLD_CALL, (int32_t)(pc + 6));
          if (e->oom) return false;
          JColdBlock *cb = &e->colds[cold];
          cb->a = (uint8_t)base;
          cb->b = (uint8_t)argc;
          cb->c = (uint8_t)dst;
          cb->imm = id;
          cb->ld = vloc_code(dloc);
          uint8_t spill_regs[16];
          uint8_t spill_slots[16];
          uint8_t nspill =
              emit_call_spill_cur(e, cur, fn->nregs, spill_regs, spill_slots);
          emit(e, enc_ldr_w(9, 19, (int)offsetof(VM, sp)));
          emit(e, enc_add_w_imm(10, 9, fn->nregs));
          emit(e, enc_ldr_w(11, 19, (int)offsetof(VM, stack_cap)));
          emit(e, enc_cmp_w_reg(10, 11));
          emit_cold_bcc(e, cold, CC_HI);

          emit(e, enc_ldr_x(12, 19, (int)offsetof(VM, stack)));
          emit(e, enc_add_x_reg(13, 12, 9, 2));
          for (uint32_t i = 0; i < argc; i++) {
            emit(e, enc_ldr_w(14, 20, (int)(base + i) * 4));
            emit(e, enc_str_w(14, 13, (int)i * 4));
          }
          if (fn->nregs > argc &&
              !(argc == fn->arity &&
                jit_func_skip_nilfill(vm, e->fid))) {
            emit_frame_nil_fill(e, 13, argc, fn->nregs);
          }
          emit(e, enc_str_w(10, 19, (int)offsetof(VM, sp)));
          emit(e, enc_ldr_w(11, 19, (int)offsetof(VM, stack_peak)));
          emit(e, enc_cmp_w_reg(10, 11));
          emit(e, enc_csel_w(11, 10, 11, CC_HI));
          emit(e, enc_str_w(11, 19, (int)offsetof(VM, stack_peak)));

          emit(e, enc_mov_x(0, 19));
          emit(e, enc_mov_x(1, 13));
          uint32_t call_instr = e->len;
          emit(e, enc_bl());
          fixup_local(e, call_instr, 0, FIX_BL);

          /*
           * The recursive call (or a fallback inside it) may have grown and
           * moved the value stack; refresh x20 before touching caller slots.
           * Restore caller top = caller_frame_base + caller_nregs.
           */
          emit_reload_regs(e);
          emit(e, enc_lsr_w(14, 21, 2));
          if (fn->nregs) {
            emit(e, enc_add_w_imm(14, 14, fn->nregs));
          }
          emit(e, enc_str_w(14, 19, (int)offsetof(VM, sp)));
          emit_call_reload_cur(e, spill_regs, spill_slots, nspill);
          emit_vstore(e, 0, dloc);
        } else if (!is_builtin && callee != e->fid && callee < p->nfuncs &&
                   argc <= 4u && p->funcs[callee].arity == argc &&
                   p->funcs[callee].nregs <= 24u &&
                   !(p->funcs[callee].reserved & TJ_FUNC_PTHREAD) &&
                   !(p->funcs[callee].flags &
                     (F_CLOSURE | F_DEFAULT_ARGS | F_VARIADIC |
                      F_COROUTINE))) {
          /*
           * Direct call fast path for a statically known user function.
           * The target may be compiled lazily; if its jit_code pointer is
           * still null we fall back to tj_rt_call, and subsequent calls hit
           * native code without a C dispatch helper.
           */
          uint32_t cold =
              cold_add(e, COLD_CALL, (int32_t)(pc + 6));
          if (e->oom) return false;
          JColdBlock *cb = &e->colds[cold];
          cb->a = (uint8_t)base;
          cb->b = (uint8_t)argc;
          cb->c = (uint8_t)dst;
          cb->imm = id;
          cb->ld = vloc_code(dloc);
          uint8_t spill_regs[16];
          uint8_t spill_slots[16];
          uint8_t nspill =
              emit_call_spill_cur(e, cur, fn->nregs, spill_regs, spill_slots);
          uint32_t callee_nregs = p->funcs[callee].nregs;
          emit(e, enc_ldr_x(9, 19, (int)offsetof(VM, func_rt_map)));
          emit(e, enc_cmp_x_imm(9, 0));
          emit_cold_bcc(e, cold, CC_EQ);
          emit_mov_w_imm(e, 11, callee * 4u);
          emit(e, enc_add_x_reg(10, 9, 11, 0));
          emit(e, enc_ldr_w(10, 10, 0));
          emit(e, enc_cmp_w_imm(10, 0));
          emit_cold_bcc(e, cold, CC_EQ);
          emit(e, enc_ldr_x(9, 19, (int)offsetof(VM, func_rt)));
          emit(e, enc_add_x_reg(9, 9, 10, 0));
          emit(e, enc_ldr_x(17, 9,
                            (int)offsetof(TjFuncRuntime, jit_code)));
          emit(e, enc_cmp_x_imm(17, 0));
          emit_cold_bcc(e, cold, CC_EQ);

          emit(e, enc_ldr_w(9, 19, (int)offsetof(VM, sp)));
          emit(e, enc_add_w_imm(10, 9, callee_nregs));
          emit(e, enc_ldr_w(11, 19, (int)offsetof(VM, stack_cap)));
          emit(e, enc_cmp_w_reg(10, 11));
          emit_cold_bcc(e, cold, CC_HI);

          emit(e, enc_ldr_x(12, 19, (int)offsetof(VM, stack)));
          emit(e, enc_add_x_reg(13, 12, 9, 2));
          for (uint32_t i = 0; i < argc; i++) {
            emit(e, enc_ldr_w(14, 20, (int)(base + i) * 4));
            emit(e, enc_str_w(14, 13, (int)i * 4));
          }
          if (callee_nregs > argc &&
              !jit_func_skip_nilfill(vm, callee)) {
            emit_frame_nil_fill(e, 13, argc, callee_nregs);
          }
          emit(e, enc_str_w(10, 19, (int)offsetof(VM, sp)));
          emit(e, enc_ldr_w(11, 19, (int)offsetof(VM, stack_peak)));
          emit(e, enc_cmp_w_reg(10, 11));
          emit(e, enc_csel_w(11, 10, 11, CC_HI));
          emit(e, enc_str_w(11, 19, (int)offsetof(VM, stack_peak)));

          emit(e, enc_mov_x(0, 19));
          emit(e, enc_mov_x(1, 13));
          emit(e, enc_blr(17));
          emit_reload_regs(e);
          emit(e, enc_lsr_w(14, 21, 2));
          if (fn->nregs) {
            emit(e, enc_add_w_imm(14, 14, fn->nregs));
          }
          emit(e, enc_str_w(14, 19, (int)offsetof(VM, sp)));
          emit_call_reload_cur(e, spill_regs, spill_slots, nspill);
          emit_vstore(e, 0, dloc);
        } else {
          uint32_t cold = cold_add(
              e, is_builtin ? COLD_BUILTIN : COLD_CALL,
              (int32_t)(pc + 6));
          if (e->oom) return false;
          JColdBlock *cb = &e->colds[cold];
          cb->a = (uint8_t)base;
          cb->b = (uint8_t)argc;
          cb->c = (uint8_t)dst;
          cb->imm = id;
          cb->ld = vloc_code(dloc);
          emit_cold_b(e, cold);
        }
        pc += 6;
        break;
      }
      case OP_RET: {
        if (pc + 2 > bc_len) return false;
        uint32_t src = c[1];
        if (!reg_ok(fn, src)) return false;
        emit_vload(e, 0, cur[src]);
        uint32_t br = e->len;
        emit(e, enc_b());
        fixup_epilogue(e, br);
        pc += 2;
        break;
      }
      case OP_RETNIL: {
        emit_mov_w_imm(e, 0, TJ_NIL);
        uint32_t br = e->len;
        emit(e, enc_b());
        fixup_epilogue(e, br);
        pc += 1;
        break;
      }
      case OP_ARRAY:
      case OP_OBJ: {
        if (pc + 4 > bc_len) return false;
        uint32_t dst = c[1], base = c[2], count = c[3];
        uint64_t slots = (op == OP_OBJ) ? (uint64_t)count * 2u : count;
        if (!reg_ok(fn, dst) || base > fn->nregs ||
            slots > (uint64_t)fn->nregs - base) {
          return false;
        }
        if (op == OP_OBJ && count == 2u &&
            p->nkeys <= HJ_OBJECT_COMPACT_MAX_KEYS) {
          /*
           * Fast path for the very common 2-field fixed-shape object:
           * both 12-bit key ids are packed into the header, so the object
           * is only 3 cells (header + two values = 12 B) rather than 4
           * cells. If either the old-gen free list or young bump region is
           * exhausted, fall back to the helper (which may collect/grow).
           */
          uint32_t cold =
              cold_add(e, COLD_MAKE_OBJ, (int32_t)(pc + 4));
          if (e->oom) return false;
          JColdBlock *cb = &e->colds[cold];
          cb->a = (uint8_t)base;
          cb->b = (uint8_t)count;
          cb->c = (uint8_t)dst;
          uint32_t header2 = ((uint32_t)HJ_OBJECT << HJ_KIND_SHIFT) |
                             HJ_OBJECT_COMPACT | (2u << 24);
          /* Load the pair keys and values once for both fast paths. */
          emit(e, enc_ldr_w(4, 20, (int)base * 4));
          emit(e, enc_ldr_w(5, 20, (int)(base + 2u) * 4));
          emit(e, enc_ldr_w(6, 20, (int)(base + 1u) * 4));
          emit(e, enc_ldr_w(7, 20, (int)(base + 3u) * 4));
          emit(e, enc_lsl_w(8, 4, 12));
          emit(e, enc_orr_w(8, 8, 5));
          emit_mov_w_imm(e, 3, header2);
          emit(e, enc_orr_w(3, 3, 8));

          /* Prefer reusing an old-generation 3-cell free block. */
          emit(e, enc_ldr_w(0, 19, (int)offsetof(VM, small_free3)));
          emit(e, enc_cmn_w_imm(0, 1));
          uint32_t to_bump = e->len;
          emit(e, enc_b_cond(CC_EQ));

          emit(e, enc_ldr_x(1, 19, (int)offsetof(VM, heap)));
          emit(e, enc_add_x_reg(2, 1, 0, 2));
          emit(e, enc_ldr_w(9, 2, 4));
          emit(e, enc_str_w(9, 19, (int)offsetof(VM, small_free3)));
          emit(e, enc_str_w(3, 2, 0));
          emit(e, enc_str_w(6, 2, 4));
          emit(e, enc_str_w(7, 2, 8));
          emit(e, enc_ldr_w(9, 19, (int)offsetof(VM, heap_allocs)));
          emit(e, enc_add_w_imm(9, 9, 1));
          emit(e, enc_str_w(9, 19, (int)offsetof(VM, heap_allocs)));
          emit_mov_w_imm(e, 9, TJ_TAG_HEAP << TJ_TAG_SHIFT);
          emit(e, enc_orr_w(0, 0, 9));
          emit(e, enc_str_w(0, 20, (int)dst * 4));
          uint32_t done_br = e->len;
          emit(e, enc_b());

          /* Otherwise bump-allocate inside the bounded young generation. */
          uint32_t bump_idx = e->len;
          fixup_local(e, to_bump, bump_idx, FIX_BCC);
          emit(e, enc_ldr_w(0, 19, (int)offsetof(VM, heap_used)));
          emit(e, enc_add_w_imm(1, 0, 3));
          emit(e, enc_ldr_w(2, 19, (int)offsetof(VM, gc_young_limit)));
          emit(e, enc_cmp_w_reg(1, 2));
          emit_cold_bcc(e, cold, CC_HI);
          emit(e, enc_ldr_x(3, 19, (int)offsetof(VM, heap)));
          emit(e, enc_add_x_reg(9, 3, 0, 2));
          emit_mov_w_imm(e, 8, header2);
          emit(e, enc_lsl_w(4, 4, 12));
          emit(e, enc_orr_w(8, 8, 4));
          emit(e, enc_orr_w(8, 8, 5));
          emit(e, enc_str_w(8, 9, 0));
          emit(e, enc_str_w(6, 9, 4));
          emit(e, enc_str_w(7, 9, 8));
          emit(e, enc_str_w(1, 19, (int)offsetof(VM, heap_used)));
          emit(e, enc_ldr_w(2, 19, (int)offsetof(VM, heap_allocs)));
          emit(e, enc_add_w_imm(2, 2, 1));
          emit(e, enc_str_w(2, 19, (int)offsetof(VM, heap_allocs)));
          emit(e, enc_ldr_w(2, 19, (int)offsetof(VM, heap_peak_used)));
          emit(e, enc_cmp_w_reg(1, 2));
          emit(e, enc_csel_w(2, 1, 2, CC_HI));
          emit(e, enc_str_w(2, 19, (int)offsetof(VM, heap_peak_used)));
          emit_mov_w_imm(e, 3, TJ_TAG_HEAP << TJ_TAG_SHIFT);
          emit(e, enc_orr_w(0, 0, 3));
          emit(e, enc_str_w(0, 20, (int)dst * 4));
          uint32_t done_idx = e->len;
          fixup_local(e, done_br, done_idx, FIX_B);
        } else {
          uint32_t cold = cold_add(
              e, op == OP_ARRAY ? COLD_MAKE_ARRAY : COLD_MAKE_OBJ,
              (int32_t)(pc + 4));
          if (e->oom) return false;
          JColdBlock *cb = &e->colds[cold];
          cb->a = (uint8_t)base;
          cb->b = (uint8_t)count;
          cb->c = (uint8_t)dst;
          emit_cold_b(e, cold);
        }
        pc += 4;
        break;
      }
      case OP_GETIDX: {
        if (pc + 4 > bc_len) return false;
        uint32_t dst = c[1], arr = c[2], idx = c[3];
        if (!reg_ok(fn, dst) || !reg_ok(fn, arr) || !reg_ok(fn, idx)) {
          return false;
        }
        if (active_loop) {
          LoopSite *site = loop_find_site(active_loop, pc);
          if (!site) return false;
          emit_spec_getidx(e, site, dst, idx);
          pc += 4;
          break;
        }
        if (e->fast_unboxed) {
          emit_fast_unboxed_getidx(e, dloc, cur[idx],
                                   (int32_t)(pc + 4));
          pc += 4;
          break;
        }
        emit_getidx_fast(e, dloc, cur[arr], cur[idx],
                         (int32_t)(pc + 4));
        pc += 4;
        break;
      }
      case OP_SETIDX: {
        if (pc + 4 > bc_len) return false;
        uint32_t arr = c[1], idx = c[2], val = c[3];
        if (!reg_ok(fn, arr) || !reg_ok(fn, idx) || !reg_ok(fn, val)) {
          return false;
        }
        if (active_loop) {
          LoopSite *site = loop_find_site(active_loop, pc);
          if (!site) return false;
          emit_spec_setidx(e, site, idx, val);
          pc += 4;
          break;
        }
        if (e->fast_unboxed) {
          emit_fast_unboxed_setidx(e, cur[idx], cur[val],
                                   (int32_t)(pc + 4));
          pc += 4;
          break;
        }
        emit_setidx_fast(e, cur[arr], cur[idx], cur[val],
                         (int32_t)(pc + 4));
        pc += 4;
        break;
      }
      case OP_GETPROP: {
        if (pc + 5 > bc_len) return false;
        uint32_t dst = c[1], obj = c[2];
        uint32_t key = bc_u16(c + 3);
        if (!reg_ok(fn, dst) || !reg_ok(fn, obj) || key >= p->nkeys) {
          return false;
        }
        emit_getprop_fast(e, dloc, cur[obj], key, (int32_t)(pc + 5));
        pc += 5;
        break;
      }
      case OP_SETPROP: {
        if (pc + 5 > bc_len) return false;
        uint32_t obj = c[1], val = c[2];
        uint32_t key = bc_u16(c + 3);
        if (!reg_ok(fn, obj) || !reg_ok(fn, val) || key >= p->nkeys) {
          return false;
        }
        emit_setprop_fast(e, cur[obj], cur[val], key,
                          (int32_t)(pc + 5));
        pc += 5;
        break;
      }
      case OP_GETGLOBAL: {
        if (pc + 4 > bc_len) return false;
        uint32_t dst = c[1];
        uint32_t key = bc_u16(c + 2);
        if (!reg_ok(fn, dst) || key >= p->nkeys) return false;
        uint32_t cold =
            cold_add(e, COLD_GETGLOBAL, (int32_t)(pc + 4));
        if (e->oom) return false;
        JColdBlock *cb = &e->colds[cold];
        cb->imm = key;
        cb->c = (uint8_t)dst;
        emit_cold_b(e, cold);
        pc += 4;
        break;
      }
      case OP_SETGLOBAL: {
        if (pc + 4 > bc_len) return false;
        uint32_t key = bc_u16(c + 1);
        uint32_t src = c[3];
        if (!reg_ok(fn, src) || key >= p->nkeys) return false;
        uint32_t cold =
            cold_add(e, COLD_SETGLOBAL, (int32_t)(pc + 4));
        if (e->oom) return false;
        JColdBlock *cb = &e->colds[cold];
        cb->imm = key;
        cb->a = (uint8_t)src;
        emit_cold_b(e, cold);
        pc += 4;
        break;
      }
      case OP_CLOSURE: {
        if (pc + 6 > bc_len) return false;
        uint32_t dst = c[1], env_base = c[2], env_count = c[3];
        uint32_t fid = bc_u16(c + 4);
        if (!reg_ok(fn, dst) || env_base > fn->nregs ||
            env_count > (uint32_t)fn->nregs - env_base || fid >= p->nfuncs) {
          return false;
        }
        uint32_t cold =
            cold_add(e, COLD_CLOSURE, (int32_t)(pc + 6));
        if (e->oom) return false;
        JColdBlock *cb = &e->colds[cold];
        cb->a = (uint8_t)env_base;
        cb->b = (uint8_t)env_count;
        cb->c = (uint8_t)dst;
        cb->imm = fid;
        emit_cold_b(e, cold);
        pc += 6;
        break;
      }
      case OP_GETCAP: {
        if (pc + 3 > bc_len) return false;
        uint32_t dst = c[1], cap_idx = c[2];
        if (!reg_ok(fn, dst) || cap_idx > 255u) return false;
        /* Slot 0 of a closure frame holds the closure value itself. */
        emit(e, enc_ldr_w(9, 20, 0));
        emit(e, enc_lsl_w(10, 9, 3));
        emit(e, enc_lsr_w(10, 10, 3));
        emit(e, enc_ldr_x(11, 19, (int)offsetof(VM, heap)));
        emit(e, enc_add_x_reg(12, 11, 10, 2));
        emit(e, enc_ldr_w(13, 12, 8 + (int)cap_idx * 4));
        emit(e, enc_str_w(13, 20, (int)dst * 4));
        pc += 3;
        break;
      }
      case OP_SETCAP: {
        if (pc + 3 > bc_len) return false;
        uint32_t cap_idx = c[1], src = c[2];
        if (!reg_ok(fn, src) || cap_idx > 255u) return false;
        emit(e, enc_ldr_w(9, 20, 0));
        emit(e, enc_lsl_w(10, 9, 3));
        emit(e, enc_lsr_w(10, 10, 3));
        emit(e, enc_ldr_x(11, 19, (int)offsetof(VM, heap)));
        emit(e, enc_add_x_reg(12, 11, 10, 2));
        emit(e, enc_ldr_w(13, 20, (int)src * 4));
        emit(e, enc_str_w(13, 12, 8 + (int)cap_idx * 4));
        pc += 3;
        break;
      }
      case OP_CALLV: {
        if (pc + 5 > bc_len) return false;
        uint32_t dst = c[1], fn_reg = c[2], base = c[3], argc = c[4];
        if (!reg_ok(fn, dst) || !reg_ok(fn, fn_reg) || base > fn->nregs ||
            argc > (uint32_t)fn->nregs - base) {
          return false;
        }
        uint32_t cold =
            cold_add(e, COLD_CALLV, (int32_t)(pc + 5));
        if (e->oom) return false;
        JColdBlock *cb = &e->colds[cold];
        cb->a = (uint8_t)fn_reg;
        cb->b = (uint8_t)base;
        cb->c = (uint8_t)argc;
        cb->d = (uint8_t)dst;
        emit_cold_b(e, cold);
        pc += 5;
        break;
      }
      case OP_CALLVA: {
        if (pc + 4 > bc_len) return false;
        uint32_t dst = c[1], fn_reg = c[2], arr_reg = c[3];
        if (!reg_ok(fn, dst) || !reg_ok(fn, fn_reg) ||
            !reg_ok(fn, arr_reg)) {
          return false;
        }
        uint32_t cold =
            cold_add(e, COLD_CALLVA, (int32_t)(pc + 4));
        if (e->oom) return false;
        JColdBlock *cb = &e->colds[cold];
        cb->a = (uint8_t)fn_reg;
        cb->b = (uint8_t)arr_reg;
        cb->c = (uint8_t)dst;
        emit_cold_b(e, cold);
        pc += 4;
        break;
      }
      case OP_ASM: {
        if (pc + 6 > bc_len) return false;
        uint32_t dst = c[1], base = c[2], argc = c[3];
        uint32_t snip = bc_u16(c + 4);
        if (!reg_ok(fn, dst) || argc > 4u || base > fn->nregs ||
            argc > (uint32_t)fn->nregs - base || snip >= p->nasm) {
          return false;
        }
        TjAsmSnippet *s = &p->asm_snips[snip];
        for (uint32_t i = 0; i < argc; i++) {
          emit(e, enc_ldr_w(9, 20, (int)(base + i) * 4));
          emit(e, enc_lsl_w(10, 9, 3));
          emit(e, enc_lsr_w(10, 10, 3));
          emit(e, enc_ldr_x(11, 19, (int)offsetof(VM, heap)));
          emit(e, enc_add_x_reg(11, 11, 10, 2));
          emit(e, enc_ldr_w(12, 11, 4));
          emit(e, enc_ldr_w(13, 11, 8));
          emit(e, enc_lsl_x(13, 13, 32));
          emit(e, enc_orr_x((int)i, 12, 13));
        }
        for (uint32_t i = 0; i < s->count; i++) {
          emit(e, p->asm_words[s->off + i]);
        }
        emit(e, enc_mov_x(1, 0));
        emit(e, enc_mov_x(0, 19));
        emit_call_rt_helper(e, TJ_RT_HELPER_ASM_RESULT);
        emit_reload_regs(e);
        emit(e, enc_str_w(0, 20, (int)dst * 4));
        pc += 6;
        break;
      }
      default:
        return false;
    }
    cold_snapshot_spills(e, cold_mark, cur, fn->nregs);
    if (op_dst != 0xFF) {
      if (e->fast_unboxed && dloc.kind == IR_LOC_REG) {
        cur[op_dst] = dloc;
        fast_dirty |= 1ull << op_dst;
      } else {
        cur[op_dst] = (dst_reg_ev && op_dst != 0xFF)
                          ? dloc
                          : vloc_slot(op_dst);
      }
    }
    if (op == OP_JZ || op == OP_JNZ || op == OP_JMP ||
        op == OP_RET || op == OP_RETNIL) {
      if (e->fast_unboxed) {
        if (op == OP_RET || op == OP_RETNIL) {
          fast_cache_clear(cur, fn->nregs, &fast_dirty);
        }
      } else {
        ir_reset_locs(cur, fn->nregs);
      }
    }
  }
  if (e->oom) {
    return false;
  }
  if (active_floop) {
    if (!emit_fmloop_exit_stubs(e, active_floop)) {
      return false;
    }
    active_floop = NULL;
  }

  uint32_t epilogue = e->len;
  if (e->fast_native) {
    emit(e, enc_ldp_x(20, 30, 31, 0));
    emit(e, enc_add_sp_imm(e->fast_frame_bytes));
    emit(e, A64_RET);
  } else {
    for (uint32_t p = 0; p < e->saved_dreg_pairs; p++) {
      emit(e, enc_ldp_d(8 + (int)p * 2, 9 + (int)p * 2, 31,
                        (int)e->dreg_save_off + (int)p * 16));
    }
    {
      uint32_t off = 32u;
      for (int reg = 22; reg <= 28; reg++) {
        if (e->save_mask & (1u << (uint32_t)(reg - 22))) {
          emit(e, enc_ldr_x(reg, 31, (int)off));
          off += 8u;
        }
      }
    }
    emit(e, enc_ldp_x(21, 30, 31, 16));
    emit(e, enc_ldp_x(19, 20, 31, 0));
    emit(e, enc_add_sp_imm(e->frame_bytes));
    emit(e, A64_RET);
  }
  if (e->oom) {
    return false;
  }
  e->epilogue_idx = epilogue;
  e->bc_map[bc_len] = epilogue;

  /*
   * Optional OSR entry: it executes the normal prologue and jumps straight
   * to the hot loop header. The interpreter has already populated the frame
   * slots, so the generated loop can continue and return normally.
   */
  bool osr_in_fmloop = false;
  if (e->osr_bc >= 0) {
    for (uint32_t i = 0; i < e->nfloops; i++) {
      FLoopSpec *fl = &e->floops[i];
      if ((uint32_t)e->osr_bc > fl->header &&
          (uint32_t)e->osr_bc < fl->end_pc) {
        osr_in_fmloop = true;
        break;
      }
    }
  }
  if (!e->fast_native && e->osr_bc >= 0 && !osr_in_fmloop) {
    if ((uint32_t)e->osr_bc > bc_len ||
        e->bc_map[e->osr_bc] == UINT32_MAX) {
      return false;
    }
    e->osr_off = e->len * 4u;
    emit_prologue(e);
    emit_raw_hoist_entry(e);
    for (uint32_t li = 0; li < e->nloops; li++) {
      LoopSpec *ls = &e->loops[li];
      if ((uint32_t)e->osr_bc > ls->header &&
          (uint32_t)e->osr_bc < ls->end_pc) {
        emit_loop_guard_for(e, ls, (uint32_t)e->osr_bc);
      }
    }
    uint32_t br = e->len;
    emit(e, enc_b());
    fixup_bc(e, br, e->osr_bc, FIX_B, 0);
    if (e->oom) {
      return false;
    }
  }

  if (e->fast_native) {
    emit_fast_boundary_fail(e);
  }
  if (!emit_cold_blocks(e)) {
    return false;
  }

  for (uint32_t i = 0; i < e->nfixups; i++) {
    JFixup *f = &e->fixups[i];
    uint32_t target;
    if (f->target_bc == -2) {
      target = epilogue;
    } else if (f->target_bc == -1) {
      target = f->target_idx;
    } else {
      if (f->target_bc < 0 || (uint32_t)f->target_bc > bc_len) {
        return false;
      }
      target = e->bc_map[f->target_bc];
      if (target == UINT32_MAX) {
        return false;
      }
    }
    int64_t delta = (int64_t)target - (int64_t)f->instr;
    if (f->kind == FIX_B || f->kind == FIX_BL) {
      if (delta < -(1LL << 25) || delta >= (1LL << 25)) {
        return false;
      }
      e->code[f->instr] |= (uint32_t)delta & 0x03FFFFFFu;
    } else {
      if (delta < -(1LL << 18) || delta >= (1LL << 18)) {
        return false;
      }
      e->code[f->instr] |= ((uint32_t)delta & 0x7FFFFu) << 5;
    }
  }

  return append_code_alignment(e);
}

static uint64_t jit_hash_u32(uint64_t h, uint32_t v) {
  uint8_t b[4];
  b[0] = (uint8_t)(v & 0xFFu);
  b[1] = (uint8_t)((v >> 8) & 0xFFu);
  b[2] = (uint8_t)((v >> 16) & 0xFFu);
  b[3] = (uint8_t)((v >> 24) & 0xFFu);
  return tj_hash64_update(h, b, sizeof(b));
}

static uint64_t jit_hash_bytes(uint64_t h, const void *p, size_t n) {
  if (n && p) {
    h = tj_hash64_update(h, (const uint8_t *)p, n);
  }
  return h;
}

static uint64_t jit_program_hash(VM *vm) {
  if (!vm->jit_program_hash_ready) {
    if (vm->prog->jit_program_hash_valid) {
      vm->jit_program_hash = vm->prog->jit_program_hash;
    } else {
      vm->jit_program_hash = tj_program_jit_hash(vm->prog);
    }
    vm->jit_program_hash_ready = true;
  }
  return vm->jit_program_hash;
}

static uint64_t jit_abi_sig(void) {
  uint64_t words[] = {
      sizeof(VM),
      sizeof(TjValue),
      sizeof(TjFunc),
      sizeof(TjFuncRuntime),
      sizeof(Program),
      offsetof(VM, rt_helpers),
      offsetof(VM, func_rt),
      offsetof(VM, func_rt_map),
      offsetof(VM, func_rt_count),
      offsetof(VM, prog),
      offsetof(VM, stack),
      offsetof(VM, stack_cap),
      offsetof(VM, stack_peak),
      offsetof(VM, sp),
      offsetof(VM, const_vals),
      offsetof(VM, heap),
      offsetof(VM, heap_used),
      offsetof(VM, heap_cap),
      offsetof(VM, heap_allocs),
      offsetof(VM, heap_peak_used),
      offsetof(VM, small_free2),
      offsetof(VM, small_free3),
      offsetof(VM, small_free4),
      offsetof(VM, gc_young_limit),
      offsetof(VM, cold_stubs),
      offsetof(VM, numeric_stubs),
      offsetof(VM, numeric_neg_stub),
      offsetof(VM, numeric_sqrt_stub),
      offsetof(TjFunc, reserved2),
      offsetof(TjFuncRuntime, jit_code),
      offsetof(TjFuncRuntime, osr_off),
      offsetof(Program, funcs),
      (uint64_t)TJ_RT_HELPER_COUNT,
      (uint64_t)TJ_JIT_DEOPT_ABI,
      (uint64_t)TJ_JIT_GC_ROOT_ABI,
  };
  uint64_t h = 1469598103934665603ULL;
  return tj_hash64_update(h, (const uint8_t *)words, sizeof(words));
}

static uint64_t jit_feedback_hash(VM *vm, uint32_t fid,
                                  const TjFunc *fn) {
  uint64_t h = 1469598103934665603ULL;
  uint8_t *fb = tj_vm_feedback(vm, fid, false);
  h = jit_hash_u32(h, fb ? 1u : 0u);
  h = jit_hash_u32(h, fn->code_len);
  if (fb) {
    h = jit_hash_bytes(h, fb, fn->code_len);
  }
  return h;
}

static bool jit_make_cache_key(VM *vm, uint32_t fid, const TjFunc *fn,
                               int32_t osr_bc, TjJitCacheKey *key) {
  if (!key || osr_bc < -1) {
    return false;
  }
  memset(key, 0, sizeof(*key));
  key->version = TJ_JIT_CACHE_VERSION;
  key->arch = TJ_JIT_ARCH_ARM64;
  key->compiler_version = TJ_JIT_COMPILER_VERSION;
  key->fid = fid;
  key->osr_bc = osr_bc;
  key->code_len = fn->code_len;
  key->flags = (uint32_t)fn->flags & TJ_JIT_STATIC_FUNC_FLAGS;
  key->abi_sig = jit_abi_sig();
  key->program_hash = jit_program_hash(vm);
  key->feedback_hash = jit_feedback_hash(vm, fid, fn);
  return true;
}

#define JIT_STUB_PACK_MAGIC 0x4B505453u /* STPK */
#define JIT_STUB_PACK_VERSION 1u
#define JIT_STUB_PACK_NUM_COUNT ((uint32_t)(OP_GE - OP_ADD + 1u))

static void jit_pack_put32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t jit_pack_get32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t jit_pack_header_bytes(uint32_t n_cold, uint32_t n_num) {
  uint32_t bytes = 24u + (n_cold * 2u + n_num * 2u + 4u) * 4u;
  return (bytes + 7u) & ~7u;
}

static uint8_t *jit_build_stub_pack(VM *vm, size_t *out_size) {
  const uint32_t nc = (uint32_t)TJ_COLD_STUB_COUNT;
  const uint32_t nn = JIT_STUB_PACK_NUM_COUNT;
  uint32_t *cold_code[TJ_COLD_STUB_COUNT] = {0};
  uint32_t cold_len[TJ_COLD_STUB_COUNT] = {0};
  uint32_t *num_code[JIT_STUB_PACK_NUM_COUNT] = {0};
  uint32_t num_len[JIT_STUB_PACK_NUM_COUNT] = {0};
  uint32_t *neg_code = NULL;
  uint32_t neg_len = 0;
  uint32_t *sqrt_code = NULL;
  uint32_t sqrt_len = 0;
  bool ok = true;
  for (uint32_t i = 0; i < nc && ok; i++) {
    cold_code[i] = jit_emit_cold_stub_buffer(vm, i, &cold_len[i]);
    if (!cold_code[i]) {
      ok = false;
    }
  }
  for (uint32_t i = 0; i < nn && ok; i++) {
    num_code[i] = jit_emit_stub_buffer(
        vm, emit_numeric_binop_stub, (uint8_t)(OP_ADD + i), &num_len[i]);
    if (!num_code[i]) {
      ok = false;
    }
  }
  if (ok) {
    neg_code = jit_emit_stub_buffer(vm, emit_neg_stub_entry, 0, &neg_len);
    ok = neg_code != NULL;
  }
  if (ok) {
    sqrt_code =
        jit_emit_stub_buffer(vm, emit_sqrt_stub_entry, 0, &sqrt_len);
    ok = sqrt_code != NULL;
  }
  if (!ok) {
    for (uint32_t i = 0; i < nc; i++) {
      free(cold_code[i]);
    }
    for (uint32_t i = 0; i < nn; i++) {
      free(num_code[i]);
    }
    free(neg_code);
    free(sqrt_code);
    return NULL;
  }
  uint32_t hdr_bytes = jit_pack_header_bytes(nc, nn);
  uint32_t cur = hdr_bytes;
  uint32_t cold_off[TJ_COLD_STUB_COUNT];
  uint32_t num_off[JIT_STUB_PACK_NUM_COUNT];
  for (uint32_t i = 0; i < nc; i++) {
    cold_off[i] = cur;
    cur = (cur + cold_len[i] + 7u) & ~7u;
  }
  for (uint32_t i = 0; i < nn; i++) {
    num_off[i] = cur;
    cur = (cur + num_len[i] + 7u) & ~7u;
  }
  uint32_t neg_off = cur;
  cur = (cur + neg_len + 7u) & ~7u;
  uint32_t sqrt_off = cur;
  cur = (cur + sqrt_len + 7u) & ~7u;
  uint32_t total = cur;
  uint8_t *pack = calloc(1, total);
  if (!pack) {
    for (uint32_t i = 0; i < nc; i++) {
      free(cold_code[i]);
    }
    for (uint32_t i = 0; i < nn; i++) {
      free(num_code[i]);
    }
    free(neg_code);
    free(sqrt_code);
    return NULL;
  }
  jit_pack_put32(pack + 0, JIT_STUB_PACK_MAGIC);
  jit_pack_put32(pack + 4, JIT_STUB_PACK_VERSION);
  jit_pack_put32(pack + 8, nc);
  jit_pack_put32(pack + 12, nn);
  jit_pack_put32(pack + 16, total);
  jit_pack_put32(pack + 20, 0);
  uint32_t q = 24u;
  for (uint32_t i = 0; i < nc; i++, q += 4u) {
    jit_pack_put32(pack + q, cold_off[i]);
  }
  for (uint32_t i = 0; i < nc; i++, q += 4u) {
    jit_pack_put32(pack + q, cold_len[i]);
  }
  for (uint32_t i = 0; i < nn; i++, q += 4u) {
    jit_pack_put32(pack + q, num_off[i]);
  }
  for (uint32_t i = 0; i < nn; i++, q += 4u) {
    jit_pack_put32(pack + q, num_len[i]);
  }
  jit_pack_put32(pack + q, neg_off);
  jit_pack_put32(pack + q + 4u, neg_len);
  jit_pack_put32(pack + q + 8u, sqrt_off);
  jit_pack_put32(pack + q + 12u, sqrt_len);
  for (uint32_t i = 0; i < nc; i++) {
    memcpy(pack + cold_off[i], cold_code[i], cold_len[i]);
    free(cold_code[i]);
  }
  for (uint32_t i = 0; i < nn; i++) {
    memcpy(pack + num_off[i], num_code[i], num_len[i]);
    free(num_code[i]);
  }
  memcpy(pack + neg_off, neg_code, neg_len);
  memcpy(pack + sqrt_off, sqrt_code, sqrt_len);
  free(neg_code);
  free(sqrt_code);
  *out_size = total;
  return pack;
}

static bool jit_stub_pack_range_ok(uint32_t off, uint32_t len,
                                   uint32_t total, uint32_t hdr_bytes) {
  if ((off & 7u) != 0 || (len & 3u) != 0 || off < hdr_bytes ||
      (uint64_t)off + len > total) {
    return false;
  }
  return true;
}

static bool jit_install_stub_pack_map(VM *vm, uint8_t *map, size_t map_size,
                                      const TjJitCodeBlob *hdr) {
  if (!vm || !map || !hdr ||
      (uint64_t)hdr->code_off + hdr->code_size > map_size) {
    return false;
  }
  const uint8_t *base = map + hdr->code_off;
  uint32_t psize = hdr->code_size;
  if (psize < 24u ||
      jit_pack_get32(base + 0) != JIT_STUB_PACK_MAGIC ||
      jit_pack_get32(base + 4) != JIT_STUB_PACK_VERSION) {
    return false;
  }
  uint32_t nc = jit_pack_get32(base + 8);
  uint32_t nn = jit_pack_get32(base + 12);
  uint32_t total = jit_pack_get32(base + 16);
  if (nc != (uint32_t)TJ_COLD_STUB_COUNT ||
      nn != JIT_STUB_PACK_NUM_COUNT || total != psize) {
    return false;
  }
  uint32_t hdr_bytes = jit_pack_header_bytes(nc, nn);
  if (hdr_bytes > psize) {
    return false;
  }
  uint32_t q = 24u;
  uint32_t cold_off[TJ_COLD_STUB_COUNT];
  uint32_t cold_len[TJ_COLD_STUB_COUNT];
  uint32_t num_off[JIT_STUB_PACK_NUM_COUNT];
  uint32_t num_len[JIT_STUB_PACK_NUM_COUNT];
  for (uint32_t i = 0; i < nc; i++, q += 4u) {
    cold_off[i] = jit_pack_get32(base + q);
  }
  for (uint32_t i = 0; i < nc; i++, q += 4u) {
    cold_len[i] = jit_pack_get32(base + q);
  }
  for (uint32_t i = 0; i < nn; i++, q += 4u) {
    num_off[i] = jit_pack_get32(base + q);
  }
  for (uint32_t i = 0; i < nn; i++, q += 4u) {
    num_len[i] = jit_pack_get32(base + q);
  }
  uint32_t neg_off = jit_pack_get32(base + q);
  uint32_t neg_len = jit_pack_get32(base + q + 4u);
  uint32_t sqrt_off = jit_pack_get32(base + q + 8u);
  uint32_t sqrt_len = jit_pack_get32(base + q + 12u);
  for (uint32_t i = 0; i < nc; i++) {
    if (!jit_stub_pack_range_ok(cold_off[i], cold_len[i], psize,
                                hdr_bytes)) {
      return false;
    }
  }
  for (uint32_t i = 0; i < nn; i++) {
    if (!jit_stub_pack_range_ok(num_off[i], num_len[i], psize,
                                hdr_bytes)) {
      return false;
    }
  }
  if (!jit_stub_pack_range_ok(neg_off, neg_len, psize, hdr_bytes) ||
      !jit_stub_pack_range_ok(sqrt_off, sqrt_len, psize, hdr_bytes)) {
    return false;
  }
  if (mprotect(map, map_size, PROT_READ | PROT_EXEC) != 0) {
    return false;
  }
  JitSharedMap *sm = calloc(1, sizeof(*sm));
  if (!sm) {
    return false;
  }
  sm->base = map;
  sm->size = map_size;
  sm->next = vm->jit_shared_maps;
  vm->jit_shared_maps = sm;
  vm->jit_shared_bytes += (uint64_t)map_size;
  for (uint32_t i = 0; i < nc; i++) {
    vm->cold_stubs[i] = map + hdr->code_off + cold_off[i];
  }
  for (uint32_t i = 0; i < nn; i++) {
    vm->numeric_stubs[i] = map + hdr->code_off + num_off[i];
  }
  vm->numeric_neg_stub = map + hdr->code_off + neg_off;
  vm->numeric_sqrt_stub = map + hdr->code_off + sqrt_off;
  vm->jit_stub_pack_loaded = true;
  __builtin___clear_cache((char *)map, (char *)map + map_size);
  return true;
}

static void jit_ensure_stub_pack(VM *vm) {
  if (!vm || vm->jit_stub_pack_attempted) {
    return;
  }
  vm->jit_stub_pack_attempted = true;
  if (!vm->cfg.jit_cache_socket || !*vm->cfg.jit_cache_socket ||
      vm->jit_cache_broken) {
    return;
  }
  TjJitCacheKey key;
  memset(&key, 0, sizeof(key));
  key.version = TJ_JIT_CACHE_VERSION;
  key.arch = TJ_JIT_ARCH_ARM64;
  key.compiler_version = TJ_JIT_COMPILER_VERSION;
  key.fid = UINT32_MAX;
  key.osr_bc = -1;
  key.code_len = 0;
  key.flags = 0;
  key.abi_sig = jit_abi_sig();
  key.program_hash = 0;
  key.feedback_hash = 0;
  uint8_t *map = NULL;
  size_t map_size = 0;
  const TjJitCodeBlob *hdr = NULL;
  char err[256];
  err[0] = '\0';
  int r = tj_jit_cache_fetch(vm->cfg.jit_cache_socket, &key, &map,
                             &map_size, &hdr, err, sizeof(err));
  if (r == 1) {
    if (!jit_install_stub_pack_map(vm, map, map_size, hdr)) {
      munmap(map, map_size);
    }
    return;
  }
  if (r < 0) {
    return;
  }
  size_t pack_size = 0;
  uint8_t *pack = jit_build_stub_pack(vm, &pack_size);
  if (!pack) {
    return;
  }
  size_t blob_size = 0;
  uint8_t *blob = tj_jit_blob_build(
      &key, 0, 0, 0, 32, 0, 0, 0, (const uint32_t *)pack,
      (uint32_t)pack_size, NULL, 0, &blob_size, err, sizeof(err));
  free(pack);
  if (!blob) {
    return;
  }
  bool stored = tj_jit_cache_store(vm->cfg.jit_cache_socket, blob, blob_size,
                                   err, sizeof(err));
  free(blob);
  if (!stored) {
    return;
  }
  map = NULL;
  map_size = 0;
  hdr = NULL;
  r = tj_jit_cache_fetch(vm->cfg.jit_cache_socket, &key, &map, &map_size,
                         &hdr, err, sizeof(err));
  if (r == 1) {
    if (!jit_install_stub_pack_map(vm, map, map_size, hdr)) {
      munmap(map, map_size);
    }
  }
}

static bool jit_apply_cached_relocs(VM *vm, const TjJitReloc *relocs,
                                    uint32_t nrelocs) {
  for (uint32_t i = 0; i < nrelocs; i++) {
    const TjJitReloc *r = &relocs[i];
    switch (r->kind) {
      case TJ_JIT_RELOC_HELPER_TABLE:
        if (r->helper >= TJ_RT_HELPER_COUNT ||
            !vm->rt_helpers[r->helper]) {
          return false;
        }
        break;
      case TJ_JIT_RELOC_COLD_STUB:
        if (r->helper >= TJ_COLD_STUB_COUNT ||
            !jit_get_cold_stub(vm, r->helper)) {
          return false;
        }
        break;
      case TJ_JIT_RELOC_NUMERIC_STUB:
        if (r->helper < (uint32_t)OP_ADD ||
            r->helper > (uint32_t)OP_GE ||
            !jit_get_numeric_stub(vm, (uint8_t)r->helper)) {
          return false;
        }
        break;
      case TJ_JIT_RELOC_NUMERIC_NEG:
        if (!jit_get_numeric_neg_stub(vm)) {
          return false;
        }
        break;
      case TJ_JIT_RELOC_NUMERIC_SQRT:
        if (!jit_get_numeric_sqrt_stub(vm)) {
          return false;
        }
        break;
      default:
        return false;
    }
  }
  return true;
}

static bool jit_install_cached_code(VM *vm, uint32_t fid, TjFunc *fn,
                                    int32_t osr_bc,
                                    const TjJitCacheKey *key,
                                    uint8_t *map, size_t map_size,
                                    const TjJitCodeBlob *hdr) {
  if (!map || !hdr || !key || !fn) {
    if (map) {
      munmap(map, map_size);
    }
    return false;
  }
  /*
   * hdr points into map.  Keep a local copy so the executable-fallback path
   * can munmap(map) before updating TjFunc metadata without a use-after-unmap.
   */
  TjJitCodeBlob h;
  memcpy(&h, hdr, sizeof(h));
  if (h.fid != fid || h.osr_bc != osr_bc || h.code_len != fn->code_len ||
      h.nregs != fn->nregs || h.reserved != key->flags ||
      (uint64_t)h.code_off + h.code_size > map_size ||
      (uint64_t)h.reloc_off +
              (uint64_t)h.reloc_count * sizeof(TjJitReloc) >
          map_size) {
    munmap(map, map_size);
    return false;
  }
  const TjJitReloc *relocs =
      (const TjJitReloc *)(map + h.reloc_off);
  if (!jit_apply_cached_relocs(vm, relocs, h.reloc_count)) {
    munmap(map, map_size);
    return false;
  }
  uint8_t *installed = NULL;
  if (mprotect(map, map_size, PROT_READ | PROT_EXEC) == 0) {
    JitSharedMap *sm = calloc(1, sizeof(*sm));
    if (sm) {
      sm->base = map;
      sm->size = map_size;
      sm->next = vm->jit_shared_maps;
      vm->jit_shared_maps = sm;
      installed = map + h.code_off;
      vm->jit_shared_bytes += (uint64_t)map_size;
      __builtin___clear_cache((char *)installed,
                              (char *)installed + h.code_size);
    }
  }
  if (!installed) {
    installed = jit_install_code(
        vm, (const uint32_t *)(map + h.code_off), h.code_size);
    munmap(map, map_size);
    if (!installed) {
      return false;
    }
  }
  TjFuncRuntime *rt = vm_func_rt(vm, fid);
  rt->jit_code = installed;
  rt->jit_size = h.code_size;
  rt->osr_off = h.osr_off;
  rt->hot = 0;
  rt->flags |= F_COMPILED;
  vm->jit_code_bytes += h.code_size;
  vm->jit_cache_hits++;
  if (h.flags & TJ_JIT_BLOB_FLAG_FAST_NATIVE) {
    vm->jit_fast_funcs++;
  }
  return true;
}

static bool jit_try_cache_hit(VM *vm, uint32_t fid, TjFunc *fn,
                              int32_t osr_bc) {
  if (!vm->cfg.jit_cache_socket || !*vm->cfg.jit_cache_socket ||
      vm->jit_cache_broken) {
    return false;
  }
  TjJitCacheKey key;
  if (!jit_make_cache_key(vm, fid, fn, osr_bc, &key)) {
    return false;
  }
  uint8_t *map = NULL;
  size_t map_size = 0;
  const TjJitCodeBlob *hdr = NULL;
  char err[256];
  err[0] = '\0';
  int r = tj_jit_cache_fetch(vm->cfg.jit_cache_socket, &key, &map,
                             &map_size, &hdr, err, sizeof(err));
  if (r == 0) {
    vm->jit_cache_misses++;
    return false;
  }
  if (r < 0) {
    vm->jit_cache_broken = true;
    return false;
  }
  if (!jit_install_cached_code(vm, fid, fn, osr_bc, &key, map, map_size,
                               hdr)) {
    vm->jit_cache_broken = true;
    vm->jit_cache_misses++;
    return false;
  }
  return true;
}

static void jit_maybe_store_code(VM *vm, uint32_t fid, const TjFunc *fn,
                                 int32_t osr_bc, JE *e, uint32_t bytes) {
  if (!vm->cfg.jit_cache_socket || !*vm->cfg.jit_cache_socket ||
      vm->jit_cache_broken || bytes == 0) {
    return;
  }
  TjJitCacheKey key;
  if (!jit_make_cache_key(vm, fid, fn, osr_bc, &key)) {
    return;
  }
  uint32_t flags = e->fast_native ? TJ_JIT_BLOB_FLAG_FAST_NATIVE : 0u;
  uint32_t hoist_kind = e->hoist_valid ? (uint32_t)e->hoist_kind : 0u;
  uint32_t hoist_param = e->hoist_valid ? (uint32_t)e->hoist_param : 0u;
  size_t blob_size = 0;
  char err[256];
  err[0] = '\0';
  uint8_t *blob = tj_jit_blob_build(
      &key, flags, e->osr_off, fn->nregs, e->frame_bytes, e->save_mask,
      hoist_kind, hoist_param, e->code, bytes, e->relocs, e->nrelocs,
      &blob_size, err, sizeof(err));
  if (!blob) {
    return;
  }
  if (tj_jit_cache_store(vm->cfg.jit_cache_socket, blob, blob_size, err,
                         sizeof(err))) {
    vm->jit_cache_puts++;
  }
  free(blob);
}

bool tj_jit_compile(VM *vm, uint32_t fid, int32_t osr_bc) {
  if (fid >= vm->prog->nfuncs) {
    return false;
  }
  TjFunc *fn = &vm->prog->funcs[fid];
  TjFuncRuntime *rt = vm_func_rt(vm, fid);
  if (rt->flags & F_COMPILED) {
    return true;
  }
  if ((fn->flags | rt->flags) & (F_JIT_DISABLED | F_COMPILING)) {
    return false;
  }
  if (vm->cfg.jit_cache_socket && *vm->cfg.jit_cache_socket &&
      !vm->jit_stub_pack_attempted) {
    jit_ensure_stub_pack(vm);
  }
  rt->flags |= F_COMPILING;
  if (jit_try_cache_hit(vm, fid, fn, osr_bc)) {
    rt->flags &= (uint8_t)~F_COMPILING;
    return true;
  }

  JE e;
  memset(&e, 0, sizeof(e));
  e.vm = vm;
  e.fn = fn;
  e.fid = fid;
  e.bc = vm->prog->code + fn->code_off;
  e.bc_len = fn->code_len;
  e.osr_bc = osr_bc;
  e.track_relocs = true;

  uint64_t initial_cap = (uint64_t)fn->code_len * 12u + 256u;
  if (initial_cap > 0x00FFFFFFu) {
    rt->flags |= F_JIT_DISABLED;
    rt->flags &= (uint8_t)~F_COMPILING;
    return false;
  }
  e.cap = (uint32_t)initial_cap;
  e.code = malloc((size_t)e.cap * sizeof(uint32_t));
  e.bc_map = malloc(((size_t)fn->code_len + 1u) * sizeof(uint32_t));
  if (!e.code || !e.bc_map) {
    free(e.code);
    free(e.bc_map);
    rt->flags |= F_JIT_DISABLED;
    rt->flags &= (uint8_t)~F_COMPILING;
    return false;
  }
  memset(e.bc_map, 0xFF, ((size_t)fn->code_len + 1u) * sizeof(uint32_t));

  analyze_loops(&e);
  analyze_f64_loops(&e);
  analyze_raw_hoist(&e);
  analyze_raw_fuse(&e);
  e.fast_native = (osr_bc < 0) && fast_qualify(&e);
  IRExcludeRange exstack[8];
  IRExcludeRange *ex = exstack;
  bool ex_heap = false;
  bool ex_failed = false;
  IRPlan plan;
  memset(&plan, 0, sizeof(plan));
  uint32_t nex = e.fast_native ? 0u : (e.nloops + e.nfloops + e.nfuse);
  if (nex > 8u) {
    ex = malloc((size_t)nex * sizeof(IRExcludeRange));
    if (ex) {
      ex_heap = true;
    } else {
      ex_failed = true;
      ex = exstack;
      nex = 0;
    }
  }
  for (uint32_t i = 0; i < nex; i++) {
    if (i < e.nloops) {
      ex[i].header = e.loops[i].header;
      ex[i].end_pc = e.loops[i].end_pc;
    } else if (i < e.nloops + e.nfloops) {
      FLoopSpec *fl = &e.floops[i - e.nloops];
      ex[i].header = fl->header;
      ex[i].end_pc = fl->end_pc;
    } else {
      RawFuseSite *fs = &e.fuse_sites[i - e.nloops - e.nfloops];
      ex[i].header = fs->add_pc;
      ex[i].end_pc = fs->access_pc + 4u;
    }
  }
  if (!e.fast_native && !ex_failed &&
      !ir_build_plan(e.bc, e.bc_len, fn,
                     tj_vm_feedback(vm, fid, false), ex, nex, fid,
                     vm->cfg.dump_ir, stderr, &plan)) {
    memset(&plan, 0, sizeof(plan));
  }
  if (e.fast_native && plan.ok) {
    ir_plan_filter_fast_regs(&plan);
  }
  if (e.fast_native) {
    e.fast_frame_bytes =
        16u + (((uint32_t)fn->nregs * 4u + 15u) & ~15u);
    e.frame_bytes = e.fast_frame_bytes;
    e.save_mask = 0;
  } else {
    uint32_t max_dreg = 0;
    uint32_t max_stack_shadow = 0;
    for (uint32_t i = 0; i < e.nfloops; i++) {
      FLoopSpec *fl = &e.floops[i];
      if (fl->dreg_count > max_dreg) {
        max_dreg = fl->dreg_count;
      }
      uint32_t stack_shadow = fl->shadow_count - fl->dreg_count;
      if (stack_shadow > max_stack_shadow) {
        max_stack_shadow = stack_shadow;
      }
    }
    e.saved_dreg_pairs = (uint8_t)((max_dreg + 1u) / 2u);
    e.dreg_save_bytes = (uint32_t)e.saved_dreg_pairs * 16u;
    e.save_mask = (uint8_t)((e.hoist_valid ? 0x07u : 0u) |
                            (plan.ok ? plan.callee_saved_mask : 0u));
    uint32_t callee_bytes =
        (uint32_t)__builtin_popcount((unsigned)e.save_mask) * 8u;
    uint32_t fuse_off = 32u + callee_bytes;
    e.fuse_off = fuse_off;
    uint32_t fuse_bytes = e.nfuse ? 24u : 0u;
    uint32_t frame_base =
        (fuse_off + fuse_bytes + e.dreg_save_bytes +
         max_stack_shadow * 8u + 15u) &
        ~15u;
    uint32_t max_loop_meta = 0;
    for (uint32_t i = 0; i < e.nloops; i++) {
      if (e.loops[i].nmeta > max_loop_meta) {
        max_loop_meta = e.loops[i].nmeta;
      }
    }
    if (max_loop_meta > 2u) {
      e.loop_spill_off = frame_base;
      e.frame_bytes = frame_base + 16u;
    } else {
      e.loop_spill_off = 0;
      e.frame_bytes = frame_base;
    }
  }
  bool ok = translate_function(&e, plan.ok ? &plan : NULL);
  uint8_t *installed = NULL;
  uint64_t bytes64 = (uint64_t)e.len * 4u;
  uint32_t bytes = bytes64 <= UINT32_MAX ? (uint32_t)bytes64 : 0;
  if (ok && bytes > 0 && bytes64 <= UINT32_MAX) {
    installed = jit_install_code(vm, e.code, bytes);
  }
  if (ok && installed) {
    rt->jit_code = installed;
    rt->jit_size = bytes;
    rt->hot = 0;
    rt->osr_off = e.osr_off;
    rt->flags |= F_COMPILED;
    vm->jit_code_bytes += bytes;
    vm->jit_compiles++;
    if (e.fast_native) {
      vm->jit_fast_funcs++;
    }
    if (plan.ok) {
      vm->jit_ir_funcs++;
      vm->jit_ir_values += plan.nvalues;
    }
    jit_maybe_store_code(vm, fid, fn, osr_bc, &e, bytes);
  } else {
    rt->flags |= F_JIT_DISABLED;
  }
  rt->flags &= (uint8_t)~F_COMPILING;

  free(e.code);
  free(e.bc_map);
  free(e.hoist_sites);
  free(e.fuse_sites);
  free(e.fast_unboxed_wrap);
  free(e.fast_unboxed_bool);
  free(e.fast_targets);
  free(e.fast_live);
  free(e.fixups);
  free(e.relocs);
  cold_free(&e);
  loop_free(&e);
  floop_free(&e);
  if (ex_heap) {
    free(ex);
  }
  ir_plan_free(&plan);
  tj_release_allocator_pages();
  return (rt->flags & F_COMPILED) != 0;
}

#else /* !__aarch64__ */

bool tj_jit_compile(VM *vm, uint32_t fid, int32_t osr_bc) {
  (void)osr_bc;
  if (fid < vm->prog->nfuncs) {
    TjFuncRuntime *rt = vm_func_rt(vm, fid);
    if (rt) {
      rt->flags |= F_JIT_DISABLED;
    }
  }
  return false;
}

void tj_jit_after_fork(VM *vm) {
  (void)vm;
}

#endif
