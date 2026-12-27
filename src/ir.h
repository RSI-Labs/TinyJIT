#ifndef TINYJIT_IR_H
#define TINYJIT_IR_H

#include "tj.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/*
 * Compact, transient SSA IR + linear-scan register-allocation plan.
 *
 * The IR is built from one TinyJIT bytecode function at JIT compile time,
 * lowered to a list of register-allocation events for the ARM64 translator,
 * and freed immediately after compilation.  Nothing from the IR stays
 * resident, so memory-first programs pay zero persistent IR storage.
 *
 * Spill slots are the function's existing 4-byte VM frame slots (the same
 * slots the interpreter and GC already know about).  This keeps the native
 * frame at 32 bytes and avoids extra stack maps.
 */

typedef enum {
  IR_LOC_SLOT = 0,
  IR_LOC_REG = 1
} IRLocKind;

typedef struct {
  uint8_t kind; /* IRLocKind */
  uint8_t reg;  /* ARM64 w9..w15 when kind == IR_LOC_REG */
  uint8_t slot; /* bytecode register / canonical VM slot */
} IRLoc;

enum {
  IR_EV_LOAD = 0,   /* before instruction: load slot -> reg */
  IR_EV_DEFREG = 1, /* result of this instruction lives in reg */
  IR_EV_STORE = 2   /* after instruction: store reg -> slot */
};

typedef struct {
  uint32_t pc;    /* bytecode offset relative to function start */
  uint8_t kind;   /* IR_EV_* */
  uint8_t phase;  /* 0 before instruction, 1 after instruction */
  uint8_t reg;    /* physical register */
  uint8_t slot;   /* bytecode register / home slot */
} IREvent;

typedef struct {
  uint32_t header;
  uint32_t end_pc;
} IRExcludeRange;

typedef struct {
  IREvent *events;
  uint32_t nevents;
  uint32_t cap_events;
  uint32_t bc_len;
  uint32_t nblocks;
  uint32_t ninsts;
  uint32_t nvalues;
  uint32_t nphis;
  uint32_t nallocated;
  uint32_t max_regs;
  uint8_t callee_saved_mask; /* bits 0..6 => x22..x28 saved by prologue */
  bool ok;
} IRPlan;

/*
 * Build the SSA IR and register allocation plan for a function.
 * `exclude` lists bytecode ranges (e.g. guarded loop specializations) in
 * which no registers may be allocated because the specialized code uses
 * fixed hoisted registers.  `fb` is optional persistent type feedback.
 */
bool ir_build_plan(const uint8_t *bc, uint32_t bc_len, const TjFunc *fn,
                   const uint8_t *fb, const IRExcludeRange *exclude,
                   uint32_t nexclude, uint32_t fid, bool dump_ir,
                   FILE *dump_out, IRPlan *out);
void ir_plan_free(IRPlan *plan);

#endif /* TINYJIT_IR_H */
