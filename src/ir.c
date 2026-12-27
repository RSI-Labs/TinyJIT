#include "ir.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint16_t op;
  uint32_t pc;
  uint32_t def_ssa;
  uint8_t dst_reg; /* 0xff = none */
  uint8_t nsrc;
  uint8_t src_reg[3];
  uint32_t src_ssa[3];
  bool barrier;
  bool terminator;
} IRInst;

typedef struct {
  uint8_t var;
  uint32_t ssa;
  uint32_t *incoming;
} IRPhi;

typedef struct {
  uint32_t start, end; /* bytecode offset range [start, end) */
  int32_t succ[2];
  uint8_t nsucc;
  int32_t *preds;
  uint32_t npreds, cappreds;
  IRInst *insts;
  uint32_t ninst, capinst;
  IRPhi *phis;
  uint32_t nphi, capphi;
} IRBlock;

typedef struct {
  const uint8_t *bc;
  uint32_t bc_len;
  const TjFunc *fn;
  IRBlock *blocks;
  uint32_t nblocks;
  int32_t *idom;
  int32_t *dt_head;
  int32_t *dt_next;
  int words;
  uint64_t *df;
  uint32_t *ssa_home;
  int32_t *ssa_def_blk;
  int32_t *ssa_def_inst;
  uint32_t nssa, capssa;
  uint32_t *current;
  uint32_t *undo_var;
  uint32_t *undo_old;
  uint32_t undo_n, capundo;
  bool ok;
} IRCtx;

