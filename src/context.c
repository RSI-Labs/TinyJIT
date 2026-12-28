#define _XOPEN_SOURCE 700
#include "context.h"

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif

#include <stdint.h>
#include <stdlib.h>
#include <ucontext.h>

struct TjCtx {
  ucontext_t uc;
  TjCtxEntry entry;
  void *arg;
};

static void ctx_trampoline(uint32_t lo, uint32_t hi) {
  uintptr_t p = (uintptr_t)lo | ((uintptr_t)hi << 32);
  TjCtx *ctx = (TjCtx *)p;
  TjCtxEntry entry = ctx->entry;
  void *arg = ctx->arg;
  entry(arg);
  abort();
}

TjCtx *tj_ctx_empty(void) {
  return calloc(1, sizeof(TjCtx));
}

TjCtx *tj_ctx_create(TjCtxEntry fn, void *arg, void *stack,
                     size_t stack_size) {
  TjCtx *volatile ctx = calloc(1, sizeof(TjCtx));
  if (!ctx) {
    return NULL;
  }
  ctx->entry = fn;
  ctx->arg = arg;
  if (getcontext(&ctx->uc) != 0) {
    free(ctx);
    return NULL;
  }
  ctx->uc.uc_stack.ss_sp = stack;
  ctx->uc.uc_stack.ss_size = stack_size;
  ctx->uc.uc_link = NULL;
  uintptr_t p = (uintptr_t)ctx;
  makecontext(&ctx->uc, (void (*)(void))ctx_trampoline, 2,
              (uint32_t)(p & 0xFFFFFFFFu), (uint32_t)(p >> 32));
  return ctx;
}

void tj_ctx_destroy(TjCtx *ctx) {
  free(ctx);
}

void tj_ctx_switch(TjCtx *from, TjCtx *to) {
  (void)swapcontext(&from->uc, &to->uc);
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
