#ifndef TINYJIT_CONTEXT_H
#define TINYJIT_CONTEXT_H

#include <stddef.h>

typedef struct TjCtx TjCtx;
typedef void (*TjCtxEntry)(void *);

TjCtx *tj_ctx_empty(void);
TjCtx *tj_ctx_create(TjCtxEntry fn, void *arg, void *stack,
                     size_t stack_size);
void tj_ctx_destroy(TjCtx *ctx);
void tj_ctx_switch(TjCtx *from, TjCtx *to);

#endif
