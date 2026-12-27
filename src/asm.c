#include "asm.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void aset_err(char *err, size_t cap, const char *fmt, ...) {
  if (!err || cap == 0) {
    return;
  }
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(err, cap, fmt, ap);
  va_end(ap);
}

static bool abuf_push(TjAsmBuffer *b, uint32_t word, char *err, size_t cap) {
  if (b->count == b->cap) {
    uint32_t nc = b->cap ? b->cap * 2u : 16u;
    uint32_t *nw = realloc(b->words, (size_t)nc * sizeof(uint32_t));
    if (!nw) {
      aset_err(err, cap, "out of memory while assembling");
      return false;
    }
    b->words = nw;
    b->cap = nc;
  }
  b->words[b->count++] = word;
  return true;
}

void tj_asm_buffer_free(TjAsmBuffer *b) {
  if (!b) {
    return;
  }
  free(b->words);
  b->words = NULL;
  b->count = 0;
  b->cap = 0;
}

/* ------------------------------------------------------------------------- */
/* ARM64 encoders used by the inline assembler                               */
/* ------------------------------------------------------------------------- */

static uint32_t enc_nop(void) { return 0xD503201Fu; }

static uint32_t enc_movz_x(int rd, uint32_t imm16, int shift) {
  return 0xD2800000u | ((uint32_t)(shift / 16) << 21) |
         ((imm16 & 0xFFFFu) << 5) | (uint32_t)rd;
}

static uint32_t enc_movk_x(int rd, uint32_t imm16, int shift) {
  return 0xF2800000u | ((uint32_t)(shift / 16) << 21) |
         ((imm16 & 0xFFFFu) << 5) | (uint32_t)rd;
}