static int ir_op_len(uint8_t op) {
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

static uint16_t ir_u16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int16_t ir_i16(const uint8_t *p) {
  return (int16_t)ir_u16(p);
}

static uint32_t ir_new_ssa(IRCtx *c, uint8_t home, int32_t def_blk,
                           int32_t def_inst) {
  if (c->nssa == c->capssa) {
    uint32_t nc = c->capssa ? c->capssa * 2u : 128u;
    uint32_t *nh = realloc(c->ssa_home, (size_t)nc * sizeof(uint32_t));
    if (!nh) {
      c->ok = false;
      return 0;
    }
    c->ssa_home = nh;
    int32_t *nb =
        realloc(c->ssa_def_blk, (size_t)nc * sizeof(int32_t));
    if (!nb) {
      c->ok = false;
      return 0;
    }
    c->ssa_def_blk = nb;
    int32_t *ni =
        realloc(c->ssa_def_inst, (size_t)nc * sizeof(int32_t));
    if (!ni) {
      c->ok = false;
      return 0;
    }
    c->ssa_def_inst = ni;
    c->capssa = nc;
  }
  uint32_t id = c->nssa++;
  c->ssa_home[id] = home;
  c->ssa_def_blk[id] = def_blk;
  c->ssa_def_inst[id] = def_inst;
  return id;
}

static bool ir_add_inst(IRBlock *b, IRInst in) {
  if (b->ninst == b->capinst) {
    uint32_t nc = b->capinst ? b->capinst * 2u : 16u;
    IRInst *ni = realloc(b->insts, (size_t)nc * sizeof(IRInst));
    if (!ni) {
      return false;
    }
    b->insts = ni;
    b->capinst = nc;
  }
  b->insts[b->ninst++] = in;
  return true;
}

static bool ir_add_pred(IRBlock *b, int32_t pred) {
  for (uint32_t i = 0; i < b->npreds; i++) {
    if (b->preds[i] == pred) {
      return true;
    }
  }
  if (b->npreds == b->cappreds) {
    uint32_t nc = b->cappreds ? b->cappreds * 2u : 4u;
    int32_t *np = realloc(b->preds, (size_t)nc * sizeof(int32_t));
    if (!np) {
      return false;
    }
    b->preds = np;
    b->cappreds = nc;
  }
  b->preds[b->npreds++] = pred;
  return true;
}

static bool ir_parse_info(const uint8_t *c, const TjFunc *fn, IRInst *in) {
  uint8_t op = c[0];
  in->op = op;
  in->dst_reg = 0xFF;
  in->nsrc = 0;
  in->barrier = false;
  in->terminator = false;
  in->def_ssa = UINT32_MAX;
  for (int i = 0; i < 3; i++) {
    in->src_reg[i] = 0;
    in->src_ssa[i] = UINT32_MAX;
  }
  switch ((TjOp)op) {
    case OP_CONST:
    case OP_KEY:
      in->dst_reg = c[1];
      break;
    case OP_MOV:
    case OP_NEG:
    case OP_NOT:
      in->dst_reg = c[1];
      in->src_reg[0] = c[2];
      in->nsrc = 1;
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
      in->dst_reg = c[1];
      in->src_reg[0] = c[2];
      in->src_reg[1] = c[3];
      in->nsrc = 2;
      break;
    case OP_JMP:
      in->terminator = true;
      break;
    case OP_JZ:
    case OP_JNZ:
      in->src_reg[0] = c[1];
      in->nsrc = 1;
      in->terminator = true;
      break;
    case OP_CALL:
      in->dst_reg = c[1];
      in->barrier = true;
      break;
    case OP_RET:
      in->src_reg[0] = c[1];
      in->nsrc = 1;
      in->terminator = true;
      break;
    case OP_RETNIL:
      in->terminator = true;
      break;
    case OP_ARRAY:
    case OP_OBJ:
      in->dst_reg = c[1];
      in->barrier = true;
      break;
    case OP_GETIDX:
      in->dst_reg = c[1];
      in->src_reg[0] = c[2];
      in->src_reg[1] = c[3];
      in->nsrc = 2;
      break;
    case OP_SETIDX:
      in->src_reg[0] = c[1];
      in->src_reg[1] = c[2];
      in->src_reg[2] = c[3];
      in->nsrc = 3;
      break;
    case OP_GETPROP:
      in->dst_reg = c[1];
      in->src_reg[0] = c[2];
      in->nsrc = 1;
      break;
    case OP_SETPROP:
      in->src_reg[0] = c[1];
      in->src_reg[1] = c[2];
      in->nsrc = 2;
      break;
    case OP_ASM:
      in->dst_reg = c[1];
      in->barrier = true;
      break;
    case OP_CLOSURE:
      in->dst_reg = c[1];
      in->barrier = true;
      break;
    case OP_GETCAP:
      in->dst_reg = c[1];
      in->barrier = true;
      break;
    case OP_SETCAP:
      in->barrier = true;
      break;
    case OP_CALLV:
      in->dst_reg = c[1];
      in->barrier = true;
      break;
    case OP_CALLVA:
      in->dst_reg = c[1];
      in->barrier = true;
      break;
    case OP_GETGLOBAL:
      in->dst_reg = c[1];
      in->barrier = true;
      break;
    case OP_SETGLOBAL:
      in->barrier = true;
      break;
    default:
      return false;
  }
  if (in->dst_reg != 0xFF && in->dst_reg >= fn->nregs) {
    return false;
  }
  for (uint8_t i = 0; i < in->nsrc; i++) {
    if (in->src_reg[i] >= fn->nregs) {
      return false;
    }
  }
  return true;
}

static bool ir_bc_target(const uint8_t *c, uint32_t pc, int32_t *target) {
  uint8_t op = c[0];
  int len = ir_op_len(op);
  if (len <= 0) {
    return false;
  }
  if (op == OP_JMP) {
    *target = (int32_t)((int64_t)pc + len + ir_i16(c + 1));
    return true;
  }
  if (op == OP_JZ || op == OP_JNZ) {
    *target = (int32_t)((int64_t)pc + len + ir_i16(c + 2));
    return true;
  }
  return false;
}

static void ir_postorder(IRCtx *c, uint32_t b, uint8_t *vis, uint32_t *order,
                         uint32_t *n) {
  if (vis[b]) {
    return;
  }
  vis[b] = 1;
  IRBlock *blk = &c->blocks[b];
  for (uint8_t i = 0; i < blk->nsucc; i++) {
    if (blk->succ[i] >= 0) {
      ir_postorder(c, (uint32_t)blk->succ[i], vis, order, n);
    }
  }
  order[(*n)++] = b;
}

static inline bool ir_bit(const uint64_t *set, uint32_t i) {
  return (set[i / 64u] >> (i % 64u)) & 1u;
}

static inline void ir_setbit(uint64_t *set, uint32_t i) {
  set[i / 64u] |= (uint64_t)1u << (i % 64u);
}

static inline void ir_clearbit(uint64_t *set, uint32_t i) {
  set[i / 64u] &= ~((uint64_t)1u << (i % 64u));
}

static void ir_rename_block(IRCtx *c, uint32_t bi) {
  if (!c->ok) {
    return;
  }
  IRBlock *blk = &c->blocks[bi];
  uint32_t marker = c->undo_n;
  for (uint32_t i = 0; i < blk->nphi; i++) {
    IRPhi *ph = &blk->phis[i];
    uint32_t old = c->current[ph->var];
    if (c->undo_n == c->capundo) {
      uint32_t nc = c->capundo ? c->capundo * 2u : 64u;
      uint32_t *nv =
          realloc(c->undo_var, (size_t)nc * sizeof(uint32_t));
      if (!nv) {
        c->ok = false;
        return;
      }
      c->undo_var = nv;
      uint32_t *no =
          realloc(c->undo_old, (size_t)nc * sizeof(uint32_t));
      if (!no) {
        c->ok = false;
        return;
      }
      c->undo_old = no;
      c->capundo = nc;
    }
    c->undo_var[c->undo_n] = ph->var;
    c->undo_old[c->undo_n] = old;
    c->undo_n++;
    uint32_t nv = ir_new_ssa(c, ph->var, (int32_t)bi, -1);
    if (!c->ok) {
      return;
    }
    ph->ssa = nv;
    c->current[ph->var] = nv;
  }
  for (uint32_t j = 0; j < blk->ninst; j++) {
    IRInst *in = &blk->insts[j];
    if (!in->barrier) {
      for (uint8_t k = 0; k < in->nsrc; k++) {
        in->src_ssa[k] = c->current[in->src_reg[k]];
      }
    } else {
      in->nsrc = 0;
    }
    if (in->dst_reg != 0xFF) {
      uint32_t old = c->current[in->dst_reg];
      if (c->undo_n == c->capundo) {
        uint32_t nc = c->capundo ? c->capundo * 2u : 64u;
        uint32_t *nv =
            realloc(c->undo_var, (size_t)nc * sizeof(uint32_t));
        if (!nv) {
          c->ok = false;
          return;
        }
        c->undo_var = nv;
        uint32_t *no =
            realloc(c->undo_old, (size_t)nc * sizeof(uint32_t));
        if (!no) {
          c->ok = false;
          return;
        }
        c->undo_old = no;
        c->capundo = nc;
      }
      c->undo_var[c->undo_n] = in->dst_reg;
      c->undo_old[c->undo_n] = old;
      c->undo_n++;
      uint32_t nv = ir_new_ssa(c, in->dst_reg, (int32_t)bi, (int32_t)j);
      if (!c->ok) {
        return;
      }
      in->def_ssa = nv;
      c->current[in->dst_reg] = nv;
    }
  }
  /* Fill phi operands for successors using this block's exit values. */
  for (uint8_t si = 0; si < blk->nsucc; si++) {
    int32_t sb = blk->succ[si];
    if (sb < 0) {
      continue;
    }
    IRBlock *succ = &c->blocks[sb];
    for (uint32_t pi = 0; pi < succ->npreds; pi++) {
      if (succ->preds[pi] == (int32_t)bi) {
        for (uint32_t p = 0; p < succ->nphi; p++) {
          if (succ->phis[p].incoming) {
            succ->phis[p].incoming[pi] = c->current[succ->phis[p].var];
          }
        }
        break;
      }
    }
  }
  for (int32_t child = c->dt_head[bi]; child >= 0;
       child = c->dt_next[child]) {
    ir_rename_block(c, (uint32_t)child);
    if (!c->ok) {
      return;
    }
  }
  while (c->undo_n > marker) {
    c->undo_n--;
    c->current[c->undo_var[c->undo_n]] = c->undo_old[c->undo_n];
  }
}

static void ir_ctx_free(IRCtx *c) {
  if (c->blocks) {
    for (uint32_t i = 0; i < c->nblocks; i++) {
      free(c->blocks[i].preds);
      free(c->blocks[i].insts);
      for (uint32_t j = 0; j < c->blocks[i].nphi; j++) {
        free(c->blocks[i].phis[j].incoming);
      }
      free(c->blocks[i].phis);
    }
    free(c->blocks);
  }
  free(c->idom);
  free(c->dt_head);
  free(c->dt_next);
  free(c->df);
  free(c->ssa_home);
  free(c->ssa_def_blk);
  free(c->ssa_def_inst);
  free(c->current);
  free(c->undo_var);
  free(c->undo_old);
}

typedef struct {
  uint32_t ssa;
  int32_t start, end;
  uint8_t home;
  uint8_t reg;
  bool crosses_call;
} IRInterval;

static int ir_interval_cmp(const void *pa, const void *pb) {
  const IRInterval *a = (const IRInterval *)pa;
  const IRInterval *b = (const IRInterval *)pb;
  if (a->start != b->start) {
    return a->start < b->start ? -1 : 1;
  }
  if (a->end != b->end) {
    return a->end < b->end ? -1 : 1;
  }
  if (a->ssa != b->ssa) {
    return a->ssa < b->ssa ? -1 : 1;
  }
  return 0;
}

static int ir_event_cmp(const void *pa, const void *pb) {
  const IREvent *a = (const IREvent *)pa;
  const IREvent *b = (const IREvent *)pb;
  if (a->pc != b->pc) {
    return a->pc < b->pc ? -1 : 1;
  }
  if (a->phase != b->phase) {
    return a->phase < b->phase ? -1 : 1;
  }
  if (a->kind != b->kind) {
    return a->kind < b->kind ? -1 : 1;
  }
  if (a->slot != b->slot) {
    return a->slot < b->slot ? -1 : 1;
  }
  return 0;
}

static bool ir_plan_add_event(IRPlan *p, uint32_t pc, uint8_t kind,
                              uint8_t phase, uint8_t reg, uint8_t slot) {
  if (p->nevents == p->cap_events) {
    uint32_t nc = p->cap_events ? p->cap_events * 2u : 64u;
    IREvent *ne = realloc(p->events, (size_t)nc * sizeof(IREvent));
    if (!ne) {
      return false;
    }
    p->events = ne;
    p->cap_events = nc;
  }
  IREvent *e = &p->events[p->nevents++];
  e->pc = pc;
  e->kind = kind;
  e->phase = phase;
  e->reg = reg;
  e->slot = slot;
  return true;
}

static bool ir_pc_excluded(uint32_t pc, const IRExcludeRange *ex,
                           uint32_t nex) {
  for (uint32_t i = 0; i < nex; i++) {
    if (pc >= ex[i].header && pc < ex[i].end_pc) {
      return true;
    }
  }
  return false;
}

static void ir_dump(const IRCtx *c, uint32_t fid, FILE *out) {
  fprintf(out,
          "== SSA IR fn#%u: %u blocks, %u SSA values ==\n", fid,
          c->nblocks, c->nssa);
  for (uint32_t bi = 0; bi < c->nblocks; bi++) {
    const IRBlock *b = &c->blocks[bi];
    fprintf(out, "  bb%u [%u..%u) succ=", bi, b->start, b->end);
    for (uint8_t s = 0; s < b->nsucc; s++) {
      fprintf(out, "%s%d", s ? "," : "", b->succ[s]);
    }
    fputc('\n', out);
    for (uint32_t p = 0; p < b->nphi; p++) {
      fprintf(out, "    v%u = phi r%u (", b->phis[p].ssa,
              b->phis[p].var);
      for (uint32_t k = 0; k < b->npreds; k++) {
        fprintf(out, "%sv%u", k ? ", " : "",
                b->phis[p].incoming ? b->phis[p].incoming[k] : 0);
      }
      fputs(")\n", out);
    }
    for (uint32_t j = 0; j < b->ninst; j++) {
      const IRInst *in = &b->insts[j];
      fprintf(out, "    pc=%u op=%u", in->pc, (unsigned)in->op);
      if (in->dst_reg != 0xFF) {
        fprintf(out, " r%u->v%u", in->dst_reg, in->def_ssa);
      }
      if (in->nsrc) {
        fputs(" (", out);
        for (uint8_t k = 0; k < in->nsrc; k++) {
          fprintf(out, "%sv%u", k ? "," : "", in->src_ssa[k]);
        }
        fputc(')', out);
      }
      if (in->barrier) {
        fputs(" [barrier]", out);
      }
      fputc('\n', out);
    }
  }
}

bool ir_build_plan(const uint8_t *bc, uint32_t bc_len, const TjFunc *fn,
                   const uint8_t *fb, const IRExcludeRange *exclude,
                   uint32_t nexclude, uint32_t fid, bool dump_ir,
                   FILE *dump_out, IRPlan *out) {
  (void)fb;
  memset(out, 0, sizeof(*out));
  out->bc_len = bc_len;
  if (bc_len == 0 || fn->nregs == 0) {
    out->ok = true;
    return true;
  }

  IRCtx c;
  memset(&c, 0, sizeof(c));
  c.bc = bc;
  c.bc_len = bc_len;
  c.fn = fn;
  c.ok = true;

  uint8_t *leader = calloc((size_t)bc_len + 1u, 1u);
  if (!leader) {
    return false;
  }
  leader[0] = 1;
  leader[bc_len] = 1;
  uint32_t pc = 0;
  bool ok = true;
  while (pc < bc_len) {
    const uint8_t *cp = bc + pc;
    int len = ir_op_len(cp[0]);
    if (len <= 0 || pc + (uint32_t)len > bc_len) {
      ok = false;
      break;
    }
    bool term = false;
    if (cp[0] == OP_JMP || cp[0] == OP_JZ || cp[0] == OP_JNZ) {
      int32_t target = 0;
      if (!ir_bc_target(cp, pc, &target) || target < 0 ||
          (uint32_t)target > bc_len) {
        ok = false;
        break;
      }
      leader[target] = 1;
      term = true;
    } else if (cp[0] == OP_RET || cp[0] == OP_RETNIL) {
      term = true;
    }
    if (term) {
      leader[pc + (uint32_t)len] = 1;
    }
    pc += (uint32_t)len;
  }
  if (!ok) {
    free(leader);
    return false;
  }

  uint32_t nb = 0;
  for (uint32_t p = 0; p < bc_len;) {
    if (!leader[p]) {
      p++;
      continue;
    }
    nb++;
    uint32_t end = p + 1u;
    while (end < bc_len && !leader[end]) {
      end++;
    }
    p = end;
  }
  c.blocks = calloc(nb ? nb : 1u, sizeof(IRBlock));
  uint32_t *blk_id = malloc(((size_t)bc_len + 1u) * sizeof(uint32_t));
  if (!c.blocks || !blk_id) {
    free(leader);
    free(c.blocks);
    free(blk_id);
    return false;
  }
  for (uint32_t i = 0; i <= bc_len; i++) {
    blk_id[i] = UINT32_MAX;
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
    blk_id[p] = bi;
    c.blocks[bi].start = p;
    c.blocks[bi].end = end;
    for (uint32_t q = p; q < end;) {
      const uint8_t *cp = bc + q;
      int len = ir_op_len(cp[0]);
      if (len <= 0 || q + (uint32_t)len > end) {
        ok = false;
        break;
      }
      IRInst in;
      memset(&in, 0, sizeof(in));
      in.pc = q;
      if (!ir_parse_info(cp, fn, &in) || !ir_add_inst(&c.blocks[bi], in)) {
        ok = false;
        break;
      }
      q += (uint32_t)len;
    }
    if (!ok) {
      break;
    }
    bi++;
    p = end;
  }
  c.nblocks = bi;
  if (ok) {
    for (uint32_t b = 0; b < c.nblocks; b++) {
      IRBlock *blk = &c.blocks[b];
      if (blk->ninst == 0) {
        ok = false;
        break;
      }
      IRInst *last = &blk->insts[blk->ninst - 1u];
      blk->nsucc = 0;
      if (last->op == OP_JMP || last->op == OP_JZ || last->op == OP_JNZ) {
        int32_t target = 0;
        if (!ir_bc_target(bc + last->pc, last->pc, &target) ||
            target < 0 || (uint32_t)target > bc_len ||
            blk_id[target] == UINT32_MAX) {
          ok = false;
          break;
        }
        blk->succ[blk->nsucc++] = (int32_t)blk_id[target];
        if (last->op != OP_JMP && blk->end < bc_len &&
            blk_id[blk->end] != UINT32_MAX) {
          blk->succ[blk->nsucc++] = (int32_t)blk_id[blk->end];
        }
      } else if (last->op != OP_RET && last->op != OP_RETNIL &&
                 blk->end < bc_len) {
        if (blk_id[blk->end] != UINT32_MAX) {
          blk->succ[blk->nsucc++] = (int32_t)blk_id[blk->end];
        }
      }
    }
  }
  free(blk_id);
  if (ok) {
    for (uint32_t b = 0; b < c.nblocks; b++) {
      for (uint8_t s = 0; s < c.blocks[b].nsucc; s++) {
        int32_t sb = c.blocks[b].succ[s];
        if (sb >= 0 && !ir_add_pred(&c.blocks[sb], (int32_t)b)) {
          ok = false;
          break;
        }
      }
      if (!ok) {
        break;
      }
    }
  }
  free(leader);
  if (!ok) {
    ir_ctx_free(&c);
    return false;
  }

  /* Dominators. */
  uint32_t words = (c.nblocks + 63u) / 64u;
  c.words = (int)words;
  uint64_t *dom = calloc((size_t)c.nblocks * words, sizeof(uint64_t));
  uint8_t *vis = calloc(c.nblocks, 1u);
  uint32_t *po = malloc((size_t)c.nblocks * sizeof(uint32_t));
  uint32_t npo = 0;
  if (!dom || !vis || !po) {
    free(dom);
    free(vis);
    free(po);
    ir_ctx_free(&c);
    return false;
  }
  for (uint32_t b = 0; b < c.nblocks; b++) {
    uint64_t *db = dom + (size_t)b * words;
    for (uint32_t w = 0; w < words; w++) {
      db[w] = ~(uint64_t)0;
    }
    for (uint32_t bit = c.nblocks; bit < words * 64u; bit++) {
      ir_clearbit(db, bit);
    }
  }
  for (uint32_t w = 0; w < words; w++) {
    dom[w] = 0;
  }
  ir_setbit(dom, 0);
  ir_postorder(&c, 0, vis, po, &npo);
  uint64_t *newd = calloc(words, sizeof(uint64_t));
  if (!newd) {
    free(dom);
    free(vis);
    free(po);
    ir_ctx_free(&c);
    return false;
  }
  bool changed = true;
  while (changed) {
    changed = false;
    for (uint32_t oi = npo; oi > 0; oi--) {
      uint32_t b = po[oi - 1u];
      if (b == 0) {
        continue;
      }
      IRBlock *blk = &c.blocks[b];
      if (blk->npreds == 0) {
        continue;
      }
      for (uint32_t w = 0; w < words; w++) {
        newd[w] = ~(uint64_t)0;
      }
      for (uint32_t bit = c.nblocks; bit < words * 64u; bit++) {
        ir_clearbit(newd, bit);
      }
      for (uint32_t pi = 0; pi < blk->npreds; pi++) {
        int32_t pb = blk->preds[pi];
        if (pb < 0) {
          continue;
        }
        const uint64_t *dp = dom + (size_t)pb * words;
        for (uint32_t w = 0; w < words; w++) {
          newd[w] &= dp[w];
        }
      }
      ir_setbit(newd, b);
      uint64_t *db = dom + (size_t)b * words;
      bool diff = false;
      for (uint32_t w = 0; w < words; w++) {
        if (db[w] != newd[w]) {
          diff = true;
        }
      }
      if (diff) {
        memcpy(db, newd, (size_t)words * sizeof(uint64_t));
        changed = true;
      }
    }
  }
  free(newd);
  free(po);

  c.idom = malloc((size_t)c.nblocks * sizeof(int32_t));
  if (!c.idom) {
    free(vis);
    free(dom);
    ir_ctx_free(&c);
    return false;
  }
  c.idom[0] = -1;
  for (uint32_t b = 1; b < c.nblocks; b++) {
    if (!vis[b]) {
      c.idom[b] = -1;
      continue;
    }
    const uint64_t *db = dom + (size_t)b * words;
    int32_t best = -1;
    uint32_t best_count = 0;
    for (uint32_t d = 0; d < c.nblocks; d++) {
      if (d == b || !ir_bit(db, d)) {
        continue;
      }
      const uint64_t *dd = dom + (size_t)d * words;
      uint32_t cnt = 0;
      for (uint32_t w = 0; w < words; w++) {
        cnt += (uint32_t)__builtin_popcountll(dd[w]);
      }
      if (best < 0 || cnt > best_count) {
        best = (int32_t)d;
        best_count = cnt;
      }
    }
    c.idom[b] = best;
  }
  c.dt_head = malloc((size_t)c.nblocks * sizeof(int32_t));
  c.dt_next = malloc((size_t)c.nblocks * sizeof(int32_t));
  if (!c.dt_head || !c.dt_next) {
    free(vis);
    free(dom);
    ir_ctx_free(&c);
    return false;
  }
  for (uint32_t b = 0; b < c.nblocks; b++) {
    c.dt_head[b] = -1;
    c.dt_next[b] = -1;
  }
  for (uint32_t b = 1; b < c.nblocks; b++) {
    int32_t p = c.idom[b];
    if (p >= 0) {
      c.dt_next[b] = c.dt_head[p];
      c.dt_head[p] = (int32_t)b;
    }
  }

  /* Dominance frontier. */
  c.df = calloc((size_t)c.nblocks * words, sizeof(uint64_t));
  if (!c.df) {
    free(vis);
    free(dom);
    ir_ctx_free(&c);
    return false;
  }
  for (uint32_t b = 1; b < c.nblocks; b++) {
    if (!vis[b]) {
      continue;
    }
    IRBlock *blk = &c.blocks[b];
    if (blk->npreds < 2) {
      continue;
    }
    for (uint32_t pi = 0; pi < blk->npreds; pi++) {
      int32_t runner = blk->preds[pi];
      if (runner < 0 || !vis[runner]) {
        continue;
      }
      uint32_t guard = 0;
      while (runner >= 0 && runner != c.idom[b] &&
             guard++ <= c.nblocks) {
        ir_setbit(c.df + (size_t)runner * words, b);
        runner = c.idom[runner];
      }
    }
  }
  free(vis);
  free(dom);

  /* Phi insertion (defs-only; pruned later by allocator ignore). */
  if (fn->nregs > 0) {
    uint8_t *hasdef =
        calloc((size_t)fn->nregs * c.nblocks, 1u);
    uint64_t *phib = calloc((size_t)c.nblocks * 4u, sizeof(uint64_t));
    if (!hasdef || !phib) {
      free(hasdef);
      free(phib);
      ir_ctx_free(&c);
      return false;
    }
    for (uint32_t b = 0; b < c.nblocks; b++) {
      for (uint32_t j = 0; j < c.blocks[b].ninst; j++) {
        uint8_t d = c.blocks[b].insts[j].dst_reg;
        if (d != 0xFF) {
          hasdef[(size_t)d * c.nblocks + b] = 1;
        }
      }
    }
    for (uint32_t v = 0; v < fn->nregs; v++) {
      for (uint32_t b = 0; b < c.nblocks; b++) {
        if (!hasdef[(size_t)v * c.nblocks + b]) {
          continue;
        }
        const uint64_t *dfb = c.df + (size_t)b * words;
        for (uint32_t w = 0; w < words; w++) {
          uint64_t bits = dfb[w];
          while (bits) {
            uint32_t bit = (uint32_t)__builtin_ctzll(bits);
            bits &= bits - 1u;
            uint32_t y = w * 64u + bit;
            if (y < c.nblocks) {
              phib[(size_t)y * 4u + v / 64u] |=
                  (uint64_t)1u << (v % 64u);
            }
          }
        }
      }
    }
    for (uint32_t y = 0; y < c.nblocks; y++) {
      IRBlock *blk = &c.blocks[y];
      for (uint32_t v = 0; v < fn->nregs; v++) {
        if (!((phib[(size_t)y * 4u + v / 64u] >> (v % 64u)) & 1u)) {
          continue;
        }
        if (blk->nphi == blk->capphi) {
          uint32_t nc = blk->capphi ? blk->capphi * 2u : 4u;
          IRPhi *np = realloc(blk->phis, (size_t)nc * sizeof(IRPhi));
          if (!np) {
            ok = false;
            break;
          }
          blk->phis = np;
          blk->capphi = nc;
        }
        IRPhi *ph = &blk->phis[blk->nphi];
        ph->var = (uint8_t)v;
        ph->ssa = 0;
        uint32_t np = blk->npreds ? blk->npreds : 1u;
        ph->incoming = calloc(np, sizeof(uint32_t));
        if (!ph->incoming) {
          ok = false;
          break;
        }
        blk->nphi++;
      }
      if (!ok) {
        break;
      }
    }
    free(hasdef);
    free(phib);
  }
  if (!ok) {
    ir_ctx_free(&c);
    return false;
  }

  /* Rename into SSA. */
  c.current = malloc((size_t)fn->nregs * sizeof(uint32_t));
  if (!c.current) {
    ir_ctx_free(&c);
    return false;
  }
  for (uint32_t v = 0; v < fn->nregs; v++) {
    uint32_t id = ir_new_ssa(&c, (uint8_t)v, -1, -1);
    if (!c.ok) {
      ir_ctx_free(&c);
      return false;
    }
    c.current[v] = id;
  }
  ir_rename_block(&c, 0);
  if (!c.ok) {
    ir_ctx_free(&c);
    return false;
  }

  out->nblocks = c.nblocks;
  out->nvalues = c.nssa;
  for (uint32_t b = 0; b < c.nblocks; b++) {
    out->ninsts += c.blocks[b].ninst;
    out->nphis += c.blocks[b].nphi;
  }
  if (dump_ir && dump_out) {
    ir_dump(&c, fid, dump_out);
  }

  /* Block-local interval construction + linear-scan allocation. */
  int32_t *first = malloc((size_t)c.nssa * sizeof(int32_t));
  int32_t *last = malloc((size_t)c.nssa * sizeof(int32_t));
  uint8_t *mark = calloc(c.nssa, 1u);
  uint32_t *touched = malloc((size_t)c.nssa * sizeof(uint32_t));
  IRInterval *ivs =
      malloc((size_t)c.nssa * sizeof(IRInterval));
  if (!first || !last || !mark || !touched || !ivs) {
    free(first);
    free(last);
    free(mark);
    free(touched);
    free(ivs);
    ir_ctx_free(&c);
    free(out->events);
    memset(out, 0, sizeof(*out));
    return false;
  }
  uint32_t maxregs = 0;
  for (uint32_t b = 0; b < c.nblocks && ok; b++) {
    IRBlock *blk = &c.blocks[b];
    memset(first, 0xFF, (size_t)c.nssa * sizeof(int32_t));
    memset(last, 0xFF, (size_t)c.nssa * sizeof(int32_t));
    memset(mark, 0, c.nssa);
    uint32_t ntouched = 0;
    for (uint32_t j = 0; j < blk->ninst; j++) {
      IRInst *in = &blk->insts[j];
      for (uint8_t k = 0; k < in->nsrc; k++) {
        uint32_t s = in->src_ssa[k];
        if (s >= c.nssa) {
          continue;
        }
        if (first[s] < 0) {
          first[s] = (int32_t)j;
        }
        last[s] = (int32_t)j;
        if (!mark[s]) {
          mark[s] = 1;
          touched[ntouched++] = s;
        }
      }
      if (in->def_ssa != UINT32_MAX && in->def_ssa < c.nssa) {
        uint32_t s = in->def_ssa;
        if (!mark[s]) {
          mark[s] = 1;
          touched[ntouched++] = s;
        }
      }
    }
    uint32_t niv = 0;
    for (uint32_t ti = 0; ti < ntouched; ti++) {
      uint32_t s = touched[ti];
      int32_t defj =
          (c.ssa_def_blk[s] == (int32_t)b) ? c.ssa_def_inst[s] : -1;
      int32_t has_use = last[s];
      int32_t start = defj >= 0 ? defj : first[s];
      int32_t end = has_use >= 0 ? has_use : start;
      if (start < 0 || end <= start) {
        continue;
      }
      bool bad = false;
      bool crosses_call = false;
      uint32_t uses = 0;
      for (int32_t k = start; k <= end; k++) {
        const IRInst *ik = &blk->insts[k];
        for (uint8_t sk = 0; sk < ik->nsrc; sk++) {
          if (ik->src_ssa[sk] == s) {
            uses++;
          }
        }
        if (ir_pc_excluded(ik->pc, exclude, nexclude)) {
          bad = true;
          break;
        }
        if (ik->barrier) {
          if (ik->op == OP_CALL) {
            crosses_call = true;
          } else {
            bad = true;
            break;
          }
        }
      }
      if (bad) {
        continue;
      }
      if (crosses_call && uses < 8u) {
        continue;
      }
      uint32_t home = c.ssa_home[s];
      if (home >= fn->nregs) {
        continue;
      }
      IRInterval *iv = &ivs[niv++];
      iv->ssa = s;
      iv->start = start;
      iv->end = end;
      iv->home = (uint8_t)home;
      iv->reg = 0;
      iv->crosses_call = crosses_call;
    }
    if (niv > 1) {
      qsort(ivs, niv, sizeof(IRInterval), ir_interval_cmp);
    }
    for (uint32_t i = 0; i < niv; i++) {
      IRInterval *iv = &ivs[i];
      uint32_t used = 0;
      for (uint32_t k = 0; k < i; k++) {
        IRInterval *o = &ivs[k];
        if (!o->reg) {
          continue;
        }
        if (!(o->end < iv->start || o->start > iv->end)) {
          used |= 1u << (o->reg - 9u);
        }
      }
      if (iv->crosses_call) {
        for (int r = 25; r <= 28; r++) {
          if (!(used & (1u << (r - 9)))) {
            iv->reg = (uint8_t)r;
            break;
          }
        }
      } else {
        for (int r = 9; r <= 15; r++) {
          if (!(used & (1u << (r - 9)))) {
            iv->reg = (uint8_t)r;
            break;
          }
        }
        if (!iv->reg) {
          for (int r = 25; r <= 28; r++) {
            if (!(used & (1u << (r - 9)))) {
              iv->reg = (uint8_t)r;
              break;
            }
          }
        }
      }
      if (iv->reg) {
        out->nallocated++;
        if (iv->reg >= 25) {
          out->callee_saved_mask |=
              (uint8_t)(1u << (uint32_t)(iv->reg - 22));
        }
        uint32_t mask = 0;
        for (uint32_t k = 0; k <= i; k++) {
          if (ivs[k].reg) {
            mask |= 1u << (ivs[k].reg - 9u);
          }
        }
        uint32_t pop = (uint32_t)__builtin_popcount((unsigned)mask);
        if (pop > maxregs) {
          maxregs = pop;
        }
      }
    }
    for (uint32_t i = 0; i < niv && ok; i++) {
      IRInterval *iv = &ivs[i];
      if (!iv->reg) {
        continue;
      }
      IRInst *si = &blk->insts[iv->start];
      IRInst *ei = &blk->insts[iv->end];
      bool def_here =
          (c.ssa_def_blk[iv->ssa] == (int32_t)b) &&
          (c.ssa_def_inst[iv->ssa] == iv->start);
      if (!ir_plan_add_event(out, si->pc,
                             def_here ? IR_EV_DEFREG : IR_EV_LOAD, 0,
                             iv->reg, iv->home)) {
        ok = false;
        break;
      }
      bool overwrites = (ei->dst_reg == iv->home);
      bool is_ret = (ei->op == OP_RET || ei->op == OP_RETNIL);
      if (!overwrites && !is_ret && !ei->barrier &&
          !ir_pc_excluded(ei->pc, exclude, nexclude)) {
        if (!ir_plan_add_event(out, ei->pc, IR_EV_STORE, 1, iv->reg,
                               iv->home)) {
          ok = false;
          break;
        }
      }
    }
  }
  free(first);
  free(last);
  free(mark);
  free(touched);
  free(ivs);
  if (!ok) {
    ir_ctx_free(&c);
    free(out->events);
    memset(out, 0, sizeof(*out));
    return false;
  }
  if (out->nevents > 1) {
    qsort(out->events, out->nevents, sizeof(IREvent), ir_event_cmp);
  }
  if (dump_ir && dump_out) {
    fprintf(dump_out, "  -- regalloc events fn#%u: %u allocated values, max %u regs --\n",
            fid, out->nallocated, maxregs);
    for (uint32_t i = 0; i < out->nevents; i++) {
      const IREvent *ev = &out->events[i];
      fprintf(dump_out, "    ev pc=%u phase=%u kind=%u r%u slot=r%u\n",
              ev->pc, ev->phase, ev->kind, ev->reg, ev->slot);
    }
  }
  out->max_regs = maxregs;
  out->ok = true;
  ir_ctx_free(&c);
  return true;
}

void ir_plan_free(IRPlan *plan) {
  if (!plan) {
    return;
  }
  free(plan->events);
  memset(plan, 0, sizeof(*plan));
}
