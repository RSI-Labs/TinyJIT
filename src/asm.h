#ifndef TINYJIT_ASM_H
#define TINYJIT_ASM_H

#include "tj.h"

#define TJ_ASM_REGS 18u

typedef struct {
  uint32_t *words;
  uint32_t count;
  uint32_t cap;
} TjAsmBuffer;

bool tj_asm_assemble(const char *src, uint32_t len, TjAsmBuffer *out,
                     char *err, size_t errcap);
void tj_asm_buffer_free(TjAsmBuffer *buf);
bool tj_asm_exec(const uint32_t *words, uint32_t count,
                 uint64_t regs[TJ_ASM_REGS], char *err, size_t errcap);

#endif /* TINYJIT_ASM_H */