static uint32_t enc_add_x_reg(int rd, int rn, int rm) {
  return 0x8B000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_sub_x_reg(int rd, int rn, int rm) {
  return 0xCB000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_add_x_imm(int rd, int rn, uint32_t imm12) {
  return 0x91000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_sub_x_imm(int rd, int rn, uint32_t imm12) {
  return 0xD1000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_mul_x(int rd, int rn, int rm) {
  return 0x9B007C00u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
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

static uint32_t enc_and_x(int rd, int rn, int rm) {
  return 0x8A000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_orr_x(int rd, int rn, int rm) {
  return 0xAA000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_eor_x(int rd, int rn, int rm) {
  return 0xCA000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_lslv_x(int rd, int rn, int rm) {
  return 0x9AC02000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_lsrv_x(int rd, int rn, int rm) {
  return 0x9AC02400u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_asrv_x(int rd, int rn, int rm) {
  return 0x9AC02800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) |
         (uint32_t)rd;
}

static uint32_t enc_ubfm_x(int rd, int rn, uint32_t immr, uint32_t imms) {
  return 0xD3400000u | ((immr & 63u) << 16) | ((imms & 63u) << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_sbfm_x(int rd, int rn, uint32_t immr, uint32_t imms) {
  return 0x93400000u | ((immr & 63u) << 16) | ((imms & 63u) << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_cmp_x_reg(int rn, int rm) {
  return 0xEB00001Fu | ((uint32_t)rm << 16) | ((uint32_t)rn << 5);
}

static uint32_t enc_cmp_x_imm(int rn, uint32_t imm12) {
  return 0xF100001Fu | ((imm12 & 0xFFFu) << 10) | ((uint32_t)rn << 5);
}

static uint32_t enc_csel_x(int rd, int rn, int rm, int cond) {
  return 0x9A800000u | ((uint32_t)rm << 16) | ((uint32_t)cond << 12) |
         ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_csinc_x(int rd, int rn, int rm, int cond) {
  return 0x9A800400u | ((uint32_t)rm << 16) | ((uint32_t)cond << 12) |
         ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_clz_x(int rd, int rn) {
  return 0xDAC01000u | ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_rbit_x(int rd, int rn) {
  return 0xDAC00000u | ((uint32_t)rn << 5) | (uint32_t)rd;
}

static uint32_t enc_neg_x(int rd, int rm) {
  return 0xCB0003E0u | ((uint32_t)rm << 16) | (uint32_t)rd;
}

/* ------------------------------------------------------------------------- */
/* Text parser                                                               */
/* ------------------------------------------------------------------------- */

static char *trim(char *s) {
  while (*s && isspace((unsigned char)*s)) {
    s++;
  }
  size_t n = strlen(s);
  while (n > 0 && isspace((unsigned char)s[n - 1])) {
    s[--n] = '\0';
  }
  return s;
}

static bool parse_reg(const char *s, int *out) {
  s = trim((char *)s);
  if (*s != 'x' && *s != 'X') {
    return false;
  }
  s++;
  if (!isdigit((unsigned char)*s)) {
    return false;
  }
  unsigned v = 0;
  while (isdigit((unsigned char)*s)) {
    v = v * 10u + (unsigned)(*s - '0');
    if (v >= TJ_ASM_REGS) {
      return false;
    }
    s++;
  }
  if (*s != '\0') {
    return false;
  }
  *out = (int)v;
  return true;
}

static bool parse_cond(const char *s, int *out) {
  char buf[8];
  s = trim((char *)s);
  size_t n = strlen(s);
  if (n == 0 || n >= sizeof(buf)) {
    return false;
  }
  for (size_t i = 0; i < n; i++) {
    buf[i] = (char)tolower((unsigned char)s[i]);
  }
  buf[n] = '\0';
  static const struct {
    const char *name;
    int cond;
  } conds[] = {
      {"eq", 0},  {"ne", 1},  {"cs", 2},  {"hs", 2},  {"cc", 3},
      {"lo", 3},  {"mi", 4},  {"pl", 5},  {"vs", 6},  {"vc", 7},
      {"hi", 8},  {"ls", 9},  {"ge", 10}, {"lt", 11}, {"gt", 12},
      {"le", 13},
  };
  for (size_t i = 0; i < sizeof(conds) / sizeof(conds[0]); i++) {
    if (strcmp(buf, conds[i].name) == 0) {
      *out = conds[i].cond;
      return true;
    }
  }
  return false;
}

static bool parse_u64(const char *s, bool allow_negative, uint64_t *out) {
  s = trim((char *)s);
  if (*s == '#') {
    s++;
    while (*s && isspace((unsigned char)*s)) s++;
  }
  bool neg = false;
  if (allow_negative && *s == '-') {
    neg = true;
    s++;
    while (*s && isspace((unsigned char)*s)) s++;
  }
  if (*s == '\0') {
    return false;
  }
  int base = 10;
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
    base = 16;
    s += 2;
  }
  if (*s == '\0') {
    return false;
  }
  uint64_t v = 0;
  for (; *s; s++) {
    unsigned d;
    if (*s >= '0' && *s <= '9') {
      d = (unsigned)(*s - '0');
    } else if (base == 16 && *s >= 'a' && *s <= 'f') {
      d = (unsigned)(*s - 'a' + 10);
    } else if (base == 16 && *s >= 'A' && *s <= 'F') {
      d = (unsigned)(*s - 'A' + 10);
    } else {
      return false;
    }
    if (v > (UINT64_MAX - d) / (uint64_t)base) {
      return false;
    }
    v = v * (uint64_t)base + d;
  }
  if (neg) {
    v = (uint64_t)(0 - v);
  }
  *out = v;
  return true;
}

static int invert_cond(int cond) {
  switch (cond) {
    case 0: return 1;
    case 1: return 0;
    case 2: return 3;
    case 3: return 2;
    case 4: return 5;
    case 5: return 4;
    case 6: return 7;
    case 7: return 6;
    case 8: return 9;
    case 9: return 8;
    case 10: return 11;
    case 11: return 10;
    case 12: return 13;
    case 13: return 12;
    default: return 14;
  }
}

static bool emit_mov_imm64(TjAsmBuffer *b, int rd, uint64_t imm,
                           char *err, size_t errcap) {
  bool started = false;
  for (int shift = 0; shift < 64; shift += 16) {
    uint32_t chunk = (uint32_t)((imm >> shift) & 0xFFFFu);
    if (!started) {
      if (chunk != 0 || shift == 48) {
        if (!abuf_push(b, enc_movz_x(rd, chunk, shift), err, errcap)) {
          return false;
        }
        started = true;
      }
    } else if (chunk != 0) {
      if (!abuf_push(b, enc_movk_x(rd, chunk, shift), err, errcap)) {
        return false;
      }
    }
  }
  return true;
}

static bool assemble_line(char *line, uint32_t line_no, TjAsmBuffer *out,
                          char *err, size_t errcap) {
  char *comment = strstr(line, "//");
  if (comment) {
    *comment = '\0';
  }
  line = trim(line);
  if (*line == '\0') {
    return true;
  }
  char *mnem = line;
  while (*line && !isspace((unsigned char)*line)) {
    line++;
  }
  if (*line) {
    *line++ = '\0';
  }
  char m[16];
  size_t ml = strlen(mnem);
  if (ml == 0 || ml >= sizeof(m)) {
    aset_err(err, errcap, "line %u: invalid mnemonic", line_no);
    return false;
  }
  for (size_t i = 0; i < ml; i++) {
    m[i] = (char)tolower((unsigned char)mnem[i]);
  }
  m[ml] = '\0';

  char *ops[4] = {0};
  uint32_t nops = 0;
  char *rest = trim(line);
  if (*rest) {
    char *p = rest;
    for (;;) {
      if (nops >= 4u) {
        aset_err(err, errcap, "line %u: too many operands", line_no);
        return false;
      }
      ops[nops++] = trim(p);
      char *comma = strchr(p, ',');
      if (!comma) {
        break;
      }
      *comma = '\0';
      p = comma + 1;
    }
  }
  for (uint32_t i = 0; i < nops; i++) {
    ops[i] = trim(ops[i]);
  }

  if (strcmp(m, "nop") == 0) {
    if (nops != 0) {
      aset_err(err, errcap, "line %u: nop takes no operands", line_no);
      return false;
    }
    return abuf_push(out, enc_nop(), err, errcap);
  }

  int rd = 0, rn = 0, rm = 0, cond = 0;
  uint64_t imm = 0;
  if (strcmp(m, "mov") == 0) {
    if (nops != 2u || !parse_reg(ops[0], &rd)) {
      aset_err(err, errcap, "line %u: expected mov xd, xm|#imm", line_no);
      return false;
    }
    if (parse_reg(ops[1], &rm)) {
      return abuf_push(out, enc_orr_x(rd, 31, rm), err, errcap);
    }
    if (!parse_u64(ops[1], true, &imm)) {
      aset_err(err, errcap, "line %u: invalid mov immediate", line_no);
      return false;
    }
    return emit_mov_imm64(out, rd, imm, err, errcap);
  }
  if (strcmp(m, "add") == 0 || strcmp(m, "sub") == 0) {
    if (nops != 3u || !parse_reg(ops[0], &rd) ||
        !parse_reg(ops[1], &rn)) {
      aset_err(err, errcap, "line %u: expected add/sub xd, xn, xm|#imm",
               line_no);
      return false;
    }
    bool is_add = m[0] == 'a';
    if (parse_reg(ops[2], &rm)) {
      return abuf_push(out, is_add ? enc_add_x_reg(rd, rn, rm)
                                   : enc_sub_x_reg(rd, rn, rm),
                       err, errcap);
    }
    if (!parse_u64(ops[2], false, &imm) || imm > 4095u) {
      aset_err(err, errcap, "line %u: invalid 12-bit immediate", line_no);
      return false;
    }
    return abuf_push(out, is_add ? enc_add_x_imm(rd, rn, (uint32_t)imm)
                                 : enc_sub_x_imm(rd, rn, (uint32_t)imm),
                     err, errcap);
  }
  if (strcmp(m, "mul") == 0 || strcmp(m, "sdiv") == 0 ||
      strcmp(m, "udiv") == 0 || strcmp(m, "and") == 0 ||
      strcmp(m, "orr") == 0 || strcmp(m, "eor") == 0) {
    if (nops != 3u || !parse_reg(ops[0], &rd) ||
        !parse_reg(ops[1], &rn) || !parse_reg(ops[2], &rm)) {
      aset_err(err, errcap, "line %u: expected %s xd, xn, xm", line_no, m);
      return false;
    }
    uint32_t w = 0;
    if (strcmp(m, "mul") == 0) w = enc_mul_x(rd, rn, rm);
    else if (strcmp(m, "sdiv") == 0) w = enc_sdiv_x(rd, rn, rm);
    else if (strcmp(m, "udiv") == 0) w = enc_udiv_x(rd, rn, rm);
    else if (strcmp(m, "and") == 0) w = enc_and_x(rd, rn, rm);
    else if (strcmp(m, "orr") == 0) w = enc_orr_x(rd, rn, rm);
    else w = enc_eor_x(rd, rn, rm);
    return abuf_push(out, w, err, errcap);
  }
  if (strcmp(m, "lsl") == 0 || strcmp(m, "lsr") == 0 ||
      strcmp(m, "asr") == 0) {
    if (nops != 3u || !parse_reg(ops[0], &rd) ||
        !parse_reg(ops[1], &rn)) {
      aset_err(err, errcap, "line %u: expected %s xd, xn, xm|#shift",
               line_no, m);
      return false;
    }
    bool is_lsl = strcmp(m, "lsl") == 0;
    bool is_lsr = strcmp(m, "lsr") == 0;
    if (parse_reg(ops[2], &rm)) {
      uint32_t w = is_lsl ? enc_lslv_x(rd, rn, rm)
                          : (is_lsr ? enc_lsrv_x(rd, rn, rm)
                                    : enc_asrv_x(rd, rn, rm));
      return abuf_push(out, w, err, errcap);
    }
    if (!parse_u64(ops[2], false, &imm) || imm > 63u) {
      aset_err(err, errcap, "line %u: shift must be 0..63", line_no);
      return false;
    }
    uint32_t sh = (uint32_t)imm;
    uint32_t w;
    if (is_lsl) {
      w = enc_ubfm_x(rd, rn, (64u - sh) & 63u, 63u - sh);
    } else if (is_lsr) {
      w = enc_ubfm_x(rd, rn, sh, 63u);
    } else {
      w = enc_sbfm_x(rd, rn, sh, 63u);
    }
    return abuf_push(out, w, err, errcap);
  }
  if (strcmp(m, "cmp") == 0) {
    if (nops != 2u || !parse_reg(ops[0], &rn)) {
      aset_err(err, errcap, "line %u: expected cmp xn, xm|#imm", line_no);
      return false;
    }
    if (parse_reg(ops[1], &rm)) {
      return abuf_push(out, enc_cmp_x_reg(rn, rm), err, errcap);
    }
    if (!parse_u64(ops[1], false, &imm) || imm > 4095u) {
      aset_err(err, errcap, "line %u: invalid 12-bit immediate", line_no);
      return false;
    }
    return abuf_push(out, enc_cmp_x_imm(rn, (uint32_t)imm), err, errcap);
  }
  if (strcmp(m, "csel") == 0) {
    if (nops != 4u || !parse_reg(ops[0], &rd) ||
        !parse_reg(ops[1], &rn) || !parse_reg(ops[2], &rm) ||
        !parse_cond(ops[3], &cond)) {
      aset_err(err, errcap, "line %u: expected csel xd, xn, xm, cond",
               line_no);
      return false;
    }
    return abuf_push(out, enc_csel_x(rd, rn, rm, cond), err, errcap);
  }
  if (strcmp(m, "cset") == 0) {
    if (nops != 2u || !parse_reg(ops[0], &rd) ||
        !parse_cond(ops[1], &cond)) {
      aset_err(err, errcap, "line %u: expected cset xd, cond", line_no);
      return false;
    }
    return abuf_push(out, enc_csinc_x(rd, 31, 31, invert_cond(cond)),
                     err, errcap);
  }
  if (strcmp(m, "clz") == 0 || strcmp(m, "rbit") == 0 ||
      strcmp(m, "neg") == 0) {
    if (nops != 2u || !parse_reg(ops[0], &rd) ||
        !parse_reg(ops[1], &rm)) {
      aset_err(err, errcap, "line %u: expected %s xd, xm", line_no, m);
      return false;
    }
    uint32_t w = strcmp(m, "clz") == 0
                     ? enc_clz_x(rd, rm)
                     : (strcmp(m, "rbit") == 0 ? enc_rbit_x(rd, rm)
                                               : enc_neg_x(rd, rm));
    return abuf_push(out, w, err, errcap);
  }
  aset_err(err, errcap, "line %u: unsupported instruction '%s'", line_no, m);
  return false;
}

bool tj_asm_assemble(const char *src, uint32_t len, TjAsmBuffer *out,
                     char *err, size_t errcap) {
  out->words = NULL;
  out->count = 0;
  out->cap = 0;
  char line[512];
  uint32_t pos = 0;
  uint32_t line_no = 1;
  while (pos < len) {
    uint32_t start = pos;
    while (pos < len && src[pos] != '\n' && src[pos] != ';') {
      pos++;
    }
    uint32_t n = pos - start;
    if (n >= sizeof(line)) {
      aset_err(err, errcap, "line %u: assembly line is too long", line_no);
      tj_asm_buffer_free(out);
      return false;
    }
    memcpy(line, src + start, n);
    line[n] = '\0';
    if (pos < len && src[pos] == '\n') {
      line_no++;
    }
    if (!assemble_line(line, line_no, out, err, errcap)) {
      tj_asm_buffer_free(out);
      return false;
    }
    if (pos < len) {
      pos++;
    }
  }
  return true;
}

/* ------------------------------------------------------------------------- */
/* ARM64 subset emulator for interpreter mode                                */
/* ------------------------------------------------------------------------- */

static uint64_t asm_get(const uint64_t regs[TJ_ASM_REGS], uint32_t r) {
  return r < TJ_ASM_REGS ? regs[r] : 0;
}

static void asm_set(uint64_t regs[TJ_ASM_REGS], uint32_t r, uint64_t v) {
  if (r < TJ_ASM_REGS) {
    regs[r] = v;
  }
}

static bool cond_holds(int cond, bool n, bool z, bool c, bool v) {
  switch (cond) {
    case 0: return z;
    case 1: return !z;
    case 2: return c;
    case 3: return !c;
    case 4: return n;
    case 5: return !n;
    case 6: return v;
    case 7: return !v;
    case 8: return c && !z;
    case 9: return !c || z;
    case 10: return n == v;
    case 11: return n != v;
    case 12: return !z && n == v;
    case 13: return z || n != v;
    default: return false;
  }
}

static void set_cmp_flags(uint64_t a, uint64_t b, bool *n, bool *z,
                          bool *c, bool *v) {
  uint64_t res = a - b;
  *n = (res >> 63) != 0;
  *z = res == 0;
  *c = a >= b;
  *v = (((a ^ b) & (a ^ res)) >> 63) != 0;
}

static uint64_t reverse_bits64(uint64_t x) {
  uint64_t r = 0;
  for (int i = 0; i < 64; i++) {
    r = (r << 1) | (x & 1u);
    x >>= 1;
  }
  return r;
}

bool tj_asm_exec(const uint32_t *words, uint32_t count,
                 uint64_t regs[TJ_ASM_REGS], char *err, size_t errcap) {
  bool n = false, z = false, c = false, v = false;
  for (uint32_t i = 0; i < count; i++) {
    uint32_t ins = words[i];
    if (ins == enc_nop()) {
      continue;
    }
    if ((ins & 0xFF800000u) == 0xD2800000u ||
        (ins & 0xFF800000u) == 0xF2800000u) {
      bool is_movz = (ins & 0xFF800000u) == 0xD2800000u;
      uint32_t rd = ins & 31u;
      uint32_t imm16 = (ins >> 5) & 0xFFFFu;
      uint32_t shift = ((ins >> 21) & 3u) * 16u;
      uint64_t v64 = (uint64_t)imm16 << shift;
      if (is_movz) {
        asm_set(regs, rd, v64);
      } else {
        uint64_t old = asm_get(regs, rd);
        uint64_t mask = ~((uint64_t)0xFFFFu << shift);
        asm_set(regs, rd, (old & mask) | v64);
      }
      continue;
    }
    uint32_t kind = ins & 0xFFC00000u;
    if (kind == 0x91000000u || kind == 0xD1000000u) {
      uint32_t rd = ins & 31u;
      uint32_t rn = (ins >> 5) & 31u;
      uint32_t imm12 = (ins >> 10) & 0xFFFu;
      uint64_t a = asm_get(regs, rn);
      asm_set(regs, rd, kind == 0x91000000u ? a + imm12 : a - imm12);
      continue;
    }
    if (kind == 0x8B000000u || kind == 0xCB000000u) {
      uint32_t rd = ins & 31u;
      uint32_t rn = (ins >> 5) & 31u;
      uint32_t rm = (ins >> 16) & 31u;
      uint32_t sh = (ins >> 10) & 63u;
      uint64_t a = asm_get(regs, rn);
      uint64_t b = asm_get(regs, rm) << sh;
      asm_set(regs, rd, kind == 0x8B000000u ? a + b : a - b);
      continue;
    }
    if ((ins & 0xFFC0001Fu) == 0xEB00001Fu) {
      uint32_t rn = (ins >> 5) & 31u;
      uint32_t rm = (ins >> 16) & 31u;
      set_cmp_flags(asm_get(regs, rn), asm_get(regs, rm), &n, &z, &c, &v);
      continue;
    }
    if ((ins & 0xFFC0001Fu) == 0xF100001Fu) {
      uint32_t rn = (ins >> 5) & 31u;
      uint32_t imm12 = (ins >> 10) & 0xFFFu;
      set_cmp_flags(asm_get(regs, rn), imm12, &n, &z, &c, &v);
      continue;
    }
    uint32_t mask2 = ins & 0xFFE0FC00u;
    if (mask2 == 0x9B007C00u) {
      uint32_t rd = ins & 31u;
      uint32_t rn = (ins >> 5) & 31u;
      uint32_t rm = (ins >> 16) & 31u;
      asm_set(regs, rd, asm_get(regs, rn) * asm_get(regs, rm));
      continue;
    }
    if (mask2 == 0x9AC00C00u || mask2 == 0x9AC00800u ||
        mask2 == 0x9AC02000u || mask2 == 0x9AC02400u ||
        mask2 == 0x9AC02800u) {
      uint32_t rd = ins & 31u;
      uint32_t rn = (ins >> 5) & 31u;
      uint32_t rm = (ins >> 16) & 31u;
      uint64_t a = asm_get(regs, rn);
      uint64_t b = asm_get(regs, rm);
      uint64_t res;
      if (mask2 == 0x9AC00C00u) {
        if (b == 0) {
          res = 0;
        } else if (a == (uint64_t)INT64_MIN && b == UINT64_MAX) {
          res = a;
        } else {
          res = (uint64_t)((int64_t)a / (int64_t)b);
        }
      } else if (mask2 == 0x9AC00800u) {
        res = b == 0 ? 0 : a / b;
      } else if (mask2 == 0x9AC02000u) {
        res = a << (b & 63u);
      } else if (mask2 == 0x9AC02400u) {
        res = a >> (b & 63u);
      } else {
        res = (uint64_t)((int64_t)a >> (b & 63u));
      }
      asm_set(regs, rd, res);
      continue;
    }
    uint32_t logkind = ins & 0xFFC00000u;
    if (logkind == 0x8A000000u || logkind == 0xAA000000u ||
        logkind == 0xCA000000u) {
      uint32_t rd = ins & 31u;
      uint32_t rn = (ins >> 5) & 31u;
      uint32_t rm = (ins >> 16) & 31u;
      uint32_t sh = (ins >> 10) & 63u;
      uint64_t a = asm_get(regs, rn);
      uint64_t b = asm_get(regs, rm) << sh;
      uint64_t res = logkind == 0x8A000000u ? (a & b)
                     : (logkind == 0xAA000000u ? (a | b) : (a ^ b));
      asm_set(regs, rd, res);
      continue;
    }
    if ((ins & 0xFFC00000u) == 0xD3400000u ||
        (ins & 0xFFC00000u) == 0x93400000u) {
      bool is_sbfm = (ins & 0xFFC00000u) == 0x93400000u;
      uint32_t rd = ins & 31u;
      uint32_t rn = (ins >> 5) & 31u;
      uint32_t imms = (ins >> 10) & 63u;
      uint32_t immr = (ins >> 16) & 63u;
      uint64_t a = asm_get(regs, rn);
      uint64_t res;
      if (is_sbfm) {
        if (imms != 63u) {
          aset_err(err, errcap, "unsupported SBFM at word %u", i);
          return false;
        }
        res = (uint64_t)((int64_t)a >> immr);
      } else if (imms == 63u) {
        res = a >> immr;
      } else {
        uint32_t sh = 63u - imms;
        if (immr != ((64u - sh) & 63u)) {
          aset_err(err, errcap, "unsupported UBFM at word %u", i);
          return false;
        }
        res = a << sh;
      }
      asm_set(regs, rd, res);
      continue;
    }
    if ((ins & 0xFFE00C00u) == 0x9A800000u ||
        (ins & 0xFFE00C00u) == 0x9A800400u) {
      bool is_csinc = (ins & 0xFFE00C00u) == 0x9A800400u;
      uint32_t rd = ins & 31u;
      uint32_t rn = (ins >> 5) & 31u;
      uint32_t rm = (ins >> 16) & 31u;
      uint32_t cond = (ins >> 12) & 15u;
      uint64_t a = asm_get(regs, rn);
      uint64_t b = asm_get(regs, rm);
      asm_set(regs, rd, cond_holds((int)cond, n, z, c, v)
                           ? a
                           : (is_csinc ? b + 1u : b));
      continue;
    }
    if ((ins & 0xFFFFFC00u) == 0xDAC01000u ||
        (ins & 0xFFFFFC00u) == 0xDAC00000u) {
      uint32_t rd = ins & 31u;
      uint32_t rn = (ins >> 5) & 31u;
      uint64_t a = asm_get(regs, rn);
      uint64_t res;
      if ((ins & 0xFFFFFC00u) == 0xDAC01000u) {
        res = a == 0 ? 64u : (uint64_t)__builtin_clzll(a);
      } else {
        res = reverse_bits64(a);
      }
      asm_set(regs, rd, res);
      continue;
    }
    aset_err(err, errcap, "unsupported instruction word 0x%08x at %u",
             ins, i);
    return false;
  }
  return true;
}
