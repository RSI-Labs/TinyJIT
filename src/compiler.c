#include "tj.h"
#include "asm.h"
#include "imports.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

/* ========================================================================= */
/* Small utilities                                                           */
/* ========================================================================= */

typedef struct ArenaChunk {
  struct ArenaChunk *next;
  size_t cap;
  size_t used;
  size_t map_bytes;
  unsigned char data[];
} ArenaChunk;

typedef struct {
  ArenaChunk *head;
} Arena;

static void *xmalloc(size_t n) {
  void *p = malloc(n ? n : 1);
  if (!p) {
    fprintf(stderr, "tinyjit: fatal: out of memory\n");
    exit(2);
  }
  return p;
}

static void *xrealloc(void *p, size_t n) {
  void *q = realloc(p, n ? n : 1);
  if (!q) {
    fprintf(stderr, "tinyjit: fatal: out of memory\n");
    exit(2);
  }
  return q;
}

/*
 * Parser/type-checker AST arenas are large temporary allocations.  Back each
 * arena chunk with anonymous pages and munmap it after compilation instead of
 * leaving 64 KiB malloc slabs resident for the lifetime of the process.
 */
static ArenaChunk *arena_chunk_new(size_t cap) {
  size_t total = sizeof(ArenaChunk) + cap;
  long ps = sysconf(_SC_PAGESIZE);
  size_t page = ps > 0 ? (size_t)ps : 16384u;
  size_t bytes = (total + page - 1u) & ~(page - 1u);
  void *mem = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mem != MAP_FAILED) {
    ArenaChunk *c = (ArenaChunk *)mem;
    c->next = NULL;
    c->cap = cap;
    c->used = 0;
    c->map_bytes = bytes;
    return c;
  }
  ArenaChunk *c = xmalloc(total);
  c->next = NULL;
  c->cap = cap;
  c->used = 0;
  c->map_bytes = 0;
  return c;
}

static void arena_chunk_free(ArenaChunk *c) {
  if (c->map_bytes) {
    munmap(c, c->map_bytes);
  } else {
    free(c);
  }
}

static void *arena_alloc(Arena *a, size_t n, size_t align) {
  if (align < 1) {
    align = 1;
  }
  if (n == 0) {
    n = 1;
  }
  ArenaChunk *c = a->head;
  if (c) {
    size_t off = (c->used + align - 1) & ~(align - 1);
    if (off <= c->cap && n <= c->cap - off) {
      c->used = off + n;
      return c->data + off;
    }
  }
  size_t cap = 65536;
  if (n + align > cap) {
    cap = n + align;
  }
  c = arena_chunk_new(cap);
  c->next = a->head;
  c->used = n;
  a->head = c;
  /* data[] is at an alignment suitable for max_align_t, and offsets keep it. */
  uintptr_t base = (uintptr_t)c->data;
  size_t skew = base & (align - 1);
  if (skew) {
    size_t pad = align - skew;
    if (cap < pad + n) {
      size_t newcap = pad + n + 64;
      ArenaChunk *nc = arena_chunk_new(newcap);
      nc->next = c->next;
      nc->used = pad + n;
      a->head = nc;
      c = nc;
      return c->data + pad;
    }
    c->used = pad + n;
    return c->data + pad;
  }
  return c->data;
}

static void *arena_zalloc(Arena *a, size_t n, size_t align) {
  void *p = arena_alloc(a, n, align);
  memset(p, 0, n);
  return p;
}

static void arena_free(Arena *a) {
  ArenaChunk *c = a->head;
  while (c) {
    ArenaChunk *next = c->next;
    arena_chunk_free(c);
    c = next;
  }
  a->head = NULL;
}

typedef struct {
  unsigned char *data;
  uint32_t len;
  uint32_t cap;
  size_t elem;
} Vec;

static void vec_push(Vec *v, Arena *arena, const void *item) {
  if (v->len == v->cap) {
    uint32_t newcap = v->cap ? v->cap * 2u : 4u;
    unsigned char *nd = arena_alloc(arena, (size_t)newcap * v->elem, 8);
    if (v->len) {
      memcpy(nd, v->data, (size_t)v->len * v->elem);
    }
    v->data = nd;
    v->cap = newcap;
  }
  memcpy(v->data + (size_t)v->len * v->elem, item, v->elem);
  v->len++;
}

static uint16_t rd_u16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int16_t rd_i16(const uint8_t *p) {
  return (int16_t)rd_u16(p);
}

static void wr_u16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)(v >> 8);
}

static bool name_eq(const void *a, uint32_t alen, const void *b,
                    uint32_t blen) {
  return alen == blen && (alen == 0 || memcmp(a, b, alen) == 0);
}

/* ========================================================================= */
/* Lexer / parser                                                            */
/* ========================================================================= */

typedef enum {
  TK_EOF = 0,
  TK_IDENT,
  TK_INT,
  TK_FLOAT,
  TK_STR,
  TK_FN,
  TK_LET,
  TK_ASM,
  TK_IF,
  TK_ELSE,
  TK_WHILE,
  TK_RETURN,
  TK_FOR,
  TK_FOREACH,
  TK_IN,
  TK_BREAK,
  TK_CONTINUE,
  TK_TRY,
  TK_CATCH,
  TK_THROW,
  TK_ASYNC,
  TK_AWAIT,
  TK_COROUTINE,
  TK_YIELD,
  TK_THREAD,
  TK_PTHREAD,
  TK_SPAWN,
  TK_PARALLEL,
  TK_CLASS,
  TK_STRUCT,
  TK_TYPE,
  TK_NEW,
  TK_EXTERN,
  TK_IMPORT,
  TK_MODULE,
  TK_NAMESPACE,
  TK_AS,
  TK_FROM,
  TK_EXPORT,
  TK_REGEX,
  TK_TRUE,
  TK_FALSE,
  TK_NIL,
  TK_LPAREN,
  TK_RPAREN,
  TK_LBRACE,
  TK_RBRACE,
  TK_LBRACKET,
  TK_RBRACKET,
  TK_COMMA,
  TK_SEMI,
  TK_COLON,
  TK_DOT,
  TK_QUESTION,
  TK_ARROW,
  TK_ELLIPSIS,
  TK_PLUS,
  TK_MINUS,
  TK_STAR,
  TK_SLASH,
  TK_PERCENT,
  TK_BANG,
  TK_ASSIGN,
  TK_EQ,
  TK_NE,
  TK_LT,
  TK_LE,
  TK_GT,
  TK_GE,
  TK_AND,
  TK_OR
} TokKind;

typedef struct {
  TokKind kind;
  int line;
  const char *s;
  uint32_t len;
  uint64_t uval;
  double fval;
  TjNumKind num_kind;
  const char *flags;
  uint32_t flags_len;
} Token;

typedef struct {
  const char *src;
  size_t len;
  size_t pos;
  int line;
  Token tok;
  TokKind prev_kind;
  Arena arena;
  char err[256];
  jmp_buf jb;
} Parser;

static void parser_error(Parser *p, int line, const char *fmt, ...)
    __attribute__((noreturn, format(printf, 3, 4)));

static void parser_error(Parser *p, int line, const char *fmt, ...) {
  char msg[192];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  snprintf(p->err, sizeof(p->err), "line %d: %s", line, msg);
  longjmp(p->jb, 1);
}

static int hex_value(int c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

static void skip_space(Parser *p) {
  while (p->pos < p->len) {
    char c = p->src[p->pos];
    if (c == ' ' || c == '\t' || c == '\r') {
      p->pos++;
    } else if (c == '\n') {
      p->pos++;
      p->line++;
    } else if (c == '/' && p->pos + 1 < p->len && p->src[p->pos + 1] == '/') {
      p->pos += 2;
      while (p->pos < p->len && p->src[p->pos] != '\n') {
        p->pos++;
      }
    } else if (c == '/' && p->pos + 1 < p->len && p->src[p->pos + 1] == '*') {
      int start_line = p->line;
      p->pos += 2;
      bool closed = false;
      while (p->pos + 1 < p->len) {
        if (p->src[p->pos] == '*' && p->src[p->pos + 1] == '/') {
          p->pos += 2;
          closed = true;
          break;
        }
        if (p->src[p->pos] == '\n') {
          p->line++;
        }
        p->pos++;
      }
      if (!closed) {
        parser_error(p, start_line, "unterminated block comment");
      }
    } else {
      break;
    }
  }
}

static TokKind keyword_kind(const char *s, uint32_t n, TokKind fallback) {
  if (n == 2 && memcmp(s, "fn", 2) == 0) return TK_FN;
  if (n == 3 && memcmp(s, "let", 3) == 0) return TK_LET;
  if (n == 3 && memcmp(s, "asm", 3) == 0) return TK_ASM;
  if (n == 2 && memcmp(s, "if", 2) == 0) return TK_IF;
  if (n == 4 && memcmp(s, "else", 4) == 0) return TK_ELSE;
  if (n == 5 && memcmp(s, "while", 5) == 0) return TK_WHILE;
  if (n == 6 && memcmp(s, "return", 6) == 0) return TK_RETURN;
  if (n == 3 && memcmp(s, "for", 3) == 0) return TK_FOR;
  if (n == 7 && memcmp(s, "foreach", 7) == 0) return TK_FOREACH;
  if (n == 2 && memcmp(s, "in", 2) == 0) return TK_IN;
  if (n == 5 && memcmp(s, "break", 5) == 0) return TK_BREAK;
  if (n == 8 && memcmp(s, "continue", 8) == 0) return TK_CONTINUE;
  if (n == 3 && memcmp(s, "try", 3) == 0) return TK_TRY;
  if (n == 5 && memcmp(s, "catch", 5) == 0) return TK_CATCH;
  if (n == 5 && memcmp(s, "throw", 5) == 0) return TK_THROW;
  if (n == 5 && memcmp(s, "async", 5) == 0) return TK_ASYNC;
  if (n == 5 && memcmp(s, "await", 5) == 0) return TK_AWAIT;
  if (n == 9 && memcmp(s, "coroutine", 9) == 0) return TK_COROUTINE;
  if (n == 5 && memcmp(s, "yield", 5) == 0) return TK_YIELD;
  if (n == 6 && memcmp(s, "thread", 6) == 0) return TK_THREAD;
  if (n == 7 && memcmp(s, "pthread", 7) == 0) return TK_PTHREAD;
  if (n == 5 && memcmp(s, "spawn", 5) == 0) return TK_SPAWN;
  if (n == 8 && memcmp(s, "parallel", 8) == 0) return TK_PARALLEL;
  if (n == 5 && memcmp(s, "class", 5) == 0) return TK_CLASS;
  if (n == 6 && memcmp(s, "struct", 6) == 0) return TK_STRUCT;
  if (n == 4 && memcmp(s, "type", 4) == 0) return TK_TYPE;
  if (n == 3 && memcmp(s, "new", 3) == 0) return TK_NEW;
  if (n == 6 && memcmp(s, "extern", 6) == 0) return TK_EXTERN;
  if (n == 6 && memcmp(s, "import", 6) == 0) return TK_IMPORT;
  if (n == 6 && memcmp(s, "module", 6) == 0) return TK_MODULE;
  if (n == 9 && memcmp(s, "namespace", 9) == 0) return TK_NAMESPACE;
  if (n == 2 && memcmp(s, "as", 2) == 0) return TK_AS;
  if (n == 4 && memcmp(s, "from", 4) == 0) return TK_FROM;
  if (n == 6 && memcmp(s, "export", 6) == 0) return TK_EXPORT;
  if (n == 4 && memcmp(s, "true", 4) == 0) return TK_TRUE;
  if (n == 5 && memcmp(s, "false", 5) == 0) return TK_FALSE;
  if (n == 3 && memcmp(s, "nil", 3) == 0) return TK_NIL;
  return fallback;
}

static bool parse_num_suffix(const char *s, uint32_t len, TjNumKind *out) {
  static const struct {
    const char *name;
    uint32_t len;
    TjNumKind kind;
  } suffixes[] = {
      {"i8", 2, NUM_I8},   {"i16", 3, NUM_I16}, {"i32", 3, NUM_I32},
      {"i64", 3, NUM_I64}, {"u8", 2, NUM_U8},   {"u16", 3, NUM_U16},
      {"u32", 3, NUM_U32}, {"u64", 3, NUM_U64}, {"f32", 3, NUM_F32},
      {"f64", 3, NUM_F64},
  };
  for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
    if (len == suffixes[i].len &&
        memcmp(s, suffixes[i].name, len) == 0) {
      *out = suffixes[i].kind;
      return true;
    }
  }
  return false;
}

static bool regex_allowed_after(TokKind k) {
  switch (k) {
    case TK_EOF:
    case TK_LPAREN:
    case TK_LBRACKET:
    case TK_LBRACE:
    case TK_COMMA:
    case TK_SEMI:
    case TK_COLON:
    case TK_ASSIGN:
    case TK_EQ:
    case TK_NE:
    case TK_LT:
    case TK_LE:
    case TK_GT:
    case TK_GE:
    case TK_AND:
    case TK_OR:
    case TK_PLUS:
    case TK_MINUS:
    case TK_STAR:
    case TK_SLASH:
    case TK_PERCENT:
    case TK_BANG:
    case TK_QUESTION:
    case TK_ARROW:
    case TK_RETURN:
    case TK_THROW:
    case TK_YIELD:
    case TK_AWAIT:
    case TK_IN:
    case TK_ELSE:
      return true;
    default:
      return false;
  }
}

static void lex_token(Parser *p) {
  skip_space(p);
  Token t;
  memset(&t, 0, sizeof(t));
  t.line = p->line;
  if (p->pos >= p->len) {
    t.kind = TK_EOF;
    p->tok = t;
    return;
  }
  char c = p->src[p->pos];
  if (isalpha((unsigned char)c) || c == '_') {
    size_t start = p->pos++;
    while (p->pos < p->len) {
      char d = p->src[p->pos];
      if (!isalnum((unsigned char)d) && d != '_') {
        break;
      }
      p->pos++;
    }
    t.s = p->src + start;
    t.len = (uint32_t)(p->pos - start);
    t.kind = keyword_kind(t.s, t.len, TK_IDENT);
    p->tok = t;
    return;
  }
  if (isdigit((unsigned char)c)) {
    size_t start = p->pos;
    uint64_t v = 0;
    bool int_overflow = false;
    while (p->pos < p->len && isdigit((unsigned char)p->src[p->pos])) {
      unsigned d = (unsigned)(p->src[p->pos] - '0');
      if (!int_overflow) {
        if (v > (UINT64_MAX - d) / 10u) {
          int_overflow = true;
        } else {
          v = v * 10u + d;
        }
      }
      p->pos++;
    }
    bool is_float = false;
    if (p->pos < p->len && p->src[p->pos] == '.') {
      is_float = true;
      p->pos++;
      while (p->pos < p->len && isdigit((unsigned char)p->src[p->pos])) {
        p->pos++;
      }
    }
    if (p->pos < p->len &&
        (p->src[p->pos] == 'e' || p->src[p->pos] == 'E')) {
      is_float = true;
      p->pos++;
      if (p->pos < p->len &&
          (p->src[p->pos] == '+' || p->src[p->pos] == '-')) {
        p->pos++;
      }
      size_t exp_start = p->pos;
      while (p->pos < p->len && isdigit((unsigned char)p->src[p->pos])) {
        p->pos++;
      }
      if (p->pos == exp_start) {
        parser_error(p, t.line,
                     "malformed exponent in floating-point literal");
      }
    }
    size_t num_end = p->pos;
    TjNumKind kind = NUM_INT29;
    bool has_suffix = false;
    if (p->pos < p->len &&
        (isalpha((unsigned char)p->src[p->pos]) ||
         p->src[p->pos] == '_')) {
      size_t suf_start = p->pos;
      while (p->pos < p->len) {
        char d = p->src[p->pos];
        if (!isalnum((unsigned char)d) && d != '_') {
          break;
        }
        p->pos++;
      }
      uint32_t slen = (uint32_t)(p->pos - suf_start);
      if (!parse_num_suffix(p->src + suf_start, slen, &kind)) {
        parser_error(p, t.line, "invalid numeric suffix '%.*s'", (int)slen,
                     p->src + suf_start);
      }
      has_suffix = true;
      if (kind == NUM_F32 || kind == NUM_F64) {
        is_float = true;
      }
    }
    if (is_float) {
      if (has_suffix && kind != NUM_F32 && kind != NUM_F64) {
        parser_error(p, t.line,
                     "floating-point literal requires an f32 or f64 suffix");
      }
      if (!has_suffix) {
        kind = NUM_F64;
      }
      uint32_t nlen = (uint32_t)(num_end - start);
      char *tmp = arena_alloc(&p->arena, (size_t)nlen + 1u, 1);
      memcpy(tmp, p->src + start, nlen);
      tmp[nlen] = '\0';
      errno = 0;
      char *end = NULL;
      double d;
      if (kind == NUM_F32) {
        float f = strtof(tmp, &end);
        if (!end || *end != '\0' || (errno == ERANGE && isinf(f))) {
          parser_error(p, t.line,
                       "floating-point literal is out of range for f32");
        }
        d = (double)f;
      } else {
        d = strtod(tmp, &end);
        if (!end || *end != '\0' || (errno == ERANGE && isinf(d))) {
          parser_error(p, t.line, "floating-point literal is out of range");
        }
      }
      t.kind = TK_FLOAT;
      t.fval = d;
      t.num_kind = kind;
      t.s = p->src + start;
      t.len = (uint32_t)(p->pos - start);
      p->tok = t;
      return;
    }
    if (int_overflow) {
      parser_error(p, t.line, "integer literal is too large");
    }
    t.s = p->src + start;
    t.len = (uint32_t)(p->pos - start);
    t.uval = v;
    t.num_kind = kind;
    t.kind = TK_INT;
    p->tok = t;
    return;
  }
  if (c == '"') {
    size_t start = p->pos + 1;
    size_t i = start;
    size_t rawlen = 0;
    while (i < p->len) {
      char d = p->src[i];
      if (d == '"') {
        break;
      }
      if (d == '\n') {
        parser_error(p, t.line, "newline in string literal");
      }
      if (d == '\\') {
        if (i + 1 >= p->len) {
          parser_error(p, t.line, "unterminated string escape");
        }
        i += 2;
        rawlen += 2;
      } else {
        i++;
        rawlen++;
      }
    }
    if (i >= p->len) {
      parser_error(p, t.line, "unterminated string literal");
    }
    char *buf = arena_alloc(&p->arena, rawlen + 1, 1);
    size_t out = 0;
    size_t j = start;
    while (j < i) {
      char d = p->src[j++];
      if (d != '\\') {
        buf[out++] = d;
        continue;
      }
      char e = p->src[j++];
      switch (e) {
        case 'n': buf[out++] = '\n'; break;
        case 'r': buf[out++] = '\r'; break;
        case 't': buf[out++] = '\t'; break;
        case '\\': buf[out++] = '\\'; break;
        case '"': buf[out++] = '"'; break;
        case '0': buf[out++] = '\0'; break;
        case 'x': {
          if (j + 1 >= i) {
            parser_error(p, t.line, "\\x escape needs two hex digits");
          }
          int h1 = hex_value((unsigned char)p->src[j]);
          int h2 = hex_value((unsigned char)p->src[j + 1]);
          if (h1 < 0 || h2 < 0) {
            parser_error(p, t.line, "invalid \\x escape");
          }
          buf[out++] = (char)((h1 << 4) | h2);
          j += 2;
          break;
        }
        default:
          parser_error(p, t.line, "unknown string escape \\%c", e);
      }
    }
    p->pos = i + 1;
    t.kind = TK_STR;
    t.s = buf;
    t.len = (uint32_t)out;
    p->tok = t;
    return;
  }
  if (c == '/' && regex_allowed_after(p->prev_kind)) {
    size_t i = p->pos + 1;
    bool in_class = false;
    bool closed = false;
    while (i < p->len) {
      char d = p->src[i];
      if (d == '\n') {
        parser_error(p, t.line, "newline in regex literal");
      }
      if (d == '\\') {
        if (i + 1 >= p->len) {
          parser_error(p, t.line, "unterminated regex escape");
        }
        i += 2;
        continue;
      }
      if (d == '[' && !in_class) {
        in_class = true;
        i++;
        continue;
      }
      if (d == ']' && in_class) {
        in_class = false;
        i++;
        continue;
      }
      if (d == '/' && !in_class) {
        i++;
        closed = true;
        break;
      }
      i++;
    }
    if (!closed) {
      parser_error(p, t.line, "unterminated regex literal");
    }
    char *buf = arena_alloc(&p->arena, (i - (p->pos + 1u)) + 1u, 1);
    size_t out = 0;
    size_t j = p->pos + 1;
    size_t pat_end = i - 1;
    while (j < pat_end) {
      char d = p->src[j++];
      if (d == '\\' && j < pat_end) {
        char e = p->src[j++];
        if (e == '/') {
          buf[out++] = '/';
        } else {
          buf[out++] = '\\';
          buf[out++] = e;
        }
      } else {
        buf[out++] = d;
      }
    }
    size_t flag_start = i;
    while (i < p->len && isalpha((unsigned char)p->src[i])) {
      i++;
    }
    p->pos = i;
    t.kind = TK_REGEX;
    t.s = buf;
    t.len = (uint32_t)out;
    t.flags = p->src + flag_start;
    t.flags_len = (uint32_t)(i - flag_start);
    p->tok = t;
    return;
  }

  char n = p->pos + 1 < p->len ? p->src[p->pos + 1] : '\0';
  p->pos++;
  switch (c) {
    case '(': t.kind = TK_LPAREN; break;
    case ')': t.kind = TK_RPAREN; break;
    case '{': t.kind = TK_LBRACE; break;
    case '}': t.kind = TK_RBRACE; break;
    case '[': t.kind = TK_LBRACKET; break;
    case ']': t.kind = TK_RBRACKET; break;
    case ',': t.kind = TK_COMMA; break;
    case ';': t.kind = TK_SEMI; break;
    case ':': t.kind = TK_COLON; break;
    case '?': t.kind = TK_QUESTION; break;
    case '.':
      if (p->pos + 1 < p->len && p->src[p->pos] == '.' &&
          p->src[p->pos + 1] == '.') {
        p->pos += 2;
        t.kind = TK_ELLIPSIS;
      } else {
        t.kind = TK_DOT;
      }
      break;
    case '+': t.kind = TK_PLUS; break;
    case '-':
      if (n == '>') {
        p->pos++;
        t.kind = TK_ARROW;
      } else {
        t.kind = TK_MINUS;
      }
      break;
    case '*': t.kind = TK_STAR; break;
    case '/': t.kind = TK_SLASH; break;
    case '%': t.kind = TK_PERCENT; break;
    case '!':
      if (n == '=') {
        p->pos++;
        t.kind = TK_NE;
      } else {
        t.kind = TK_BANG;
      }
      break;
    case '=':
      if (n == '=') {
        p->pos++;
        t.kind = TK_EQ;
      } else {
        t.kind = TK_ASSIGN;
      }
      break;
    case '<':
      if (n == '=') {
        p->pos++;
        t.kind = TK_LE;
      } else {
        t.kind = TK_LT;
      }
      break;
    case '>':
      if (n == '=') {
        p->pos++;
        t.kind = TK_GE;
      } else {
        t.kind = TK_GT;
      }
      break;
    case '&':
      if (n == '&') {
        p->pos++;
        t.kind = TK_AND;
      } else {
        parser_error(p, t.line, "unexpected '&' (use '&&')");
      }
      break;
    case '|':
      if (n == '|') {
        p->pos++;
        t.kind = TK_OR;
      } else {
        parser_error(p, t.line, "unexpected '|' (use '||')");
      }
      break;
    default:
      parser_error(p, t.line, "unexpected character '%c'", c);
  }
  p->tok = t;
}

static void advance(Parser *p) {
  p->prev_kind = p->tok.kind;
  lex_token(p);
}

static bool accept_tok(Parser *p, TokKind kind) {
  if (p->tok.kind == kind) {
    advance(p);
    return true;
  }
  return false;
}

static TokKind peek_kind(Parser *p) {
  Parser look = *p;
  advance(&look);
  return look.tok.kind;
}

static bool token_can_be_property_name(TokKind kind) {
  switch (kind) {
    case TK_IDENT:
    case TK_FN:
    case TK_LET:
    case TK_ASM:
    case TK_IF:
    case TK_ELSE:
    case TK_WHILE:
    case TK_RETURN:
    case TK_FOR:
    case TK_FOREACH:
    case TK_IN:
    case TK_BREAK:
    case TK_CONTINUE:
    case TK_TRY:
    case TK_CATCH:
    case TK_THROW:
    case TK_ASYNC:
    case TK_AWAIT:
    case TK_COROUTINE:
    case TK_YIELD:
    case TK_THREAD:
    case TK_PTHREAD:
    case TK_SPAWN:
    case TK_PARALLEL:
    case TK_CLASS:
    case TK_STRUCT:
    case TK_TYPE:
    case TK_NEW:
    case TK_EXTERN:
    case TK_IMPORT:
    case TK_MODULE:
    case TK_NAMESPACE:
    case TK_AS:
    case TK_FROM:
    case TK_EXPORT:
    case TK_TRUE:
    case TK_FALSE:
    case TK_NIL:
      return true;
    default:
      return false;
  }
}

static Token expect_tok(Parser *p, TokKind kind, const char *what) {
  if (p->tok.kind != kind) {
    parser_error(p, p->tok.line, "expected %s", what);
  }
  Token t = p->tok;
  advance(p);
  return t;
}

/* ------------------------------------------------------------------------- */
/* AST                                                                        */
/* ------------------------------------------------------------------------- */

typedef struct {
  const char *s;
  uint32_t len;
} Name;

typedef enum { TY_NAMED, TY_ARRAY, TY_NULLABLE } TypeKind;
typedef struct TypeNode TypeNode;
struct TypeNode {
  TypeKind kind;
  int line;
  Name name;
  TypeNode *elem;
  TypeNode **params;
  uint32_t nparams;
};

typedef struct Expr Expr;
typedef struct Stmt Stmt;
typedef struct FnAst FnAst;
typedef struct Pattern Pattern;
struct ModuleAst;
struct ClassDecl;
struct TypeDecl;

typedef enum {
  EX_INT,
  EX_FLOAT,
  EX_BOOL,
  EX_NIL,
  EX_STR,
  EX_IDENT,
  EX_UNARY,
  EX_BINARY,
  EX_CALL,
  EX_CALLV,
  EX_INDEX,
  EX_PROP,
  EX_ARRAY,
  EX_OBJECT,
  EX_ASSIGN,
  EX_ASM,
  EX_LAMBDA,
  EX_SPREAD,
  EX_REGEX,
  EX_AWAIT,
  EX_YIELD,
  EX_SPAWN
} ExprKind;

typedef enum { UOP_NEG, UOP_NOT } UOp;

typedef enum {
  BOP_ADD,
  BOP_SUB,
  BOP_MUL,
  BOP_DIV,
  BOP_MOD,
  BOP_EQ,
  BOP_NE,
  BOP_LT,
  BOP_LE,
  BOP_GT,
  BOP_GE,
  BOP_AND,
  BOP_OR
} BOp;

#define EX_F_PTHREAD_SPAWN 1u

struct Expr {
  uint32_t line;
  uint16_t aux; /* EX_CALL argc, EX_OBJECT count, EX_ASM argc */
  uint8_t kind;
  uint8_t flags;
  union {
    struct {
      uint64_t uval;
      TjNumKind kind;
    } inum;
    struct {
      double fval;
      TjNumKind kind;
    } fnum;
    bool bval;
    struct {
      const char *s;
      uint32_t len;
    } str;
    Name ident;
    struct {
      UOp op;
      Expr *e;
    } unary;
    struct {
      BOp op;
      Expr *l;
      Expr *r;
    } binary;
    struct {
      Name callee;
      Expr **args;
    } call;
    struct {
      Expr *callee;
      Expr **args;
      uint32_t argc;
    } callv;
    struct {
      Expr *base;
      Expr *index;
    } index;
    struct {
      Expr *base;
      Name prop;
    } prop;
    struct {
      Expr **items;
      uint32_t count;
    } array;
    struct {
      Name *keys;
      Expr **vals;
      Expr **key_exprs;
    } object;
    struct {
      Expr *target;
      Expr *value;
    } assign;
    struct {
      const char *text;
      uint32_t text_len;
      Expr **args;
    } asm_e;
    FnAst *lambda;
    Expr *spread;
    struct {
      const char *pattern;
      const char *flags;
      uint32_t pattern_len;
      uint32_t flags_len;
    } regex_e;
    Expr *await_e;
    Expr *yield_e;
    Expr *spawn_e;
  } as;
};

_Static_assert(sizeof(Expr) == 32u, "Expr must stay compact");

typedef enum {
  ST_EXPR,
  ST_LET,
  ST_LET_PAT,
  ST_IF,
  ST_WHILE,
  ST_FOR,
  ST_FOREACH,
  ST_BREAK,
  ST_CONTINUE,
  ST_TRY,
  ST_THROW,
  ST_RETURN,
  ST_BLOCK,
  ST_MODULE
} StmtKind;

#define ST_F_PARALLEL 1u
#define ST_F_HAS_VAR 1u

struct Stmt {
  uint32_t line;
  uint16_t aux;
  uint8_t kind;
  uint8_t flags;
  union {
    Expr *expr;
    struct {
      Name name;
      Expr *init;
      TypeNode *type;
    } let;
    struct {
      Pattern *pat;
      Expr *init;
      TypeNode *type;
    } letpat;
    struct {
      Expr *cond;
      Stmt *then_s;
      Stmt *else_s;
    } ifs;
    struct {
      Expr *cond;
      Stmt *body;
    } whiles;
    struct {
      Stmt *init;
      Expr *cond;
      Expr *update;
      Stmt *body;
    } fors;
    struct {
      Name var;
      Expr *iterable;
      Stmt *body;
    } foreachs;
    struct {
      Stmt *body;
      Name var;
      Stmt *catch_body;
    } trys;
    struct {
      Expr *value;
    } throws;
    struct {
      Expr *value;
    } ret;
    struct {
      Stmt **stmts;
      uint32_t count;
    } block;
    struct ModuleAst *module;
  } as;
};

_Static_assert(sizeof(Stmt) == 40u, "Stmt must stay compact");

typedef enum { MOD_FN, MOD_STMT, MOD_MODULE, MOD_CLASS, MOD_TYPE } ModItemKind;
typedef struct {
  ModItemKind kind;
  union {
    FnAst *fn;
    Stmt *stmt;
    struct ModuleAst *module;
    struct ClassDecl *klass;
    struct TypeDecl *type_decl;
  } as;
} ModuleItem;

struct ModuleAst {
  Name name;
  ModuleItem *items;
  uint32_t count;
  int line;
};

typedef struct TypeDecl {
  Name name;
  TypeNode *type;
  int line;
} TypeDecl;

typedef struct {
  Name name;
  TypeNode *type;
  Expr *init;
  int line;
} FieldDecl;

typedef struct ClassDecl {
  Name name;
  bool is_struct;
  FieldDecl *fields;
  uint32_t nfields;
  FnAst **methods;
  bool *method_init;
  uint32_t nmethods;
  int line;
} ClassDecl;

struct FnAst {
  Name name;
  Name *params;
  Expr **defaults;
  TypeNode **param_types;
  Pattern **param_patterns;
  TypeNode *ret_type;
  uint32_t nparams;
  bool variadic;
  bool is_async;
  bool is_coroutine;
  bool is_thread;
  bool is_pthread;
  Stmt *body;
  int line;
};

typedef enum { PAT_IDENT, PAT_ARRAY, PAT_OBJECT } PatKind;
struct Pattern {
  PatKind kind;
  int line;
  bool rest;
  Expr *def;
  union {
    Name ident;
    struct {
      Pattern **items;
      uint32_t count;
    } arr;
    struct {
      Name *keys;
      Pattern **vals;
      uint32_t count;
      Pattern *rest;
    } obj;
  } as;
};

typedef struct {
  FnAst **fns;
  uint32_t nfns;
  Stmt **top;
  uint32_t ntop;
  TypeDecl **types;
  uint32_t ntypes;
  ClassDecl **classes;
  uint32_t nclasses;
  Name *modules;
  uint32_t nmodules;
  struct FfiStructAst **ffi_structs;
  uint32_t nffi_structs;
  struct ExternFnAst **extern_fns;
  uint32_t nextern_fns;
} AstProgram;

typedef struct FfiStructAst {
  Name name;
  Name *field_names;
  TypeNode **field_types;
  uint32_t nfields;
  int line;
} FfiStructAst;

typedef struct ExternFnAst {
  Name name;
  Name *params;
  TypeNode **param_types;
  uint32_t nparams;
  TypeNode *ret_type;
  Name lib;
  int line;
} ExternFnAst;

static Name token_name(const Token *t) {
  Name n;
  n.s = t->s;
  n.len = t->len;
  return n;
}

static Expr *new_expr(Parser *p, ExprKind kind, int line) {
  Expr *e = arena_zalloc(&p->arena, sizeof(*e), 8);
  e->kind = (uint8_t)kind;
  e->line = line;
  return e;
}

static inline TypeNode *expr_call_type_arg(const Expr *e) {
  return e->as.call.args ? (TypeNode *)(void *)e->as.call.args[-1] : NULL;
}

static Expr **expr_call_store_args(Parser *p, Vec *args, TypeNode *type_arg,
                                   int line) {
  if (args->len > 65535u) {
    parser_error(p, line, "too many call arguments");
  }
  uint32_t n = args->len;
  Expr **storage =
      arena_alloc(&p->arena, (size_t)(n + 1u) * sizeof(Expr *), 8);
  storage[0] = (Expr *)(void *)type_arg;
  if (n && args->data) {
    memcpy(storage + 1u, args->data, (size_t)n * sizeof(Expr *));
  }
  return storage + 1u;
}

static Stmt *new_stmt(Parser *p, StmtKind kind, int line) {
  Stmt *s = arena_zalloc(&p->arena, sizeof(*s), 8);
  s->kind = (uint8_t)kind;
  s->line = line;
  return s;
}

static Expr *parse_expr(Parser *p);
static Stmt *parse_stmt(Parser *p);
static FnAst *parse_fn_tail(Parser *p, int line, Name name);
static struct ModuleAst *parse_module(Parser *p);
static TypeNode *parse_type(Parser *p);

static Stmt *parse_block(Parser *p) {
  Token open = expect_tok(p, TK_LBRACE, "'{'");
  Vec stmts = {0};
  stmts.elem = sizeof(Stmt *);
  while (p->tok.kind != TK_RBRACE) {
    if (p->tok.kind == TK_EOF) {
      parser_error(p, open.line, "unterminated block");
    }
    if (p->tok.kind == TK_FN) {
      parser_error(p, p->tok.line,
                   "functions may only be declared at top level");
    }
    Stmt *s = parse_stmt(p);
    vec_push(&stmts, &p->arena, &s);
  }
  expect_tok(p, TK_RBRACE, "'}'");
  Stmt *b = new_stmt(p, ST_BLOCK, open.line);
  b->as.block.stmts = (Stmt **)stmts.data;
  b->as.block.count = stmts.len;
  return b;
}

static Expr *parse_array_literal(Parser *p) {
  Token open = expect_tok(p, TK_LBRACKET, "'['");
  Vec items = {0};
  items.elem = sizeof(Expr *);
  if (p->tok.kind != TK_RBRACKET) {
    for (;;) {
      Expr *e;
      if (accept_tok(p, TK_ELLIPSIS)) {
        Expr *inner = parse_expr(p);
        e = new_expr(p, EX_SPREAD, inner->line);
        e->as.spread = inner;
      } else {
        e = parse_expr(p);
      }
      vec_push(&items, &p->arena, &e);
      if (!accept_tok(p, TK_COMMA)) {
        break;
      }
      if (p->tok.kind == TK_RBRACKET) {
        break;
      }
    }
  }
  expect_tok(p, TK_RBRACKET, "']'");
  Expr *e = new_expr(p, EX_ARRAY, open.line);
  e->as.array.items = (Expr **)items.data;
  e->as.array.count = items.len;
  return e;
}

static Expr *parse_object_literal(Parser *p) {
  Token open = expect_tok(p, TK_LBRACE, "'{'");
  Vec keys = {0};
  Vec vals = {0};
  Vec key_exprs = {0};
  keys.elem = sizeof(Name);
  vals.elem = sizeof(Expr *);
  key_exprs.elem = sizeof(Expr *);
  if (p->tok.kind != TK_RBRACE) {
    for (;;) {
      if (accept_tok(p, TK_ELLIPSIS)) {
        Expr *inner = parse_expr(p);
        Expr *sp = new_expr(p, EX_SPREAD, inner->line);
        sp->as.spread = inner;
        Name key = {NULL, 0};
        Expr *no_key = NULL;
        vec_push(&keys, &p->arena, &key);
        vec_push(&vals, &p->arena, &sp);
        vec_push(&key_exprs, &p->arena, &no_key);
      } else if (accept_tok(p, TK_LBRACKET)) {
        Expr *ke = parse_expr(p);
        expect_tok(p, TK_RBRACKET, "']'");
        expect_tok(p, TK_COLON, "':'");
        Expr *v = parse_expr(p);
        Name key = {NULL, 0};
        vec_push(&keys, &p->arena, &key);
        vec_push(&vals, &p->arena, &v);
        vec_push(&key_exprs, &p->arena, &ke);
      } else if (p->tok.kind == TK_IDENT || p->tok.kind == TK_STR ||
                 token_can_be_property_name(p->tok.kind)) {
        Token kt = p->tok;
        advance(p);
        Name key;
        key.s = kt.s;
        key.len = kt.len;
        Expr *v = NULL;
        Expr *ke = NULL;
        if (accept_tok(p, TK_COLON)) {
          v = parse_expr(p);
        } else if (kt.kind == TK_IDENT &&
                   (p->tok.kind == TK_COMMA ||
                    p->tok.kind == TK_RBRACE)) {
          v = new_expr(p, EX_IDENT, kt.line);
          v->as.ident = token_name(&kt);
        } else {
          parser_error(p, p->tok.line, "expected ':' in object literal");
        }
        vec_push(&keys, &p->arena, &key);
        vec_push(&vals, &p->arena, &v);
        vec_push(&key_exprs, &p->arena, &ke);
      } else {
        parser_error(p, p->tok.line, "expected object field name");
      }
      if (!accept_tok(p, TK_COMMA)) {
        break;
      }
      if (p->tok.kind == TK_RBRACE) {
        break;
      }
    }
  }
  expect_tok(p, TK_RBRACE, "'}'");
  Expr *e = new_expr(p, EX_OBJECT, open.line);
  e->as.object.keys = (Name *)keys.data;
  e->as.object.vals = (Expr **)vals.data;
  e->as.object.key_exprs = (Expr **)key_exprs.data;
  e->aux = (uint16_t)vals.len;
  return e;
}

static Expr *parse_primary(Parser *p) {
  Token t = p->tok;
  switch (t.kind) {
    case TK_INT:
      advance(p);
      {
        Expr *e = new_expr(p, EX_INT, t.line);
        e->as.inum.uval = t.uval;
        e->as.inum.kind = t.num_kind;
        return e;
      }
    case TK_FLOAT:
      advance(p);
      {
        Expr *e = new_expr(p, EX_FLOAT, t.line);
        e->as.fnum.fval = t.fval;
        e->as.fnum.kind = t.num_kind;
        return e;
      }
    case TK_STR:
      advance(p);
      {
        Expr *e = new_expr(p, EX_STR, t.line);
        e->as.str.s = t.s;
        e->as.str.len = t.len;
        return e;
      }
    case TK_REGEX: {
      advance(p);
      Expr *e = new_expr(p, EX_REGEX, t.line);
      e->as.regex_e.pattern = t.s;
      e->as.regex_e.pattern_len = t.len;
      e->as.regex_e.flags = t.flags;
      e->as.regex_e.flags_len = t.flags_len;
      return e;
    }
    case TK_TRUE:
    case TK_FALSE:
      advance(p);
      {
        Expr *e = new_expr(p, EX_BOOL, t.line);
        e->as.bval = (t.kind == TK_TRUE);
        return e;
      }
    case TK_NIL:
      advance(p);
      return new_expr(p, EX_NIL, t.line);
    case TK_IDENT:
      advance(p);
      {
        Expr *e = new_expr(p, EX_IDENT, t.line);
        e->as.ident = token_name(&t);
        return e;
      }
    case TK_LPAREN:
      advance(p);
      {
        Expr *e = parse_expr(p);
        expect_tok(p, TK_RPAREN, "')'");
        return e;
      }
    case TK_LBRACKET:
      return parse_array_literal(p);
    case TK_LBRACE:
      return parse_object_literal(p);
    case TK_ASM: {
      advance(p);
      expect_tok(p, TK_LPAREN, "'('");
      Token text = expect_tok(p, TK_STR, "assembly string literal");
      Vec args = {0};
      args.elem = sizeof(Expr *);
      while (accept_tok(p, TK_COMMA)) {
        Expr *a = parse_expr(p);
        vec_push(&args, &p->arena, &a);
      }
      expect_tok(p, TK_RPAREN, "')'");
      if (args.len > 4u) {
        parser_error(p, t.line, "asm supports at most 4 input arguments");
      }
      Expr *e = new_expr(p, EX_ASM, t.line);
      e->as.asm_e.text = text.s;
      e->as.asm_e.text_len = text.len;
      e->as.asm_e.args = (Expr **)args.data;
  e->aux = (uint16_t)args.len;
      return e;
    }
    case TK_NEW: {
      advance(p);
      Token name = expect_tok(p, TK_IDENT, "class name");
      Expr *callee_expr = NULL;
      bool dotted = false;
      while (accept_tok(p, TK_DOT)) {
        if (!callee_expr) {
          callee_expr = new_expr(p, EX_IDENT, name.line);
          callee_expr->as.ident = token_name(&name);
        }
        Token part = expect_tok(p, TK_IDENT, "class name segment");
        Expr *pr = new_expr(p, EX_PROP, part.line);
        pr->as.prop.base = callee_expr;
        pr->as.prop.prop = token_name(&part);
        callee_expr = pr;
        dotted = true;
      }
      Vec args = {0};
      args.elem = sizeof(Expr *);
      if (accept_tok(p, TK_LPAREN)) {
        if (p->tok.kind != TK_RPAREN) {
          for (;;) {
            Expr *a;
            if (accept_tok(p, TK_ELLIPSIS)) {
              Expr *inner = parse_expr(p);
              a = new_expr(p, EX_SPREAD, inner->line);
              a->as.spread = inner;
            } else {
              a = parse_expr(p);
            }
            vec_push(&args, &p->arena, &a);
            if (!accept_tok(p, TK_COMMA)) {
              break;
            }
            if (p->tok.kind == TK_RPAREN) {
              break;
            }
          }
        }
        expect_tok(p, TK_RPAREN, "')'");
      }
      if (dotted) {
        Expr *cv = new_expr(p, EX_CALLV, t.line);
        cv->as.callv.callee = callee_expr;
        cv->as.callv.args = (Expr **)args.data;
        cv->as.callv.argc = args.len;
        return cv;
      }
      Expr *call = new_expr(p, EX_CALL, t.line);
      call->as.call.callee = token_name(&name);
  call->as.call.args = expr_call_store_args(p, &args, NULL, t.line);
  call->aux = (uint16_t)args.len;
      return call;
    }
    case TK_FN: {
      advance(p);
      Name anon;
      anon.s = NULL;
      anon.len = 0;
      FnAst *fn = parse_fn_tail(p, t.line, anon);
      Expr *e = new_expr(p, EX_LAMBDA, t.line);
      e->as.lambda = fn;
      return e;
    }
    default:
      parser_error(p, t.line, "expected expression");
  }
}

static Expr *parse_postfix(Parser *p) {
  Expr *e = parse_primary(p);
  for (;;) {
    if (e->kind == EX_IDENT && p->tok.kind == TK_LT &&
        (name_eq(e->as.ident.s, e->as.ident.len, "raw_alloc", 9u) ||
         name_eq(e->as.ident.s, e->as.ident.len, "raw_null", 8u) ||
         name_eq(e->as.ident.s, e->as.ident.len,
                 "raw_ptr_from_address", 20u) ||
         name_eq(e->as.ident.s, e->as.ident.len,
                 "raw_slice_from_address", 22u))) {
      int line = e->line;
      advance(p); /* '<' */
      TypeNode *type_arg = parse_type(p);
      expect_tok(p, TK_GT, "'>'");
      expect_tok(p, TK_LPAREN, "'('");
      Vec args = {0};
      args.elem = sizeof(Expr *);
      if (p->tok.kind != TK_RPAREN) {
        for (;;) {
          Expr *a = parse_expr(p);
          vec_push(&args, &p->arena, &a);
          if (!accept_tok(p, TK_COMMA)) {
            break;
          }
          if (p->tok.kind == TK_RPAREN) {
            break;
          }
        }
      }
      expect_tok(p, TK_RPAREN, "')'");
      Expr *call = new_expr(p, EX_CALL, line);
      call->as.call.callee = e->as.ident;
  call->as.call.args = expr_call_store_args(p, &args, type_arg, line);
  call->aux = (uint16_t)args.len;
      e = call;
      continue;
    }
    if (accept_tok(p, TK_LPAREN)) {
      int line = e->line;
      bool named = e->kind == EX_IDENT;
      Vec args = {0};
      args.elem = sizeof(Expr *);
      if (p->tok.kind != TK_RPAREN) {
        for (;;) {
          Expr *a;
          if (accept_tok(p, TK_ELLIPSIS)) {
            Expr *inner = parse_expr(p);
            a = new_expr(p, EX_SPREAD, inner->line);
            a->as.spread = inner;
          } else {
            a = parse_expr(p);
          }
          vec_push(&args, &p->arena, &a);
          if (!accept_tok(p, TK_COMMA)) {
            break;
          }
          if (p->tok.kind == TK_RPAREN) {
            break;
          }
        }
      }
      expect_tok(p, TK_RPAREN, "')'");
      if (named) {
        Expr *call = new_expr(p, EX_CALL, line);
        call->as.call.callee = e->as.ident;
        call->as.call.args = expr_call_store_args(p, &args, NULL, line);
        call->aux = (uint16_t)args.len;
        e = call;
      } else {
        Expr *call = new_expr(p, EX_CALLV, line);
        call->as.callv.callee = e;
        call->as.callv.args = (Expr **)args.data;
        call->as.callv.argc = args.len;
        e = call;
      }
    } else if (accept_tok(p, TK_LBRACKET)) {
      int line = e->line;
      Expr *idx = parse_expr(p);
      expect_tok(p, TK_RBRACKET, "']'");
      Expr *ix = new_expr(p, EX_INDEX, line);
      ix->as.index.base = e;
      ix->as.index.index = idx;
      e = ix;
    } else if (accept_tok(p, TK_DOT)) {
      if (!token_can_be_property_name(p->tok.kind)) {
        parser_error(p, p->tok.line, "expected property name");
      }
      Token id = p->tok;
      advance(p);
      Expr *pr = new_expr(p, EX_PROP, e->line);
      pr->as.prop.base = e;
      pr->as.prop.prop = token_name(&id);
      e = pr;
    } else {
      break;
    }
  }
  return e;
}

static bool stmt_has_yield(Stmt *s);

static bool expr_has_yield(Expr *e) {
  if (!e) {
    return false;
  }
  switch (e->kind) {
    case EX_YIELD:
      return true;
    case EX_UNARY:
      return expr_has_yield(e->as.unary.e);
    case EX_BINARY:
      return expr_has_yield(e->as.binary.l) ||
             expr_has_yield(e->as.binary.r);
    case EX_CALL:
      for (uint32_t i = 0; i < e->aux; i++) {
        if (expr_has_yield(e->as.call.args[i])) return true;
      }
      return false;
    case EX_CALLV:
      if (expr_has_yield(e->as.callv.callee)) return true;
      for (uint32_t i = 0; i < e->as.callv.argc; i++) {
        if (expr_has_yield(e->as.callv.args[i])) return true;
      }
      return false;
    case EX_INDEX:
      return expr_has_yield(e->as.index.base) ||
             expr_has_yield(e->as.index.index);
    case EX_PROP:
      return expr_has_yield(e->as.prop.base);
    case EX_ARRAY:
      for (uint32_t i = 0; i < e->as.array.count; i++) {
        if (expr_has_yield(e->as.array.items[i])) return true;
      }
      return false;
    case EX_OBJECT:
      for (uint32_t i = 0; i < e->aux; i++) {
        if (e->as.object.key_exprs &&
            expr_has_yield(e->as.object.key_exprs[i])) return true;
        if (expr_has_yield(e->as.object.vals[i])) return true;
      }
      return false;
    case EX_ASSIGN:
      return expr_has_yield(e->as.assign.target) ||
             expr_has_yield(e->as.assign.value);
    case EX_ASM:
      for (uint32_t i = 0; i < e->aux; i++) {
        if (expr_has_yield(e->as.asm_e.args[i])) return true;
      }
      return false;
    case EX_SPREAD:
      return expr_has_yield(e->as.spread);
    case EX_AWAIT:
      return expr_has_yield(e->as.await_e);
    case EX_SPAWN:
      return expr_has_yield(e->as.spawn_e);
    case EX_LAMBDA:
      return false;
    default:
      return false;
  }
}

static bool stmt_has_yield(Stmt *s) {
  if (!s) {
    return false;
  }
  switch (s->kind) {
    case ST_EXPR:
      return expr_has_yield(s->as.expr);
    case ST_LET:
      return expr_has_yield(s->as.let.init);
    case ST_LET_PAT:
      return expr_has_yield(s->as.letpat.init);
    case ST_IF:
      return expr_has_yield(s->as.ifs.cond) ||
             stmt_has_yield(s->as.ifs.then_s) ||
             stmt_has_yield(s->as.ifs.else_s);
    case ST_WHILE:
      return expr_has_yield(s->as.whiles.cond) ||
             stmt_has_yield(s->as.whiles.body);
    case ST_FOR:
      return stmt_has_yield(s->as.fors.init) ||
             expr_has_yield(s->as.fors.cond) ||
             expr_has_yield(s->as.fors.update) ||
             stmt_has_yield(s->as.fors.body);
    case ST_FOREACH:
      return expr_has_yield(s->as.foreachs.iterable) ||
             stmt_has_yield(s->as.foreachs.body);
    case ST_TRY:
      return stmt_has_yield(s->as.trys.body) ||
             stmt_has_yield(s->as.trys.catch_body);
    case ST_THROW:
      return expr_has_yield(s->as.throws.value);
    case ST_RETURN:
      return expr_has_yield(s->as.ret.value);
    case ST_BLOCK:
      for (uint32_t i = 0; i < s->as.block.count; i++) {
        if (stmt_has_yield(s->as.block.stmts[i])) return true;
      }
      return false;
    default:
      return false;
  }
}

static Expr *parse_unary(Parser *p) {
  int line = p->tok.line;
  if (accept_tok(p, TK_AWAIT)) {
    Expr *e = new_expr(p, EX_AWAIT, line);
    e->as.await_e = parse_unary(p);
    return e;
  }
  if (accept_tok(p, TK_YIELD)) {
    Expr *e = new_expr(p, EX_YIELD, line);
    e->as.yield_e = parse_expr(p);
    return e;
  }
  if (accept_tok(p, TK_SPAWN)) {
    Expr *e = new_expr(p, EX_SPAWN, line);
    e->as.spawn_e = parse_unary(p);
    return e;
  }
  if (p->tok.kind == TK_PTHREAD) {
    advance(p);
    if (p->tok.kind == TK_FN) {
      Token fn_tok = expect_tok(p, TK_FN, "'fn'");
      Name anon = {NULL, 0};
      FnAst *fn = parse_fn_tail(p, fn_tok.line, anon);
      if (stmt_has_yield(fn->body)) {
        parser_error(p, line, "pthread function cannot use 'yield'");
      }
      fn->is_pthread = true;
      Expr *e = new_expr(p, EX_LAMBDA, line);
      e->as.lambda = fn;
      return e;
    }
    Expr *op = parse_unary(p);
    if (op->kind != EX_CALL && op->kind != EX_CALLV) {
      parser_error(p, line, "'pthread' expects a function call or lambda");
    }
    Expr *e = new_expr(p, EX_SPAWN, line);
    e->as.spawn_e = op;
    e->flags |= EX_F_PTHREAD_SPAWN;
    return e;
  }
  if (p->tok.kind == TK_THREAD) {
    advance(p);
    if (p->tok.kind != TK_FN) {
      Expr *e = new_expr(p, EX_SPAWN, line);
      e->as.spawn_e = parse_unary(p);
      return e;
    }
    Token fn_tok = expect_tok(p, TK_FN, "'fn'");
    Name anon = {NULL, 0};
    FnAst *fn = parse_fn_tail(p, fn_tok.line, anon);
    if (stmt_has_yield(fn->body)) {
      fn->is_thread = true;
    } else {
      fn->is_pthread = true;
    }
    Expr *e = new_expr(p, EX_LAMBDA, line);
    e->as.lambda = fn;
    return e;
  }
  if (p->tok.kind == TK_ASYNC || p->tok.kind == TK_COROUTINE) {
    TokKind mod = p->tok.kind;
    advance(p);
    Token fn_tok = expect_tok(p, TK_FN, "'fn'");
    Name anon = {NULL, 0};
    FnAst *fn = parse_fn_tail(p, fn_tok.line, anon);
    if (mod == TK_ASYNC) fn->is_async = true;
    else fn->is_coroutine = true;
    Expr *e = new_expr(p, EX_LAMBDA, line);
    e->as.lambda = fn;
    return e;
  }
  if (accept_tok(p, TK_MINUS)) {
    Expr *e = new_expr(p, EX_UNARY, line);
    e->as.unary.op = UOP_NEG;
    e->as.unary.e = parse_unary(p);
    return e;
  }
  if (accept_tok(p, TK_BANG)) {
    Expr *e = new_expr(p, EX_UNARY, line);
    e->as.unary.op = UOP_NOT;
    e->as.unary.e = parse_unary(p);
    return e;
  }
  return parse_postfix(p);
}

static int binary_prec(TokKind kind, BOp *out) {
  switch (kind) {
    case TK_OR: *out = BOP_OR; return 1;
    case TK_AND: *out = BOP_AND; return 2;
    case TK_EQ: *out = BOP_EQ; return 3;
    case TK_NE: *out = BOP_NE; return 3;
    case TK_LT: *out = BOP_LT; return 4;
    case TK_LE: *out = BOP_LE; return 4;
    case TK_GT: *out = BOP_GT; return 4;
    case TK_GE: *out = BOP_GE; return 4;
    case TK_PLUS: *out = BOP_ADD; return 5;
    case TK_MINUS: *out = BOP_SUB; return 5;
    case TK_STAR: *out = BOP_MUL; return 6;
    case TK_SLASH: *out = BOP_DIV; return 6;
    case TK_PERCENT: *out = BOP_MOD; return 6;
    default: return 0;
  }
}

static Expr *parse_binary(Parser *p, int min_prec) {
  Expr *lhs = parse_unary(p);
  for (;;) {
    BOp op = BOP_ADD;
    int prec = binary_prec(p->tok.kind, &op);
    if (prec == 0 || prec < min_prec) {
      break;
    }
    int line = p->tok.line;
    advance(p);
    Expr *rhs = parse_binary(p, prec + 1);
    Expr *b = new_expr(p, EX_BINARY, line);
    b->as.binary.op = op;
    b->as.binary.l = lhs;
    b->as.binary.r = rhs;
    lhs = b;
  }
  return lhs;
}

static Expr *parse_expr(Parser *p) {
  Expr *lhs = parse_binary(p, 1);
  if (p->tok.kind == TK_ASSIGN) {
    int line = p->tok.line;
    advance(p);
    Expr *rhs = parse_expr(p);
    if (lhs->kind != EX_IDENT && lhs->kind != EX_INDEX &&
        lhs->kind != EX_PROP) {
      parser_error(p, line, "invalid assignment target");
    }
    Expr *a = new_expr(p, EX_ASSIGN, line);
    a->as.assign.target = lhs;
    a->as.assign.value = rhs;
    return a;
  }
  return lhs;
}

static TypeNode *new_type(Parser *p, TypeKind kind, int line) {
  TypeNode *t = arena_zalloc(&p->arena, sizeof(*t), 8);
  t->kind = kind;
  t->line = line;
  return t;
}

static TypeNode *parse_type(Parser *p) {
  int line = p->tok.line;
  bool nullable = accept_tok(p, TK_QUESTION);
  TypeNode *t = NULL;
  if (accept_tok(p, TK_LBRACKET)) {
    TypeNode *elem = parse_type(p);
    expect_tok(p, TK_RBRACKET, "']'");
    t = new_type(p, TY_ARRAY, line);
    t->elem = elem;
  } else {
    if (!accept_tok(p, TK_STRUCT)) {
      (void)accept_tok(p, TK_CLASS);
    }
    Token name;
    if (p->tok.kind == TK_IDENT || p->tok.kind == TK_COROUTINE) {
      name = p->tok;
      advance(p);
    } else {
      parser_error(p, p->tok.line, "expected type name");
    }
    t = new_type(p, TY_NAMED, line);
    if (p->tok.kind == TK_DOT) {
      size_t cap = name.len + 16u;
      char *buf = arena_alloc(&p->arena, cap, 1);
      memcpy(buf, name.s, name.len);
      size_t len = name.len;
      while (accept_tok(p, TK_DOT)) {
        Token part = expect_tok(p, TK_IDENT, "qualified type name");
        if (len + 1u + part.len > cap) {
          size_t nc = (len + 1u + part.len) * 2u;
          char *nb = arena_alloc(&p->arena, nc, 1);
          memcpy(nb, buf, len);
          buf = nb;
          cap = nc;
        }
        buf[len++] = '.';
        memcpy(buf + len, part.s, part.len);
        len += part.len;
      }
      t->name.s = buf;
      t->name.len = (uint32_t)len;
    } else {
      t->name = token_name(&name);
    }
    if (accept_tok(p, TK_LT)) {
      Vec params = {0};
      params.elem = sizeof(TypeNode *);
      if (p->tok.kind != TK_GT) {
        for (;;) {
          TypeNode *pt = parse_type(p);
          vec_push(&params, &p->arena, &pt);
          if (!accept_tok(p, TK_COMMA)) {
            break;
          }
        }
      }
      expect_tok(p, TK_GT, "'>'");
      t->params = (TypeNode **)params.data;
      t->nparams = params.len;
    }
  }
  while (accept_tok(p, TK_LBRACKET)) {
    expect_tok(p, TK_RBRACKET, "']'");
    TypeNode *arr = new_type(p, TY_ARRAY, line);
    arr->elem = t;
    t = arr;
  }
  if (nullable) {
    TypeNode *n = new_type(p, TY_NULLABLE, line);
    n->elem = t;
    t = n;
  }
  return t;
}

static Pattern *parse_pattern(Parser *p) {
  Token t = p->tok;
  if (t.kind == TK_IDENT) {
    advance(p);
    Pattern *pat = arena_zalloc(&p->arena, sizeof(*pat), 8);
    pat->kind = PAT_IDENT;
    pat->line = t.line;
    pat->as.ident = token_name(&t);
    if (accept_tok(p, TK_ASSIGN)) {
      pat->def = parse_expr(p);
    }
    return pat;
  }
  if (accept_tok(p, TK_LBRACKET)) {
    Vec items = {0};
    items.elem = sizeof(Pattern *);
    while (p->tok.kind != TK_RBRACKET) {
      bool rest = accept_tok(p, TK_ELLIPSIS);
      Pattern *item;
      if (rest) {
        Token id = expect_tok(p, TK_IDENT, "rest variable name");
        item = arena_zalloc(&p->arena, sizeof(*item), 8);
        item->kind = PAT_IDENT;
        item->line = id.line;
        item->rest = true;
        item->as.ident = token_name(&id);
      } else {
        item = parse_pattern(p);
        if (accept_tok(p, TK_ASSIGN)) {
          if (item->def) {
            parser_error(p, t.line, "duplicate pattern default");
          }
          item->def = parse_expr(p);
        }
      }
      vec_push(&items, &p->arena, &item);
      if (rest && p->tok.kind != TK_RBRACKET) {
        parser_error(p, t.line, "rest pattern must be last");
      }
      if (!accept_tok(p, TK_COMMA)) {
        break;
      }
      if (p->tok.kind == TK_RBRACKET) {
        break;
      }
    }
    expect_tok(p, TK_RBRACKET, "']'");
    Pattern *pat = arena_zalloc(&p->arena, sizeof(*pat), 8);
    pat->kind = PAT_ARRAY;
    pat->line = t.line;
    pat->as.arr.items = (Pattern **)items.data;
    pat->as.arr.count = items.len;
    return pat;
  }
  if (accept_tok(p, TK_LBRACE)) {
    Vec keys = {0};
    Vec vals = {0};
    keys.elem = sizeof(Name);
    vals.elem = sizeof(Pattern *);
    Pattern *rest = NULL;
    while (p->tok.kind != TK_RBRACE) {
      if (accept_tok(p, TK_ELLIPSIS)) {
        Token id = expect_tok(p, TK_IDENT, "rest variable name");
        rest = arena_zalloc(&p->arena, sizeof(*rest), 8);
        rest->kind = PAT_IDENT;
        rest->line = id.line;
        rest->rest = true;
        rest->as.ident = token_name(&id);
        if (p->tok.kind != TK_RBRACE) {
          parser_error(p, id.line, "object rest must be last");
        }
        break;
      }
      Token key;
      if (p->tok.kind == TK_IDENT || p->tok.kind == TK_STR) {
        key = p->tok;
        advance(p);
      } else {
        parser_error(p, p->tok.line, "expected field name in pattern");
      }
      Pattern *val;
      if (accept_tok(p, TK_COLON)) {
        val = parse_pattern(p);
        if (accept_tok(p, TK_ASSIGN)) {
          if (val->def) {
            parser_error(p, key.line, "duplicate pattern default");
          }
          val->def = parse_expr(p);
        }
      } else {
        val = arena_zalloc(&p->arena, sizeof(*val), 8);
        val->kind = PAT_IDENT;
        val->line = key.line;
        val->as.ident = token_name(&key);
        if (accept_tok(p, TK_ASSIGN)) {
          val->def = parse_expr(p);
        }
      }
      Name key_name = token_name(&key);
      vec_push(&keys, &p->arena, &key_name);
      vec_push(&vals, &p->arena, &val);
      if (!accept_tok(p, TK_COMMA)) {
        break;
      }
      if (p->tok.kind == TK_RBRACE) {
        break;
      }
    }
    expect_tok(p, TK_RBRACE, "'}'");
    Pattern *pat = arena_zalloc(&p->arena, sizeof(*pat), 8);
    pat->kind = PAT_OBJECT;
    pat->line = t.line;
    pat->as.obj.keys = (Name *)keys.data;
    pat->as.obj.vals = (Pattern **)vals.data;
    pat->as.obj.count = vals.len;
    pat->as.obj.rest = rest;
    return pat;
  }
  parser_error(p, t.line, "expected binding pattern");
}

static Stmt *parse_stmt(Parser *p) {
  Token t = p->tok;
  bool parallel_loop = false;
  if (accept_tok(p, TK_PARALLEL)) {
    parallel_loop = true;
    if (p->tok.kind != TK_FOR && p->tok.kind != TK_FOREACH) {
      parser_error(p, p->tok.line,
                   "'parallel' must be followed by 'for' or 'foreach'");
    }
  }
  if (accept_tok(p, TK_LET)) {
    if (p->tok.kind == TK_LBRACKET || p->tok.kind == TK_LBRACE) {
      Pattern *pat = parse_pattern(p);
      TypeNode *ptype = NULL;
      if (accept_tok(p, TK_COLON)) {
        ptype = parse_type(p);
      }
      expect_tok(p, TK_ASSIGN, "'='");
      Expr *init = parse_expr(p);
      expect_tok(p, TK_SEMI, "';'");
      Stmt *s = new_stmt(p, ST_LET_PAT, t.line);
      s->as.letpat.pat = pat;
      s->as.letpat.init = init;
      s->as.letpat.type = ptype;
      return s;
    }
    Token id = expect_tok(p, TK_IDENT, "variable name");
    TypeNode *vtype = NULL;
    if (accept_tok(p, TK_COLON)) {
      vtype = parse_type(p);
    }
    Expr *init = NULL;
    if (accept_tok(p, TK_ASSIGN)) {
      init = parse_expr(p);
    }
    expect_tok(p, TK_SEMI, "';'");
    Stmt *s = new_stmt(p, ST_LET, t.line);
    s->as.let.name = token_name(&id);
    s->as.let.init = init;
    s->as.let.type = vtype;
    return s;
  }
  if (accept_tok(p, TK_IF)) {
    expect_tok(p, TK_LPAREN, "'('");
    Expr *cond = parse_expr(p);
    expect_tok(p, TK_RPAREN, "')'");
    Stmt *then_s = parse_stmt(p);
    Stmt *else_s = NULL;
    if (accept_tok(p, TK_ELSE)) {
      else_s = parse_stmt(p);
    }
    Stmt *s = new_stmt(p, ST_IF, t.line);
    s->as.ifs.cond = cond;
    s->as.ifs.then_s = then_s;
    s->as.ifs.else_s = else_s;
    return s;
  }
  if (accept_tok(p, TK_WHILE)) {
    expect_tok(p, TK_LPAREN, "'('");
    Expr *cond = parse_expr(p);
    expect_tok(p, TK_RPAREN, "')'");
    Stmt *body = parse_stmt(p);
    Stmt *s = new_stmt(p, ST_WHILE, t.line);
    s->as.whiles.cond = cond;
    s->as.whiles.body = body;
    return s;
  }
  if (accept_tok(p, TK_FOR)) {
    bool parens = accept_tok(p, TK_LPAREN);
    if (!parens) {
      accept_tok(p, TK_LET);
      Token id = expect_tok(p, TK_IDENT, "variable name");
      expect_tok(p, TK_IN, "'in'");
      Expr *it = parse_expr(p);
      Stmt *body = parse_stmt(p);
      Stmt *s = new_stmt(p, ST_FOREACH, t.line);
      s->as.foreachs.var = token_name(&id);
      s->as.foreachs.iterable = it;
      s->as.foreachs.body = body;
      if (parallel_loop) s->flags |= ST_F_PARALLEL;
      return s;
    }
    if (p->tok.kind == TK_IDENT && peek_kind(p) == TK_IN) {
      Token id = p->tok;
      advance(p);
      expect_tok(p, TK_IN, "'in'");
      Expr *it = parse_expr(p);
      expect_tok(p, TK_RPAREN, "')'");
      Stmt *body = parse_stmt(p);
      Stmt *s = new_stmt(p, ST_FOREACH, t.line);
      s->as.foreachs.var = token_name(&id);
      s->as.foreachs.iterable = it;
      s->as.foreachs.body = body;
      if (parallel_loop) s->flags |= ST_F_PARALLEL;
      return s;
    }
    Stmt *init = NULL;
    if (accept_tok(p, TK_LET)) {
      Token id = expect_tok(p, TK_IDENT, "variable name");
      TypeNode *vtype = NULL;
      if (accept_tok(p, TK_COLON)) {
        vtype = parse_type(p);
      }
      if (accept_tok(p, TK_IN)) {
        Expr *it = parse_expr(p);
        expect_tok(p, TK_RPAREN, "')'");
        Stmt *body = parse_stmt(p);
        Stmt *s = new_stmt(p, ST_FOREACH, t.line);
        s->as.foreachs.var = token_name(&id);
        s->as.foreachs.iterable = it;
        s->as.foreachs.body = body;
        if (parallel_loop) s->flags |= ST_F_PARALLEL;
        return s;
      }
      Expr *init_expr = NULL;
      if (accept_tok(p, TK_ASSIGN)) {
        init_expr = parse_expr(p);
      }
      expect_tok(p, TK_SEMI, "';'");
      init = new_stmt(p, ST_LET, t.line);
      init->as.let.name = token_name(&id);
      init->as.let.init = init_expr;
      init->as.let.type = vtype;
    } else if (!accept_tok(p, TK_SEMI)) {
      Expr *e = parse_expr(p);
      expect_tok(p, TK_SEMI, "';'");
      init = new_stmt(p, ST_EXPR, t.line);
      init->as.expr = e;
    }
    Expr *cond = NULL;
    if (p->tok.kind != TK_SEMI) {
      cond = parse_expr(p);
    }
    expect_tok(p, TK_SEMI, "';'");
    Expr *update = NULL;
    if (p->tok.kind != TK_RPAREN) {
      update = parse_expr(p);
    }
    expect_tok(p, TK_RPAREN, "')'");
    Stmt *body = parse_stmt(p);
    Stmt *s = new_stmt(p, ST_FOR, t.line);
    s->as.fors.init = init;
    s->as.fors.cond = cond;
    s->as.fors.update = update;
    s->as.fors.body = body;
    if (parallel_loop) s->flags |= ST_F_PARALLEL;
    return s;
  }
  if (accept_tok(p, TK_FOREACH)) {
    bool parens = accept_tok(p, TK_LPAREN);
    accept_tok(p, TK_LET);
    Token id = expect_tok(p, TK_IDENT, "variable name");
    expect_tok(p, TK_IN, "'in'");
    Expr *it = parse_expr(p);
    if (parens) {
      expect_tok(p, TK_RPAREN, "')'");
    }
    Stmt *body = parse_stmt(p);
    Stmt *s = new_stmt(p, ST_FOREACH, t.line);
    s->as.foreachs.var = token_name(&id);
    s->as.foreachs.iterable = it;
    s->as.foreachs.body = body;
    if (parallel_loop) s->flags |= ST_F_PARALLEL;
    return s;
  }
  if (accept_tok(p, TK_BREAK)) {
    expect_tok(p, TK_SEMI, "';'");
    return new_stmt(p, ST_BREAK, t.line);
  }
  if (accept_tok(p, TK_CONTINUE)) {
    expect_tok(p, TK_SEMI, "';'");
    return new_stmt(p, ST_CONTINUE, t.line);
  }
  if (accept_tok(p, TK_YIELD)) {
    Expr *val;
    if (p->tok.kind == TK_SEMI) {
      val = new_expr(p, EX_NIL, t.line);
    } else {
      val = parse_expr(p);
    }
    expect_tok(p, TK_SEMI, "';'");
    Expr *y = new_expr(p, EX_YIELD, t.line);
    y->as.yield_e = val;
    Stmt *s = new_stmt(p, ST_EXPR, t.line);
    s->as.expr = y;
    return s;
  }
  if (accept_tok(p, TK_TRY)) {
    if (p->tok.kind != TK_LBRACE) {
      parser_error(p, p->tok.line, "expected '{' after try");
    }
    Stmt *body = parse_block(p);
    expect_tok(p, TK_CATCH, "'catch'");
    bool has_var = false;
    Name var = {NULL, 0};
    if (accept_tok(p, TK_LPAREN)) {
      Token id = expect_tok(p, TK_IDENT, "catch variable");
      var = token_name(&id);
      has_var = true;
      expect_tok(p, TK_RPAREN, "')'");
    }
    if (p->tok.kind != TK_LBRACE) {
      parser_error(p, p->tok.line, "expected '{' after catch");
    }
    Stmt *catch_body = parse_block(p);
    Stmt *s = new_stmt(p, ST_TRY, t.line);
    s->as.trys.body = body;
    if (has_var) s->flags |= ST_F_HAS_VAR;
    s->as.trys.var = var;
    s->as.trys.catch_body = catch_body;
    return s;
  }
  if (accept_tok(p, TK_THROW)) {
    Expr *value = parse_expr(p);
    expect_tok(p, TK_SEMI, "';'");
    Stmt *s = new_stmt(p, ST_THROW, t.line);
    s->as.throws.value = value;
    return s;
  }
  if (accept_tok(p, TK_RETURN)) {
    Expr *value = NULL;
    if (p->tok.kind != TK_SEMI) {
      value = parse_expr(p);
    }
    expect_tok(p, TK_SEMI, "';'");
    Stmt *s = new_stmt(p, ST_RETURN, t.line);
    s->as.ret.value = value;
    return s;
  }
  if (p->tok.kind == TK_LBRACE) {
    return parse_block(p);
  }
  if (p->tok.kind == TK_MODULE || p->tok.kind == TK_NAMESPACE) {
    struct ModuleAst *m = parse_module(p);
    Stmt *s = new_stmt(p, ST_MODULE, t.line);
    s->as.module = m;
    return s;
  }
  if (t.kind == TK_FN) {
    parser_error(p, t.line, "functions may only be declared at top level");
  }
  Expr *e = parse_expr(p);
  expect_tok(p, TK_SEMI, "';'");
  Stmt *s = new_stmt(p, ST_EXPR, t.line);
  s->as.expr = e;
  return s;
}

static FnAst *parse_fn_tail(Parser *p, int line, Name name) {
  expect_tok(p, TK_LPAREN, "'('");
  Vec params = {0};
  params.elem = sizeof(Name);
  Vec defaults = {0};
  defaults.elem = sizeof(Expr *);
  Vec ptypes = {0};
  ptypes.elem = sizeof(TypeNode *);
  Vec ppats = {0};
  ppats.elem = sizeof(Pattern *);
  bool variadic = false;
  if (p->tok.kind != TK_RPAREN) {
    for (;;) {
      bool rest = accept_tok(p, TK_ELLIPSIS);
      Name n;
      Pattern *pat = NULL;
      int pline = p->tok.line;
      if (!rest && (p->tok.kind == TK_LBRACKET ||
                    p->tok.kind == TK_LBRACE)) {
        pat = parse_pattern(p);
        char pbuf[32];
        int plen = snprintf(pbuf, sizeof(pbuf), "<param%u>", params.len);
        if (plen < 0) plen = 0;
        char *copy = arena_alloc(&p->arena, (size_t)plen + 1u, 1);
        memcpy(copy, pbuf, (size_t)plen);
        n.s = copy;
        n.len = (uint32_t)plen;
      } else {
        Token id = expect_tok(p, TK_IDENT, "parameter name");
        n = token_name(&id);
        pline = id.line;
      }
      TypeNode *ptype = NULL;
      if (accept_tok(p, TK_COLON)) {
        ptype = parse_type(p);
      }
      Expr *def = NULL;
      if (accept_tok(p, TK_ASSIGN)) {
        if (rest) {
          parser_error(p, pline, "rest parameter cannot have a default");
        }
        def = parse_expr(p);
      }
      if (rest) {
        variadic = true;
        if (p->tok.kind != TK_RPAREN) {
          parser_error(p, pline, "rest parameter must be last");
        }
      }
      vec_push(&params, &p->arena, &n);
      vec_push(&defaults, &p->arena, &def);
      vec_push(&ptypes, &p->arena, &ptype);
      vec_push(&ppats, &p->arena, &pat);
      if (!accept_tok(p, TK_COMMA)) {
        break;
      }
      if (p->tok.kind == TK_RPAREN) {
        break;
      }
    }
  }
  expect_tok(p, TK_RPAREN, "')'");
  TypeNode *ret_type = NULL;
  if (accept_tok(p, TK_COLON) || accept_tok(p, TK_ARROW)) {
    ret_type = parse_type(p);
  }
  Stmt *body = parse_block(p);
  FnAst *f = arena_zalloc(&p->arena, sizeof(*f), 8);
  f->name = name;
  f->params = (Name *)params.data;
  f->defaults = (Expr **)defaults.data;
  f->param_types = (TypeNode **)ptypes.data;
  f->param_patterns = (Pattern **)ppats.data;
  f->ret_type = ret_type;
  f->nparams = params.len;
  f->variadic = variadic;
  f->body = body;
  f->line = line;
  return f;
}

static FnAst *parse_fn_decl(Parser *p) {
  bool is_async = false;
  bool is_coroutine = false;
  bool is_thread = false;
  bool is_pthread = false;
  int line = p->tok.line;
  for (;;) {
    if (accept_tok(p, TK_ASYNC)) {
      is_async = true;
    } else if (accept_tok(p, TK_COROUTINE)) {
      is_coroutine = true;
    } else if (accept_tok(p, TK_THREAD)) {
      is_thread = true;
    } else if (accept_tok(p, TK_PTHREAD)) {
      is_pthread = true;
    } else {
      break;
    }
  }
  bool had_fn = accept_tok(p, TK_FN);
  Token name;
  if (had_fn) {
    name = expect_tok(p, TK_IDENT, "function name");
  } else if ((is_async || is_coroutine || is_thread || is_pthread) &&
             p->tok.kind == TK_IDENT) {
    name = p->tok;
    advance(p);
  } else {
    parser_error(p, p->tok.line, "expected 'fn'");
  }
  FnAst *f = parse_fn_tail(p, line, token_name(&name));
  f->is_async = is_async;
  f->is_coroutine = is_coroutine;
  f->is_thread = is_thread;
  if (is_pthread && (is_async || is_coroutine || is_thread)) {
    parser_error(p, line,
                 "pthread functions cannot combine with async/coroutine/thread");
  }
  bool has_yield = stmt_has_yield(f->body);
  if (is_pthread && has_yield) {
    parser_error(p, line, "pthread function cannot use 'yield'");
  }
  if (is_thread && !has_yield) {
    /* Yield-free `thread fn` runs as a real OS pthread. */
    is_pthread = true;
    is_thread = false;
    f->is_thread = false;
  }
  f->is_pthread = is_pthread;
  return f;
}

static bool name_is_literal(Name n, const char *s) {
  return name_eq(n.s, n.len, s, (uint32_t)strlen(s));
}

static ClassDecl *parse_class_decl(Parser *p, bool is_struct) {
  Token kw = p->tok;
  advance(p);
  Token name = expect_tok(p, TK_IDENT, "class name");
  Name class_name = token_name(&name);
  expect_tok(p, TK_LBRACE, "'{'");
  Vec fields = {0};
  fields.elem = sizeof(FieldDecl);
  Vec methods = {0};
  methods.elem = sizeof(FnAst *);
  Vec init_flags = {0};
  init_flags.elem = sizeof(bool);
  while (p->tok.kind != TK_RBRACE) {
    if (p->tok.kind == TK_EOF) {
      parser_error(p, kw.line, "unterminated class body");
    }
    accept_tok(p, TK_EXPORT);
    if (p->tok.kind == TK_FN || p->tok.kind == TK_ASYNC ||
        p->tok.kind == TK_COROUTINE || p->tok.kind == TK_THREAD ||
        p->tok.kind == TK_PTHREAD) {
      FnAst *m = parse_fn_decl(p);
      bool is_init = name_is_literal(m->name, "init") ||
                     name_is_literal(m->name, "constructor") ||
                     (m->name.len == class_name.len &&
                      memcmp(m->name.s, class_name.s, class_name.len) == 0);
      vec_push(&methods, &p->arena, &m);
      vec_push(&init_flags, &p->arena, &is_init);
      continue;
    }
    if (p->tok.kind == TK_IDENT && peek_kind(p) == TK_LPAREN) {
      Name maybe = token_name(&p->tok);
      Token mname = p->tok;
      advance(p);
      FnAst *m = parse_fn_tail(p, mname.line, maybe);
      bool is_init = name_is_literal(m->name, "init") ||
                     name_is_literal(m->name, "constructor") ||
                     (m->name.len == class_name.len &&
                      memcmp(m->name.s, class_name.s, class_name.len) == 0);
      vec_push(&methods, &p->arena, &m);
      vec_push(&init_flags, &p->arena, &is_init);
      continue;
    }
    Token fname = expect_tok(p, TK_IDENT, "field name");
    TypeNode *ftype = NULL;
    if (accept_tok(p, TK_COLON)) {
      ftype = parse_type(p);
    }
    Expr *def = NULL;
    if (accept_tok(p, TK_ASSIGN)) {
      def = parse_expr(p);
    }
    FieldDecl fd;
    fd.name = token_name(&fname);
    fd.type = ftype;
    fd.init = def;
    fd.line = fname.line;
    vec_push(&fields, &p->arena, &fd);
    if (!accept_tok(p, TK_SEMI)) {
      (void)accept_tok(p, TK_COMMA);
    }
  }
  expect_tok(p, TK_RBRACE, "'}'");
  (void)accept_tok(p, TK_SEMI);
  ClassDecl *c = arena_zalloc(&p->arena, sizeof(*c), 8);
  c->name = class_name;
  c->is_struct = is_struct;
  c->fields = (FieldDecl *)fields.data;
  c->nfields = fields.len;
  c->methods = (FnAst **)methods.data;
  c->method_init = (bool *)init_flags.data;
  c->nmethods = methods.len;
  c->line = kw.line;
  return c;
}

static TypeDecl *parse_type_decl(Parser *p) {
  Token kw = expect_tok(p, TK_TYPE, "'type'");
  Token name = expect_tok(p, TK_IDENT, "type name");
  expect_tok(p, TK_ASSIGN, "'='");
  TypeNode *type = parse_type(p);
  expect_tok(p, TK_SEMI, "';'");
  TypeDecl *d = arena_zalloc(&p->arena, sizeof(*d), 8);
  d->name = token_name(&name);
  d->type = type;
  d->line = kw.line;
  return d;
}

static struct ModuleAst *parse_module(Parser *p) {
  Token kw = p->tok;
  if (kw.kind != TK_MODULE && kw.kind != TK_NAMESPACE) {
    parser_error(p, kw.line, "expected 'module' or 'namespace'");
  }
  advance(p);
  Token name = expect_tok(p, TK_IDENT, "module name");
  Vec parts = {0};
  parts.elem = sizeof(Name);
  Name first_name = token_name(&name);
  vec_push(&parts, &p->arena, &first_name);
  while (accept_tok(p, TK_DOT)) {
    Token seg = expect_tok(p, TK_IDENT, "module segment");
    Name sn = token_name(&seg);
    vec_push(&parts, &p->arena, &sn);
  }
  expect_tok(p, TK_LBRACE, "'{'");
  Vec items = {0};
  items.elem = sizeof(ModuleItem);
  while (p->tok.kind != TK_RBRACE) {
    if (p->tok.kind == TK_EOF) {
      parser_error(p, kw.line, "unterminated module");
    }
    accept_tok(p, TK_EXPORT);
    ModuleItem item;
    memset(&item, 0, sizeof(item));
    if (p->tok.kind == TK_FN || p->tok.kind == TK_ASYNC ||
        p->tok.kind == TK_COROUTINE || p->tok.kind == TK_THREAD ||
        p->tok.kind == TK_PTHREAD) {
      item.kind = MOD_FN;
      item.as.fn = parse_fn_decl(p);
    } else if (p->tok.kind == TK_MODULE || p->tok.kind == TK_NAMESPACE) {
      item.kind = MOD_MODULE;
      item.as.module = parse_module(p);
    } else if (p->tok.kind == TK_TYPE) {
      item.kind = MOD_TYPE;
      item.as.type_decl = parse_type_decl(p);
    } else if (p->tok.kind == TK_CLASS || p->tok.kind == TK_STRUCT) {
      item.kind = MOD_CLASS;
      item.as.klass = parse_class_decl(p, p->tok.kind == TK_STRUCT);
    } else {
      item.kind = MOD_STMT;
      item.as.stmt = parse_stmt(p);
    }
    vec_push(&items, &p->arena, &item);
  }
  expect_tok(p, TK_RBRACE, "'}'");
  (void)accept_tok(p, TK_SEMI);
  struct ModuleAst *m = arena_zalloc(&p->arena, sizeof(*m), 8);
  m->name = ((Name *)parts.data)[parts.len - 1u];
  m->items = (ModuleItem *)items.data;
  m->count = items.len;
  m->line = kw.line;
  for (uint32_t i = parts.len - 1u; i-- > 0;) {
    ModuleItem *wrap_item =
        arena_zalloc(&p->arena, sizeof(ModuleItem), 8);
    wrap_item->kind = MOD_MODULE;
    wrap_item->as.module = m;
    struct ModuleAst *outer = arena_zalloc(&p->arena, sizeof(*outer), 8);
    outer->name = ((Name *)parts.data)[i];
    outer->items = wrap_item;
    outer->count = 1;
    outer->line = kw.line;
    m = outer;
  }
  return m;
}

static FfiStructAst *parse_extern_struct(Parser *p, int line) {
  Token name = expect_tok(p, TK_IDENT, "extern struct name");
  expect_tok(p, TK_LBRACE, "'{'");
  Vec names = {0};
  Vec types = {0};
  names.elem = sizeof(Name);
  types.elem = sizeof(TypeNode *);
  while (p->tok.kind != TK_RBRACE) {
    if (p->tok.kind == TK_EOF) {
      parser_error(p, line, "unterminated extern struct");
    }
    if (!token_can_be_property_name(p->tok.kind)) {
      parser_error(p, p->tok.line, "C struct field name");
    }
    Token fname = p->tok;
    advance(p);
    expect_tok(p, TK_COLON, "':'");
    TypeNode *ftype = parse_type(p);
    Name fn = token_name(&fname);
    vec_push(&names, &p->arena, &fn);
    vec_push(&types, &p->arena, &ftype);
    if (!accept_tok(p, TK_SEMI)) {
      (void)accept_tok(p, TK_COMMA);
    }
  }
  expect_tok(p, TK_RBRACE, "'}'");
  (void)accept_tok(p, TK_SEMI);
  FfiStructAst *st = arena_zalloc(&p->arena, sizeof(*st), 8);
  st->name = token_name(&name);
  st->field_names = (Name *)names.data;
  st->field_types = (TypeNode **)types.data;
  st->nfields = names.len;
  st->line = line;
  return st;
}

static ExternFnAst *parse_extern_fn(Parser *p, int line, bool has_prefix_lib,
                                    Name prefix_lib) {
  expect_tok(p, TK_FN, "'fn'");
  Token name = expect_tok(p, TK_IDENT, "extern function name");
  expect_tok(p, TK_LPAREN, "'('");
  Vec params = {0};
  Vec ptypes = {0};
  params.elem = sizeof(Name);
  ptypes.elem = sizeof(TypeNode *);
  if (p->tok.kind != TK_RPAREN) {
    for (;;) {
      Token pn = expect_tok(p, TK_IDENT, "parameter name");
      expect_tok(p, TK_COLON, "':' in extern parameter");
      TypeNode *pt = parse_type(p);
      Name nm = token_name(&pn);
      vec_push(&params, &p->arena, &nm);
      vec_push(&ptypes, &p->arena, &pt);
      if (!accept_tok(p, TK_COMMA)) {
        break;
      }
      if (p->tok.kind == TK_RPAREN) {
        break;
      }
    }
  }
  expect_tok(p, TK_RPAREN, "')'");
  TypeNode *ret = NULL;
  if (accept_tok(p, TK_COLON) || accept_tok(p, TK_ARROW)) {
    ret = parse_type(p);
  }
  ExternFnAst *fn = arena_zalloc(&p->arena, sizeof(*fn), 8);
  fn->name = token_name(&name);
  fn->params = (Name *)params.data;
  fn->param_types = (TypeNode **)ptypes.data;
  fn->nparams = params.len;
  fn->ret_type = ret;
  fn->line = line;
  if (accept_tok(p, TK_FROM)) {
    if (has_prefix_lib) {
      parser_error(p, line, "extern function specifies library twice");
    }
    Token lt = expect_tok(p, TK_STR, "library name string");
    fn->lib.s = lt.s;
    fn->lib.len = lt.len;
  } else if (has_prefix_lib) {
    fn->lib = prefix_lib;
  } else {
    fn->lib.s = "";
    fn->lib.len = 0;
  }
  (void)accept_tok(p, TK_SEMI);
  return fn;
}

static AstProgram parse_program(Parser *p) {
  AstProgram ast;
  memset(&ast, 0, sizeof(ast));
  Vec fns = {0};
  Vec top = {0};
  Vec types = {0};
  Vec classes = {0};
  Vec modules = {0};
  Vec ffi_structs = {0};
  Vec extern_fns = {0};
  fns.elem = sizeof(FnAst *);
  top.elem = sizeof(Stmt *);
  types.elem = sizeof(TypeDecl *);
  classes.elem = sizeof(ClassDecl *);
  modules.elem = sizeof(Name);
  ffi_structs.elem = sizeof(FfiStructAst *);
  extern_fns.elem = sizeof(ExternFnAst *);
  advance(p);
  while (p->tok.kind != TK_EOF) {
    accept_tok(p, TK_EXPORT);
    if (p->tok.kind == TK_EXTERN) {
      int line = p->tok.line;
      advance(p);
      bool has_lib = false;
      Name lib = {NULL, 0};
      if (p->tok.kind == TK_STR) {
        Token lt = p->tok;
        advance(p);
        has_lib = true;
        lib.s = lt.s;
        lib.len = lt.len;
      }
      if (p->tok.kind == TK_STRUCT) {
        advance(p);
        if (has_lib) {
          parser_error(p, line, "extern struct cannot have a library prefix");
        }
        FfiStructAst *st = parse_extern_struct(p, line);
        vec_push(&ffi_structs, &p->arena, &st);
      } else if (p->tok.kind == TK_FN) {
        ExternFnAst *ef = parse_extern_fn(p, line, has_lib, lib);
        vec_push(&extern_fns, &p->arena, &ef);
      } else {
        parser_error(p, p->tok.line,
                     "expected 'fn' or 'struct' after 'extern'");
      }
      continue;
    }
    if (p->tok.kind == TK_IMPORT) {
      parser_error(p, p->tok.line,
                   "import is only supported when running a source file");
    }
    if (p->tok.kind == TK_FN || p->tok.kind == TK_ASYNC ||
        p->tok.kind == TK_COROUTINE || p->tok.kind == TK_THREAD ||
        p->tok.kind == TK_PTHREAD) {
      FnAst *f = parse_fn_decl(p);
      vec_push(&fns, &p->arena, &f);
    } else if (p->tok.kind == TK_TYPE) {
      TypeDecl *d = parse_type_decl(p);
      vec_push(&types, &p->arena, &d);
    } else if (p->tok.kind == TK_CLASS || p->tok.kind == TK_STRUCT) {
      ClassDecl *c = parse_class_decl(p, p->tok.kind == TK_STRUCT);
      vec_push(&classes, &p->arena, &c);
    } else if (p->tok.kind == TK_MODULE || p->tok.kind == TK_NAMESPACE) {
      struct ModuleAst *m = parse_module(p);
      Stmt *s = new_stmt(p, ST_MODULE, m->line);
      s->as.module = m;
      vec_push(&top, &p->arena, &s);
      Name mn = m->name;
      vec_push(&modules, &p->arena, &mn);
    } else {
      Stmt *s = parse_stmt(p);
      vec_push(&top, &p->arena, &s);
    }
  }
  ast.fns = (FnAst **)fns.data;
  ast.nfns = fns.len;
  ast.top = (Stmt **)top.data;
  ast.ntop = top.len;
  ast.types = (TypeDecl **)types.data;
  ast.ntypes = types.len;
  ast.classes = (ClassDecl **)classes.data;
  ast.nclasses = classes.len;
  ast.modules = (Name *)modules.data;
  ast.nmodules = modules.len;
  ast.ffi_structs = (FfiStructAst **)ffi_structs.data;
  ast.nffi_structs = ffi_structs.len;
  ast.extern_fns = (ExternFnAst **)extern_fns.data;
  ast.nextern_fns = extern_fns.len;
  return ast;
}

/* ========================================================================= */
/* Dynamic-key usage scan                                                    */
/* ========================================================================= */

typedef struct {
  Name *names;
  uint32_t count;
  uint32_t cap;
} StrVarSet;

static void sv_add(StrVarSet *sv, Name name) {
  for (uint32_t i = 0; i < sv->count; i++) {
    if (name_eq(sv->names[i].s, sv->names[i].len, name.s, name.len)) {
      return;
    }
  }
  if (sv->count == sv->cap) {
    uint32_t nc = sv->cap ? sv->cap * 2u : 8u;
    sv->names = xrealloc(sv->names, (size_t)nc * sizeof(Name));
    sv->cap = nc;
  }
  sv->names[sv->count++] = name;
}

static bool sv_has(const StrVarSet *sv, Name name) {
  for (uint32_t i = 0; i < sv->count; i++) {
    if (name_eq(sv->names[i].s, sv->names[i].len, name.s, name.len)) {
      return true;
    }
  }
  return false;
}

static bool dyn_expr(Expr *e, StrVarSet *sv);
static bool dyn_stmt(Stmt *s, StrVarSet *sv);
static bool dyn_fn(FnAst *fn);
static bool dyn_module(const struct ModuleAst *m);

static bool expr_stringish(Expr *e, StrVarSet *sv) {
  if (!e) {
    return false;
  }
  switch (e->kind) {
    case EX_STR:
      return true;
    case EX_IDENT:
      return sv && sv_has(sv, e->as.ident);
    case EX_BINARY:
      if (e->as.binary.op == BOP_ADD) {
        return expr_stringish(e->as.binary.l, sv) ||
               expr_stringish(e->as.binary.r, sv);
      }
      return false;
    case EX_CALL:
      return (e->as.call.callee.len == 3u &&
              memcmp(e->as.call.callee.s, "str", 3u) == 0);
    case EX_INDEX:
      return expr_stringish(e->as.index.base, sv);
    default:
      return false;
  }
}

static bool type_is_string_node(TypeNode *t) {
  return t && t->kind == TY_NAMED && t->name.len == 6u &&
         memcmp(t->name.s, "string", 6u) == 0;
}

static void collect_string_vars_stmt(Stmt *s, StrVarSet *sv) {
  if (!s) {
    return;
  }
  switch (s->kind) {
    case ST_LET:
      if (s->as.let.init && expr_stringish(s->as.let.init, sv)) {
        sv_add(sv, s->as.let.name);
      }
      return;
    case ST_EXPR:
      if (s->as.expr->kind == EX_ASSIGN &&
          s->as.expr->as.assign.target->kind == EX_IDENT &&
          expr_stringish(s->as.expr->as.assign.value, sv)) {
        sv_add(sv, s->as.expr->as.assign.target->as.ident);
      }
      return;
    case ST_IF:
      collect_string_vars_stmt(s->as.ifs.then_s, sv);
      collect_string_vars_stmt(s->as.ifs.else_s, sv);
      return;
    case ST_WHILE:
      collect_string_vars_stmt(s->as.whiles.body, sv);
      return;
    case ST_FOR:
      collect_string_vars_stmt(s->as.fors.init, sv);
      collect_string_vars_stmt(s->as.fors.body, sv);
      return;
    case ST_FOREACH:
      collect_string_vars_stmt(s->as.foreachs.body, sv);
      return;
    case ST_TRY:
      collect_string_vars_stmt(s->as.trys.body, sv);
      collect_string_vars_stmt(s->as.trys.catch_body, sv);
      return;
    case ST_BLOCK:
      for (uint32_t i = 0; i < s->as.block.count; i++) {
        collect_string_vars_stmt(s->as.block.stmts[i], sv);
      }
      return;
    default:
      return;
  }
}

static void collect_string_vars_module(const struct ModuleAst *m,
                                       StrVarSet *sv) {
  for (uint32_t i = 0; i < m->count; i++) {
    const ModuleItem *it = &m->items[i];
    if (it->kind == MOD_STMT) {
      collect_string_vars_stmt(it->as.stmt, sv);
    } else if (it->kind == MOD_MODULE) {
      collect_string_vars_module(it->as.module, sv);
    }
  }
}

static bool dyn_module(const struct ModuleAst *m) {
  if (!m) {
    return false;
  }
  StrVarSet sv = {0};
  collect_string_vars_module(m, &sv);
  bool found = false;
  for (uint32_t i = 0; i < m->count && !found; i++) {
    const ModuleItem *it = &m->items[i];
    if (it->kind == MOD_FN) {
      found = dyn_fn(it->as.fn);
    } else if (it->kind == MOD_MODULE) {
      found = dyn_module(it->as.module);
    } else if (it->kind == MOD_STMT) {
      found = dyn_stmt(it->as.stmt, &sv);
    } else if (it->kind == MOD_CLASS) {
      ClassDecl *c = it->as.klass;
      for (uint32_t j = 0; j < c->nfields && !found; j++) {
        found = c->fields[j].init &&
                dyn_expr(c->fields[j].init, &sv);
      }
      for (uint32_t j = 0; j < c->nmethods && !found; j++) {
        found = dyn_fn(c->methods[j]);
      }
    }
  }
  free(sv.names);
  return found;
}

static bool dyn_fn(FnAst *fn) {
  if (!fn || !fn->body) {
    return false;
  }
  StrVarSet sv = {0};
  for (uint32_t i = 0; i < fn->nparams; i++) {
    if ((fn->param_types && type_is_string_node(fn->param_types[i])) ||
        (fn->defaults && expr_stringish(fn->defaults[i], &sv))) {
      sv_add(&sv, fn->params[i]);
    }
  }
  collect_string_vars_stmt(fn->body, &sv);
  bool found = dyn_stmt(fn->body, &sv);
  free(sv.names);
  return found;
}

static bool dyn_stmt(Stmt *s, StrVarSet *sv) {
  if (!s) {
    return false;
  }
  switch (s->kind) {
    case ST_EXPR:
      return dyn_expr(s->as.expr, sv);
    case ST_LET:
      return dyn_expr(s->as.let.init, sv);
    case ST_LET_PAT:
      return dyn_expr(s->as.letpat.init, sv);
    case ST_IF:
      return dyn_expr(s->as.ifs.cond, sv) ||
             dyn_stmt(s->as.ifs.then_s, sv) ||
             dyn_stmt(s->as.ifs.else_s, sv);
    case ST_WHILE:
      return dyn_expr(s->as.whiles.cond, sv) ||
             dyn_stmt(s->as.whiles.body, sv);
    case ST_FOR:
      return dyn_stmt(s->as.fors.init, sv) ||
             dyn_expr(s->as.fors.cond, sv) ||
             dyn_expr(s->as.fors.update, sv) ||
             dyn_stmt(s->as.fors.body, sv);
    case ST_FOREACH:
      return dyn_expr(s->as.foreachs.iterable, sv) ||
             dyn_stmt(s->as.foreachs.body, sv);
    case ST_TRY:
      return dyn_stmt(s->as.trys.body, sv) ||
             dyn_stmt(s->as.trys.catch_body, sv);
    case ST_THROW:
      return dyn_expr(s->as.throws.value, sv);
    case ST_RETURN:
      return dyn_expr(s->as.ret.value, sv);
    case ST_BLOCK:
      for (uint32_t i = 0; i < s->as.block.count; i++) {
        if (dyn_stmt(s->as.block.stmts[i], sv)) {
          return true;
        }
      }
      return false;
    case ST_MODULE:
      return dyn_module(s->as.module);
    case ST_BREAK:
    case ST_CONTINUE:
      return false;
  }
  return false;
}

static bool dyn_expr(Expr *e, StrVarSet *sv) {
  if (!e) {
    return false;
  }
  switch (e->kind) {
    case EX_INDEX:
      if (expr_stringish(e->as.index.index, sv)) {
        return true;
      }
      return dyn_expr(e->as.index.base, sv) ||
             dyn_expr(e->as.index.index, sv);
    case EX_UNARY:
      return dyn_expr(e->as.unary.e, sv);
    case EX_BINARY:
      return dyn_expr(e->as.binary.l, sv) ||
             dyn_expr(e->as.binary.r, sv);
    case EX_CALL:
      for (uint32_t i = 0; i < e->aux; i++) {
        if (dyn_expr(e->as.call.args[i], sv)) return true;
      }
      return false;
    case EX_CALLV:
      if (dyn_expr(e->as.callv.callee, sv)) return true;
      for (uint32_t i = 0; i < e->as.callv.argc; i++) {
        if (dyn_expr(e->as.callv.args[i], sv)) return true;
      }
      return false;
    case EX_PROP:
      return dyn_expr(e->as.prop.base, sv);
    case EX_ARRAY:
      for (uint32_t i = 0; i < e->as.array.count; i++) {
        if (dyn_expr(e->as.array.items[i], sv)) return true;
      }
      return false;
    case EX_OBJECT:
      for (uint32_t i = 0; i < e->aux; i++) {
        if (e->as.object.key_exprs &&
            dyn_expr(e->as.object.key_exprs[i], sv)) return true;
        if (dyn_expr(e->as.object.vals[i], sv)) return true;
      }
      return false;
    case EX_ASSIGN: {
      Expr *t = e->as.assign.target;
      if (t->kind == EX_IDENT && expr_stringish(e->as.assign.value, sv)) {
        sv_add(sv, t->as.ident);
      }
      return dyn_expr(t, sv) || dyn_expr(e->as.assign.value, sv);
    }
    case EX_ASM:
      for (uint32_t i = 0; i < e->aux; i++) {
        if (dyn_expr(e->as.asm_e.args[i], sv)) return true;
      }
      return false;
    case EX_LAMBDA:
      return dyn_fn(e->as.lambda);
    case EX_SPREAD:
      return dyn_expr(e->as.spread, sv);
    case EX_AWAIT:
      return dyn_expr(e->as.await_e, sv);
    case EX_YIELD:
      return dyn_expr(e->as.yield_e, sv);
    case EX_SPAWN:
      return dyn_expr(e->as.spawn_e, sv);
    default:
      return false;
  }
}

static bool ast_uses_dynamic_object_keys(const AstProgram *ast) {
  for (uint32_t i = 0; i < ast->nfns; i++) {
    if (dyn_fn(ast->fns[i])) return true;
  }
  for (uint32_t i = 0; i < ast->nclasses; i++) {
    ClassDecl *c = ast->classes[i];
    for (uint32_t j = 0; j < c->nfields; j++) {
      if (c->fields[j].init && dyn_expr(c->fields[j].init, NULL)) {
        return true;
      }
    }
    for (uint32_t j = 0; j < c->nmethods; j++) {
      if (dyn_fn(c->methods[j])) return true;
    }
  }
  StrVarSet sv = {0};
  for (uint32_t i = 0; i < ast->ntop; i++) {
    collect_string_vars_stmt(ast->top[i], &sv);
  }
  bool found = false;
  for (uint32_t i = 0; i < ast->ntop && !found; i++) {
    found = dyn_stmt(ast->top[i], &sv);
  }
  free(sv.names);
  return found;
}

/* ========================================================================= */
/* Escape analysis + scalar replacement (AST level)                          */
/* ========================================================================= */

typedef struct {
  Arena *arena;
  Program *prog;
  uint32_t next_id;
} ScalarCtx;

typedef struct {
  Name key;
  Name gen;
} ScalarField;

static bool sc_name_eq(Name a, Name b) {
  return a.len == b.len &&
         (a.len == 0 || memcmp(a.s, b.s, a.len) == 0);
}

static bool sc_mention_pat(Pattern *p, Name v);
static bool sc_mention_expr(Expr *e, Name v);
static bool sc_mention_stmt(Stmt *s, Name v);

static bool sc_mention_fn(FnAst *fn, Name v) {
  if (!fn) {
    return false;
  }
  for (uint32_t i = 0; i < fn->nparams; i++) {
    if (sc_name_eq(fn->params[i], v)) {
      return true;
    }
    if (fn->defaults && fn->defaults[i] &&
        sc_mention_expr(fn->defaults[i], v)) {
      return true;
    }
    if (fn->param_patterns && fn->param_patterns[i] &&
        sc_mention_pat(fn->param_patterns[i], v)) {
      return true;
    }
  }
  return sc_mention_stmt(fn->body, v);
}

static bool sc_mention_pat(Pattern *p, Name v) {
  if (!p) {
    return false;
  }
  if (p->kind == PAT_IDENT) {
    if (sc_name_eq(p->as.ident, v)) {
      return true;
    }
  } else if (p->kind == PAT_ARRAY) {
    for (uint32_t i = 0; i < p->as.arr.count; i++) {
      if (sc_mention_pat(p->as.arr.items[i], v)) {
        return true;
      }
    }
  } else if (p->kind == PAT_OBJECT) {
    for (uint32_t i = 0; i < p->as.obj.count; i++) {
      if (sc_mention_pat(p->as.obj.vals[i], v)) {
        return true;
      }
    }
    if (sc_mention_pat(p->as.obj.rest, v)) {
      return true;
    }
  }
  return p->def && sc_mention_expr(p->def, v);
}

static bool sc_mention_expr(Expr *e, Name v) {
  if (!e) {
    return false;
  }
  switch (e->kind) {
    case EX_IDENT:
      return sc_name_eq(e->as.ident, v);
    case EX_CALL:
      if (sc_name_eq(e->as.call.callee, v)) {
        return true;
      }
      for (uint32_t i = 0; i < e->aux; i++) {
        if (sc_mention_expr(e->as.call.args[i], v)) {
          return true;
        }
      }
      return false;
    case EX_CALLV:
      if (sc_mention_expr(e->as.callv.callee, v)) {
        return true;
      }
      for (uint32_t i = 0; i < e->as.callv.argc; i++) {
        if (sc_mention_expr(e->as.callv.args[i], v)) {
          return true;
        }
      }
      return false;
    case EX_UNARY:
      return sc_mention_expr(e->as.unary.e, v);
    case EX_BINARY:
      return sc_mention_expr(e->as.binary.l, v) ||
             sc_mention_expr(e->as.binary.r, v);
    case EX_INDEX:
      return sc_mention_expr(e->as.index.base, v) ||
             sc_mention_expr(e->as.index.index, v);
    case EX_PROP:
      return sc_mention_expr(e->as.prop.base, v);
    case EX_ARRAY:
      for (uint32_t i = 0; i < e->as.array.count; i++) {
        if (sc_mention_expr(e->as.array.items[i], v)) {
          return true;
        }
      }
      return false;
    case EX_OBJECT:
      for (uint32_t i = 0; i < e->aux; i++) {
        if (sc_mention_expr(e->as.object.vals[i], v)) {
          return true;
        }
        if (e->as.object.key_exprs && e->as.object.key_exprs[i] &&
            sc_mention_expr(e->as.object.key_exprs[i], v)) {
          return true;
        }
      }
      return false;
    case EX_ASSIGN:
      return sc_mention_expr(e->as.assign.target, v) ||
             sc_mention_expr(e->as.assign.value, v);
    case EX_ASM:
      for (uint32_t i = 0; i < e->aux; i++) {
        if (sc_mention_expr(e->as.asm_e.args[i], v)) {
          return true;
        }
      }
      return false;
    case EX_LAMBDA:
      return sc_mention_fn(e->as.lambda, v);
    case EX_SPREAD:
      return sc_mention_expr(e->as.spread, v);
    case EX_SPAWN:
      return sc_mention_expr(e->as.spawn_e, v);
    case EX_AWAIT:
      return sc_mention_expr(e->as.await_e, v);
    case EX_YIELD:
      return sc_mention_expr(e->as.yield_e, v);
    case EX_INT:
    case EX_FLOAT:
    case EX_BOOL:
    case EX_NIL:
    case EX_STR:
    case EX_REGEX:
      return false;
  }
  return false;
}

static bool sc_mention_stmt(Stmt *s, Name v) {
  if (!s) {
    return false;
  }
  switch (s->kind) {
    case ST_EXPR:
      return sc_mention_expr(s->as.expr, v);
    case ST_LET:
      return sc_name_eq(s->as.let.name, v) ||
             sc_mention_expr(s->as.let.init, v);
    case ST_LET_PAT:
      return sc_mention_pat(s->as.letpat.pat, v) ||
             sc_mention_expr(s->as.letpat.init, v);
    case ST_IF:
      return sc_mention_expr(s->as.ifs.cond, v) ||
             sc_mention_stmt(s->as.ifs.then_s, v) ||
             sc_mention_stmt(s->as.ifs.else_s, v);
    case ST_WHILE:
      return sc_mention_expr(s->as.whiles.cond, v) ||
             sc_mention_stmt(s->as.whiles.body, v);
    case ST_FOR:
      return sc_mention_stmt(s->as.fors.init, v) ||
             sc_mention_expr(s->as.fors.cond, v) ||
             sc_mention_expr(s->as.fors.update, v) ||
             sc_mention_stmt(s->as.fors.body, v);
    case ST_FOREACH:
      return sc_name_eq(s->as.foreachs.var, v) ||
             sc_mention_expr(s->as.foreachs.iterable, v) ||
             sc_mention_stmt(s->as.foreachs.body, v);
    case ST_TRY:
      return ((s->flags & ST_F_HAS_VAR) && sc_name_eq(s->as.trys.var, v)) ||
             sc_mention_stmt(s->as.trys.body, v) ||
             sc_mention_stmt(s->as.trys.catch_body, v);
    case ST_THROW:
      return sc_mention_expr(s->as.throws.value, v);
    case ST_RETURN:
      return sc_mention_expr(s->as.ret.value, v);
    case ST_BLOCK:
      for (uint32_t i = 0; i < s->as.block.count; i++) {
        if (sc_mention_stmt(s->as.block.stmts[i], v)) {
          return true;
        }
      }
      return false;
    case ST_BREAK:
    case ST_CONTINUE:
    case ST_MODULE:
      return false;
  }
  return false;
}

static int sc_field_index(Expr *prop, ScalarField *fields, uint32_t nf) {
  for (uint32_t i = 0; i < nf; i++) {
    if (sc_name_eq(prop->as.prop.prop, fields[i].key)) {
      return (int)i;
    }
  }
  return -1;
}

static void sc_check_expr(Expr *e, Name v, ScalarField *fields, uint32_t nf,
                          bool callee, bool *ok);

static void sc_check_pat_defaults(Pattern *p, Name v, bool *ok) {
  if (!p || !*ok) {
    return;
  }
  if (p->def && sc_mention_expr(p->def, v)) {
    *ok = false;
    return;
  }
  if (p->kind == PAT_ARRAY) {
    for (uint32_t i = 0; i < p->as.arr.count; i++) {
      sc_check_pat_defaults(p->as.arr.items[i], v, ok);
    }
  } else if (p->kind == PAT_OBJECT) {
    for (uint32_t i = 0; i < p->as.obj.count; i++) {
      sc_check_pat_defaults(p->as.obj.vals[i], v, ok);
    }
    sc_check_pat_defaults(p->as.obj.rest, v, ok);
  }
}

static bool sc_pat_declares(Pattern *p, Name v) {
  if (!p) {
    return false;
  }
  if (p->kind == PAT_IDENT) {
    return sc_name_eq(p->as.ident, v);
  }
  if (p->kind == PAT_ARRAY) {
    for (uint32_t i = 0; i < p->as.arr.count; i++) {
      if (sc_pat_declares(p->as.arr.items[i], v)) {
        return true;
      }
    }
  } else if (p->kind == PAT_OBJECT) {
    for (uint32_t i = 0; i < p->as.obj.count; i++) {
      if (sc_pat_declares(p->as.obj.vals[i], v)) {
        return true;
      }
    }
    if (sc_pat_declares(p->as.obj.rest, v)) {
      return true;
    }
  }
  return false;
}

static void sc_check_expr(Expr *e, Name v, ScalarField *fields, uint32_t nf,
                          bool callee, bool *ok) {
  if (!e || !*ok) {
    return;
  }
  switch (e->kind) {
    case EX_IDENT:
      if (sc_name_eq(e->as.ident, v)) {
        *ok = false;
      }
      return;
    case EX_CALL:
      if (sc_name_eq(e->as.call.callee, v)) {
        *ok = false;
        return;
      }
      for (uint32_t i = 0; i < e->aux && *ok; i++) {
        sc_check_expr(e->as.call.args[i], v, fields, nf, false, ok);
      }
      return;
    case EX_CALLV:
      sc_check_expr(e->as.callv.callee, v, fields, nf, true, ok);
      for (uint32_t i = 0; i < e->as.callv.argc && *ok; i++) {
        sc_check_expr(e->as.callv.args[i], v, fields, nf, false, ok);
      }
      return;
    case EX_UNARY:
      sc_check_expr(e->as.unary.e, v, fields, nf, false, ok);
      return;
    case EX_BINARY:
      sc_check_expr(e->as.binary.l, v, fields, nf, false, ok);
      sc_check_expr(e->as.binary.r, v, fields, nf, false, ok);
      return;
    case EX_INDEX:
      sc_check_expr(e->as.index.base, v, fields, nf, false, ok);
      sc_check_expr(e->as.index.index, v, fields, nf, false, ok);
      return;
    case EX_PROP:
      if (e->as.prop.base && e->as.prop.base->kind == EX_IDENT &&
          sc_name_eq(e->as.prop.base->as.ident, v)) {
        if (callee || sc_field_index(e, fields, nf) < 0) {
          *ok = false;
        }
        return;
      }
      sc_check_expr(e->as.prop.base, v, fields, nf, false, ok);
      return;
    case EX_ARRAY:
      for (uint32_t i = 0; i < e->as.array.count && *ok; i++) {
        sc_check_expr(e->as.array.items[i], v, fields, nf, false, ok);
      }
      return;
    case EX_OBJECT:
      for (uint32_t i = 0; i < e->aux && *ok; i++) {
        sc_check_expr(e->as.object.vals[i], v, fields, nf, false, ok);
        if (e->as.object.key_exprs && e->as.object.key_exprs[i]) {
          sc_check_expr(e->as.object.key_exprs[i], v, fields, nf, false, ok);
        }
      }
      return;
    case EX_ASSIGN: {
      Expr *t = e->as.assign.target;
      if (t && t->kind == EX_PROP && t->as.prop.base &&
          t->as.prop.base->kind == EX_IDENT &&
          sc_name_eq(t->as.prop.base->as.ident, v)) {
        if (callee || sc_field_index(t, fields, nf) < 0) {
          *ok = false;
        }
      } else if (t && t->kind == EX_IDENT &&
                 sc_name_eq(t->as.ident, v)) {
        *ok = false;
      } else {
        sc_check_expr(t, v, fields, nf, false, ok);
      }
      sc_check_expr(e->as.assign.value, v, fields, nf, false, ok);
      return;
    }
    case EX_ASM:
      for (uint32_t i = 0; i < e->aux && *ok; i++) {
        sc_check_expr(e->as.asm_e.args[i], v, fields, nf, false, ok);
      }
      return;
    case EX_LAMBDA:
      if (sc_mention_fn(e->as.lambda, v)) {
        *ok = false;
      }
      return;
    case EX_SPREAD:
      sc_check_expr(e->as.spread, v, fields, nf, false, ok);
      return;
    case EX_SPAWN:
      sc_check_expr(e->as.spawn_e, v, fields, nf, false, ok);
      return;
    case EX_AWAIT:
      sc_check_expr(e->as.await_e, v, fields, nf, false, ok);
      return;
    case EX_YIELD:
      sc_check_expr(e->as.yield_e, v, fields, nf, false, ok);
      return;
    case EX_INT:
    case EX_FLOAT:
    case EX_BOOL:
    case EX_NIL:
    case EX_STR:
    case EX_REGEX:
      return;
  }
}

static void sc_check_stmt(Stmt *s, Name v, ScalarField *fields, uint32_t nf,
                          Stmt *decl, bool *ok) {
  if (!s || !*ok) {
    return;
  }
  switch (s->kind) {
    case ST_EXPR:
      sc_check_expr(s->as.expr, v, fields, nf, false, ok);
      return;
    case ST_LET:
      if (s != decl && sc_name_eq(s->as.let.name, v)) {
        *ok = false;
        return;
      }
      if (s != decl) {
        sc_check_expr(s->as.let.init, v, fields, nf, false, ok);
      }
      return;
    case ST_LET_PAT:
      if (sc_pat_declares(s->as.letpat.pat, v)) {
        *ok = false;
        return;
      }
      sc_check_pat_defaults(s->as.letpat.pat, v, ok);
      sc_check_expr(s->as.letpat.init, v, fields, nf, false, ok);
      return;
    case ST_IF:
      sc_check_expr(s->as.ifs.cond, v, fields, nf, false, ok);
      sc_check_stmt(s->as.ifs.then_s, v, fields, nf, decl, ok);
      sc_check_stmt(s->as.ifs.else_s, v, fields, nf, decl, ok);
      return;
    case ST_WHILE:
      sc_check_expr(s->as.whiles.cond, v, fields, nf, false, ok);
      sc_check_stmt(s->as.whiles.body, v, fields, nf, decl, ok);
      return;
    case ST_FOR:
      sc_check_stmt(s->as.fors.init, v, fields, nf, decl, ok);
      sc_check_expr(s->as.fors.cond, v, fields, nf, false, ok);
      sc_check_expr(s->as.fors.update, v, fields, nf, false, ok);
      sc_check_stmt(s->as.fors.body, v, fields, nf, decl, ok);
      return;
    case ST_FOREACH:
      if (sc_name_eq(s->as.foreachs.var, v)) {
        *ok = false;
        return;
      }
      sc_check_expr(s->as.foreachs.iterable, v, fields, nf, false, ok);
      sc_check_stmt(s->as.foreachs.body, v, fields, nf, decl, ok);
      return;
    case ST_TRY:
      if ((s->flags & ST_F_HAS_VAR) && sc_name_eq(s->as.trys.var, v)) {
        *ok = false;
        return;
      }
      sc_check_stmt(s->as.trys.body, v, fields, nf, decl, ok);
      sc_check_stmt(s->as.trys.catch_body, v, fields, nf, decl, ok);
      return;
    case ST_THROW:
      sc_check_expr(s->as.throws.value, v, fields, nf, false, ok);
      return;
    case ST_RETURN:
      sc_check_expr(s->as.ret.value, v, fields, nf, false, ok);
      return;
    case ST_BLOCK:
      for (uint32_t i = 0; i < s->as.block.count && *ok; i++) {
        sc_check_stmt(s->as.block.stmts[i], v, fields, nf, decl, ok);
      }
      return;
    case ST_BREAK:
    case ST_CONTINUE:
    case ST_MODULE:
      return;
  }
}

static void sc_rewrite_expr(Expr *e, Name v, ScalarField *fields,
                            uint32_t nf);

static void sc_rewrite_stmt(Stmt *s, Name v, ScalarField *fields,
                            uint32_t nf) {
  if (!s) {
    return;
  }
  switch (s->kind) {
    case ST_EXPR:
      sc_rewrite_expr(s->as.expr, v, fields, nf);
      return;
    case ST_LET:
      sc_rewrite_expr(s->as.let.init, v, fields, nf);
      return;
    case ST_LET_PAT:
      sc_rewrite_expr(s->as.letpat.init, v, fields, nf);
      return;
    case ST_IF:
      sc_rewrite_expr(s->as.ifs.cond, v, fields, nf);
      sc_rewrite_stmt(s->as.ifs.then_s, v, fields, nf);
      sc_rewrite_stmt(s->as.ifs.else_s, v, fields, nf);
      return;
    case ST_WHILE:
      sc_rewrite_expr(s->as.whiles.cond, v, fields, nf);
      sc_rewrite_stmt(s->as.whiles.body, v, fields, nf);
      return;
    case ST_FOR:
      sc_rewrite_stmt(s->as.fors.init, v, fields, nf);
      sc_rewrite_expr(s->as.fors.cond, v, fields, nf);
      sc_rewrite_expr(s->as.fors.update, v, fields, nf);
      sc_rewrite_stmt(s->as.fors.body, v, fields, nf);
      return;
    case ST_FOREACH:
      sc_rewrite_expr(s->as.foreachs.iterable, v, fields, nf);
      sc_rewrite_stmt(s->as.foreachs.body, v, fields, nf);
      return;
    case ST_TRY:
      sc_rewrite_stmt(s->as.trys.body, v, fields, nf);
      sc_rewrite_stmt(s->as.trys.catch_body, v, fields, nf);
      return;
    case ST_THROW:
      sc_rewrite_expr(s->as.throws.value, v, fields, nf);
      return;
    case ST_RETURN:
      sc_rewrite_expr(s->as.ret.value, v, fields, nf);
      return;
    case ST_BLOCK:
      for (uint32_t i = 0; i < s->as.block.count; i++) {
        sc_rewrite_stmt(s->as.block.stmts[i], v, fields, nf);
      }
      return;
    case ST_BREAK:
    case ST_CONTINUE:
    case ST_MODULE:
      return;
  }
}

static void sc_rewrite_expr(Expr *e, Name v, ScalarField *fields,
                            uint32_t nf) {
  if (!e) {
    return;
  }
  switch (e->kind) {
    case EX_IDENT:
      return;
    case EX_CALL:
      for (uint32_t i = 0; i < e->aux; i++) {
        sc_rewrite_expr(e->as.call.args[i], v, fields, nf);
      }
      return;
    case EX_CALLV:
      sc_rewrite_expr(e->as.callv.callee, v, fields, nf);
      for (uint32_t i = 0; i < e->as.callv.argc; i++) {
        sc_rewrite_expr(e->as.callv.args[i], v, fields, nf);
      }
      return;
    case EX_UNARY:
      sc_rewrite_expr(e->as.unary.e, v, fields, nf);
      return;
    case EX_BINARY:
      sc_rewrite_expr(e->as.binary.l, v, fields, nf);
      sc_rewrite_expr(e->as.binary.r, v, fields, nf);
      return;
    case EX_INDEX:
      sc_rewrite_expr(e->as.index.base, v, fields, nf);
      sc_rewrite_expr(e->as.index.index, v, fields, nf);
      return;
    case EX_PROP:
      if (e->as.prop.base && e->as.prop.base->kind == EX_IDENT &&
          sc_name_eq(e->as.prop.base->as.ident, v)) {
        int idx = sc_field_index(e, fields, nf);
        if (idx >= 0) {
          e->kind = EX_IDENT;
          e->as.ident = fields[idx].gen;
        }
        return;
      }
      sc_rewrite_expr(e->as.prop.base, v, fields, nf);
      return;
    case EX_ARRAY:
      for (uint32_t i = 0; i < e->as.array.count; i++) {
        sc_rewrite_expr(e->as.array.items[i], v, fields, nf);
      }
      return;
    case EX_OBJECT:
      for (uint32_t i = 0; i < e->aux; i++) {
        sc_rewrite_expr(e->as.object.vals[i], v, fields, nf);
        if (e->as.object.key_exprs && e->as.object.key_exprs[i]) {
          sc_rewrite_expr(e->as.object.key_exprs[i], v, fields, nf);
        }
      }
      return;
    case EX_ASSIGN: {
      Expr *t = e->as.assign.target;
      if (t && t->kind == EX_PROP && t->as.prop.base &&
          t->as.prop.base->kind == EX_IDENT &&
          sc_name_eq(t->as.prop.base->as.ident, v)) {
        int idx = sc_field_index(t, fields, nf);
        if (idx >= 0) {
          t->kind = EX_IDENT;
          t->as.ident = fields[idx].gen;
        }
      } else {
        sc_rewrite_expr(t, v, fields, nf);
      }
      sc_rewrite_expr(e->as.assign.value, v, fields, nf);
      return;
    }
    case EX_ASM:
      for (uint32_t i = 0; i < e->aux; i++) {
        sc_rewrite_expr(e->as.asm_e.args[i], v, fields, nf);
      }
      return;
    case EX_LAMBDA:
      return;
    case EX_SPREAD:
      sc_rewrite_expr(e->as.spread, v, fields, nf);
      return;
    case EX_SPAWN:
      sc_rewrite_expr(e->as.spawn_e, v, fields, nf);
      return;
    case EX_AWAIT:
      sc_rewrite_expr(e->as.await_e, v, fields, nf);
      return;
    case EX_YIELD:
      sc_rewrite_expr(e->as.yield_e, v, fields, nf);
      return;
    case EX_INT:
    case EX_FLOAT:
    case EX_BOOL:
    case EX_NIL:
    case EX_STR:
    case EX_REGEX:
      return;
  }
}

static bool sc_try_scalarize(ScalarCtx *sc, FnAst *fn, Stmt *root_body,
                             Stmt *decl, Stmt ***gens_out,
                             uint32_t *ngens_out) {
  if (decl->kind != ST_LET || decl->as.let.type != NULL ||
      !decl->as.let.init || decl->as.let.init->kind != EX_OBJECT) {
    return false;
  }
  Expr *obj = decl->as.let.init;
  uint32_t nf = obj->aux;
  if (nf == 0 || nf > 127u) {
    return false;
  }
  Name v = decl->as.let.name;
  for (uint32_t i = 0; i < nf; i++) {
    Expr *val = obj->as.object.vals[i];
    if (!val || val->kind == EX_SPREAD) {
      return false;
    }
    if (obj->as.object.key_exprs && obj->as.object.key_exprs[i]) {
      return false;
    }
    if (sc_mention_expr(val, v)) {
      return false;
    }
  }
  if (fn) {
    for (uint32_t i = 0; i < fn->nparams; i++) {
      if (sc_name_eq(fn->params[i], v)) {
        return false;
      }
    }
  }
  ScalarField fields[127];
  memset(fields, 0, sizeof(fields));
  for (uint32_t i = 0; i < nf; i++) {
    fields[i].key = obj->as.object.keys[i];
    for (uint32_t j = 0; j < i; j++) {
      if (sc_name_eq(fields[j].key, fields[i].key)) {
        return false;
      }
    }
  }
  bool ok = true;
  sc_check_stmt(root_body, v, fields, nf, decl, &ok);
  if (!ok) {
    return false;
  }
  for (uint32_t i = 0; i < nf; i++) {
    char buf[48];
    int len = snprintf(buf, sizeof(buf), "$sc%u",
                       sc->next_id++);
    char *saved = arena_alloc(sc->arena, (size_t)len + 1u, 1);
    memcpy(saved, buf, (size_t)len + 1u);
    fields[i].gen.s = saved;
    fields[i].gen.len = (uint32_t)len;
  }
  sc_rewrite_stmt(root_body, v, fields, nf);
  Stmt **gens = arena_alloc(sc->arena, (size_t)nf * sizeof(Stmt *), 8);
  for (uint32_t i = 0; i < nf; i++) {
    Stmt *ns = arena_zalloc(sc->arena, sizeof(*ns), 8);
    ns->kind = ST_LET;
    ns->line = decl->line;
    ns->as.let.name = fields[i].gen;
    ns->as.let.init = obj->as.object.vals[i];
    ns->as.let.type = NULL;
    gens[i] = ns;
  }
  sc->prog->scalarized_objects++;
  *gens_out = gens;
  *ngens_out = nf;
  return true;
}

static void sc_transform_expr_lambdas(ScalarCtx *sc, Expr *e);
static void sc_transform_stmt_children(ScalarCtx *sc, Stmt *root,
                                       FnAst *fn, Stmt *s);

static void sc_scalarize_fn(ScalarCtx *sc, FnAst *fn);

static void sc_transform_list(ScalarCtx *sc, Stmt *root, FnAst *fn,
                              Stmt ***arr_io, uint32_t *count_io) {
  Stmt **in = *arr_io;
  uint32_t n = *count_io;
  if (!in || n == 0) {
    return;
  }
  uint32_t cap = n + 8u;
  Stmt **out = malloc((size_t)cap * sizeof(Stmt *));
  if (!out) {
    return;
  }
  uint32_t on = 0;
  for (uint32_t i = 0; i < n; i++) {
    Stmt *s = in[i];
    if (s->kind == ST_LET) {
      Stmt **gens = NULL;
      uint32_t ng = 0;
      if (sc_try_scalarize(sc, fn, root, s, &gens, &ng)) {
        if (on + ng > cap) {
          uint32_t nc = cap * 2u;
          while (nc < on + ng) {
            nc *= 2u;
          }
          Stmt **np = realloc(out, (size_t)nc * sizeof(Stmt *));
          if (!np) {
            free(out);
            return;
          }
          out = np;
          cap = nc;
        }
        for (uint32_t k = 0; k < ng; k++) {
          out[on++] = gens[k];
        }
        continue;
      }
    }
    if (on == cap) {
      uint32_t nc = cap * 2u;
      Stmt **np = realloc(out, (size_t)nc * sizeof(Stmt *));
      if (!np) {
        free(out);
        return;
      }
      out = np;
      cap = nc;
    }
    out[on++] = s;
    sc_transform_stmt_children(sc, root, fn, s);
  }
  Stmt **arena_stmts =
      arena_alloc(sc->arena, (size_t)on * sizeof(Stmt *), 8);
  memcpy(arena_stmts, out, (size_t)on * sizeof(Stmt *));
  free(out);
  *arr_io = arena_stmts;
  *count_io = on;
}

static void sc_transform_expr_lambdas(ScalarCtx *sc, Expr *e) {
  if (!e) {
    return;
  }
  switch (e->kind) {
    case EX_IDENT:
    case EX_INT:
    case EX_FLOAT:
    case EX_BOOL:
    case EX_NIL:
    case EX_STR:
    case EX_REGEX:
      return;
    case EX_CALL:
      for (uint32_t i = 0; i < e->aux; i++) {
        sc_transform_expr_lambdas(sc, e->as.call.args[i]);
      }
      return;
    case EX_CALLV:
      sc_transform_expr_lambdas(sc, e->as.callv.callee);
      for (uint32_t i = 0; i < e->as.callv.argc; i++) {
        sc_transform_expr_lambdas(sc, e->as.callv.args[i]);
      }
      return;
    case EX_UNARY:
      sc_transform_expr_lambdas(sc, e->as.unary.e);
      return;
    case EX_BINARY:
      sc_transform_expr_lambdas(sc, e->as.binary.l);
      sc_transform_expr_lambdas(sc, e->as.binary.r);
      return;
    case EX_INDEX:
      sc_transform_expr_lambdas(sc, e->as.index.base);
      sc_transform_expr_lambdas(sc, e->as.index.index);
      return;
    case EX_PROP:
      sc_transform_expr_lambdas(sc, e->as.prop.base);
      return;
    case EX_ARRAY:
      for (uint32_t i = 0; i < e->as.array.count; i++) {
        sc_transform_expr_lambdas(sc, e->as.array.items[i]);
      }
      return;
    case EX_OBJECT:
      for (uint32_t i = 0; i < e->aux; i++) {
        sc_transform_expr_lambdas(sc, e->as.object.vals[i]);
        if (e->as.object.key_exprs && e->as.object.key_exprs[i]) {
          sc_transform_expr_lambdas(sc, e->as.object.key_exprs[i]);
        }
      }
      return;
    case EX_ASSIGN:
      sc_transform_expr_lambdas(sc, e->as.assign.target);
      sc_transform_expr_lambdas(sc, e->as.assign.value);
      return;
    case EX_ASM:
      for (uint32_t i = 0; i < e->aux; i++) {
        sc_transform_expr_lambdas(sc, e->as.asm_e.args[i]);
      }
      return;
    case EX_LAMBDA:
      sc_scalarize_fn(sc, e->as.lambda);
      return;
    case EX_SPREAD:
      sc_transform_expr_lambdas(sc, e->as.spread);
      return;
    case EX_SPAWN:
      sc_transform_expr_lambdas(sc, e->as.spawn_e);
      return;
    case EX_AWAIT:
      sc_transform_expr_lambdas(sc, e->as.await_e);
      return;
    case EX_YIELD:
      sc_transform_expr_lambdas(sc, e->as.yield_e);
      return;
  }
}

static void sc_transform_stmt_children(ScalarCtx *sc, Stmt *root,
                                       FnAst *fn, Stmt *s) {
  (void)fn;
  switch (s->kind) {
    case ST_EXPR:
      sc_transform_expr_lambdas(sc, s->as.expr);
      return;
    case ST_LET:
      sc_transform_expr_lambdas(sc, s->as.let.init);
      return;
    case ST_LET_PAT:
      sc_transform_expr_lambdas(sc, s->as.letpat.init);
      return;
    case ST_IF:
      sc_transform_expr_lambdas(sc, s->as.ifs.cond);
      if (s->as.ifs.then_s && s->as.ifs.then_s->kind == ST_BLOCK) {
        Stmt *b = s->as.ifs.then_s;
        sc_transform_list(sc, root, fn, &b->as.block.stmts,
                          &b->as.block.count);
      }
      if (s->as.ifs.else_s && s->as.ifs.else_s->kind == ST_BLOCK) {
        Stmt *b = s->as.ifs.else_s;
        sc_transform_list(sc, root, fn, &b->as.block.stmts,
                          &b->as.block.count);
      }
      return;
    case ST_WHILE:
      sc_transform_expr_lambdas(sc, s->as.whiles.cond);
      if (s->as.whiles.body && s->as.whiles.body->kind == ST_BLOCK) {
        Stmt *b = s->as.whiles.body;
        sc_transform_list(sc, root, fn, &b->as.block.stmts,
                          &b->as.block.count);
      }
      return;
    case ST_FOR:
      sc_transform_expr_lambdas(sc, s->as.fors.cond);
      sc_transform_expr_lambdas(sc, s->as.fors.update);
      if (s->as.fors.body && s->as.fors.body->kind == ST_BLOCK) {
        Stmt *b = s->as.fors.body;
        sc_transform_list(sc, root, fn, &b->as.block.stmts,
                          &b->as.block.count);
      }
      return;
    case ST_FOREACH:
      sc_transform_expr_lambdas(sc, s->as.foreachs.iterable);
      if (s->as.foreachs.body && s->as.foreachs.body->kind == ST_BLOCK) {
        Stmt *b = s->as.foreachs.body;
        sc_transform_list(sc, root, fn, &b->as.block.stmts,
                          &b->as.block.count);
      }
      return;
    case ST_TRY:
      if (s->as.trys.body && s->as.trys.body->kind == ST_BLOCK) {
        Stmt *b = s->as.trys.body;
        sc_transform_list(sc, root, fn, &b->as.block.stmts,
                          &b->as.block.count);
      }
      if (s->as.trys.catch_body &&
          s->as.trys.catch_body->kind == ST_BLOCK) {
        Stmt *b = s->as.trys.catch_body;
        sc_transform_list(sc, root, fn, &b->as.block.stmts,
                          &b->as.block.count);
      }
      return;
    case ST_THROW:
      sc_transform_expr_lambdas(sc, s->as.throws.value);
      return;
    case ST_RETURN:
      sc_transform_expr_lambdas(sc, s->as.ret.value);
      return;
    case ST_BLOCK: {
      Stmt *b = s;
      sc_transform_list(sc, root, fn, &b->as.block.stmts,
                        &b->as.block.count);
      return;
    }
    case ST_BREAK:
    case ST_CONTINUE:
    case ST_MODULE:
      return;
  }
}

static void sc_scalarize_fn(ScalarCtx *sc, FnAst *fn) {
  if (!fn || !fn->body) {
    return;
  }
  if (fn->body->kind == ST_BLOCK) {
    Stmt *root = fn->body;
    sc_transform_list(sc, root, fn, &root->as.block.stmts,
                      &root->as.block.count);
  }
}

static void sc_scalarize_ast(ScalarCtx *sc, AstProgram *ast) {
  for (uint32_t i = 0; i < ast->nfns; i++) {
    sc_scalarize_fn(sc, ast->fns[i]);
  }
  for (uint32_t i = 0; i < ast->nclasses; i++) {
    ClassDecl *c = ast->classes[i];
    for (uint32_t j = 0; j < c->nmethods; j++) {
      sc_scalarize_fn(sc, c->methods[j]);
    }
  }
  Stmt top;
  memset(&top, 0, sizeof(top));
  top.kind = ST_BLOCK;
  top.line = 1;
  top.as.block.stmts = ast->top;
  top.as.block.count = ast->ntop;
  FnAst top_fn;
  memset(&top_fn, 0, sizeof(top_fn));
  top_fn.body = &top;
  sc_transform_list(sc, &top, &top_fn, &top.as.block.stmts,
                    &top.as.block.count);
  ast->top = top.as.block.stmts;
  ast->ntop = top.as.block.count;
}

/* ========================================================================= */
/* Compiler                                                                  */
/* ========================================================================= */

typedef struct {
  Program *p;
  char *err;
  size_t errcap;
  jmp_buf jb;
  struct PendingLambda *lambdas;
  uint32_t nlambdas;
  uint32_t cap_lambdas;
  TypeDecl **types;
  uint32_t ntypes;
  Name *modules;
  uint32_t nmodules;
  struct ClassInfo *classes;
  uint32_t nclasses;
  uint32_t cap_classes;
  Name *ffi_types;
  uint32_t nffi_types;
  bool dynamic_objects;
} CC;

typedef struct PendingLambda {
  uint32_t fid;
  FnAst *ast;
  Name *caps;
  uint32_t ncap;
  bool in_module;
  Name module_name;
  FnAst *owned_ast;
  Name *owned_params;
} PendingLambda;

typedef struct ClassInfo {
  ClassDecl *decl;
  uint32_t ctor_fid;
  bool in_module;
  Name module_name;
} ClassInfo;

static void cerror(CC *cc, int line, const char *fmt, ...)
    __attribute__((noreturn, format(printf, 3, 4)));

static void cerror(CC *cc, int line, const char *fmt, ...) {
  char msg[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  snprintf(cc->err, cc->errcap, "line %d: %s", line, msg);
  longjmp(cc->jb, 1);
}

static void *prog_grow(CC *cc, void *ptr, uint32_t *cap, uint32_t need,
                       size_t elem, int line) {
  if (need <= *cap) {
    return ptr;
  }
  uint32_t nc = *cap ? *cap : 16;
  while (nc < need) {
    if (nc > UINT32_MAX / 2u) {
      cerror(cc, line, "program is too large");
    }
    nc *= 2u;
  }
  void *np = realloc(ptr, (size_t)nc * elem);
  if (!np) {
    cerror(cc, line, "out of memory while compiling");
  }
  *cap = nc;
  return np;
}

static uint32_t add_name_blob(CC *cc, const char *s, uint32_t len, int line) {
  Program *p = cc->p;
  uint32_t off = p->names_len;
  uint64_t need = (uint64_t)p->names_len + len;
  if (need > UINT32_MAX) {
    cerror(cc, line, "too many names");
  }
  p->names = prog_grow(cc, p->names, &p->names_cap, (uint32_t)need, 1, line);
  if (len) {
    memcpy(p->names + off, s, len);
  }
  p->names_len = (uint32_t)need;
  return off;
}

static int find_func(CC *cc, const char *s, uint32_t len) {
  Program *p = cc->p;
  for (uint32_t i = 0; i < p->nfuncs; i++) {
    TjFunc *f = &p->funcs[i];
    if (name_eq(p->names + f->name_off, f->name_len, s, len)) {
      return (int)i;
    }
  }
  return -1;
}

static uint16_t add_key(CC *cc, Name name, int line) {
  Program *p = cc->p;
  for (uint32_t i = 0; i < p->nkeys; i++) {
    TjKey *k = &p->keys[i];
    if (name_eq(p->names + k->off, k->len, name.s, name.len)) {
      return (uint16_t)i;
    }
  }
  if (p->nkeys >= 65534u) {
    cerror(cc, line, "too many distinct object keys");
  }
  uint32_t off = add_name_blob(cc, name.s, name.len, line);
  p->keys = prog_grow(cc, p->keys, &p->key_cap, p->nkeys + 1u,
                      sizeof(TjKey), line);
  p->keys[p->nkeys].off = off;
  p->keys[p->nkeys].len = name.len;
  return (uint16_t)p->nkeys++;
}

/* ========================================================================= */
/* C FFI declarations: layout and synthetic function registration            */
/* ========================================================================= */

static uint32_t ffi_align_up(uint32_t value, uint32_t align) {
  if (align <= 1u) {
    return value;
  }
  return (value + align - 1u) & ~(align - 1u);
}

static bool ffi_scalar_type_code(Name name, uint16_t *out) {
  static const struct {
    const char *name;
    uint16_t code;
  } types[] = {
      {"void", TJ_FFI_VOID},       {"nil", TJ_FFI_VOID},
      {"i8", TJ_FFI_I8},           {"int8", TJ_FFI_I8},
      {"char", TJ_FFI_I8},         {"i16", TJ_FFI_I16},
      {"int16", TJ_FFI_I16},       {"i32", TJ_FFI_I32},
      {"int", TJ_FFI_I32},         {"int32", TJ_FFI_I32},
      {"i64", TJ_FFI_I64},         {"int64", TJ_FFI_I64},
      {"isize", TJ_FFI_I64},       {"u8", TJ_FFI_U8},
      {"uint8", TJ_FFI_U8},        {"u16", TJ_FFI_U16},
      {"uint16", TJ_FFI_U16},      {"u32", TJ_FFI_U32},
      {"uint", TJ_FFI_U32},        {"uint32", TJ_FFI_U32},
      {"u64", TJ_FFI_U64},         {"uint64", TJ_FFI_U64},
      {"usize", TJ_FFI_U64},       {"f32", TJ_FFI_F32},
      {"float", TJ_FFI_F32},       {"f64", TJ_FFI_F64},
      {"double", TJ_FFI_F64},      {"ptr", TJ_FFI_PTR},
      {"pointer", TJ_FFI_PTR},     {"cstr", TJ_FFI_CSTRING},
      {"cstring", TJ_FFI_CSTRING}, {"charptr", TJ_FFI_CSTRING},
      {"bool", TJ_FFI_BOOL},       {"boolean", TJ_FFI_BOOL}};
  for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
    size_t n = strlen(types[i].name);
    if (name.len == n && memcmp(name.s, types[i].name, n) == 0) {
      *out = types[i].code;
      return true;
    }
  }
  return false;
}

static int ffi_find_struct_ast(const AstProgram *ast, Name name) {
  for (uint32_t i = 0; i < ast->nffi_structs; i++) {
    FfiStructAst *st = ast->ffi_structs[i];
    if (name_eq(st->name.s, st->name.len, name.s, name.len)) {
      return (int)i;
    }
  }
  return -1;
}

static void ffi_scalar_info(uint16_t code, uint32_t *size,
                            uint32_t *align) {
  uint32_t sz = 0;
  uint32_t al = 1;
  switch (code) {
    case TJ_FFI_I8:
    case TJ_FFI_U8:
    case TJ_FFI_BOOL:
      sz = 1; al = 1; break;
    case TJ_FFI_I16:
    case TJ_FFI_U16:
      sz = 2; al = 2; break;
    case TJ_FFI_I32:
    case TJ_FFI_U32:
    case TJ_FFI_F32:
      sz = 4; al = 4; break;
    case TJ_FFI_I64:
    case TJ_FFI_U64:
    case TJ_FFI_F64:
    case TJ_FFI_PTR:
    case TJ_FFI_CSTRING:
      sz = 8; al = 8; break;
    default:
      sz = 0; al = 1; break;
  }
  if (size) *size = sz;
  if (align) *align = al;
}

static uint32_t ffi_resolve_type(CC *cc, const AstProgram *ast,
                                 TypeNode *type, int line, bool allow_void) {
  if (!type || type->kind != TY_NAMED || type->nparams != 0) {
    cerror(cc, line, "FFI types must be scalar, cstr, ptr, or extern struct");
  }
  uint16_t code = 0;
  if (ffi_scalar_type_code(type->name, &code)) {
    if (code == TJ_FFI_VOID && !allow_void) {
      cerror(cc, line, "'void' is only valid as an extern return type");
    }
    return code;
  }
  int sid = ffi_find_struct_ast(ast, type->name);
  if (sid < 0) {
    cerror(cc, line, "unknown FFI type '%.*s'", (int)type->name.len,
           type->name.s);
  }
  if ((uint32_t)sid >= 0x7FFFu) {
    cerror(cc, line, "too many extern struct types");
  }
  return (uint32_t)(TJ_FFI_STRUCT | (uint16_t)sid);
}

static uint32_t ffi_layout_struct_impl(CC *cc, const AstProgram *ast,
                                       uint32_t sid, uint8_t *state) {
  if (state[sid] == 2u) {
    return sid;
  }
  if (state[sid] == 1u) {
    cerror(cc, ast->ffi_structs[sid]->line,
           "recursive extern struct layout is unsupported");
  }
  state[sid] = 1u;
  FfiStructAst *sa = ast->ffi_structs[sid];
  TjFfiStruct *dst = &cc->p->ffi_structs[sid];
  if (sa->nfields > 0xFFFFu) {
    cerror(cc, sa->line, "extern struct has too many fields");
  }
  if (sa->nfields > 255u) {
    cerror(cc, sa->line,
           "extern struct constructors support at most 255 fields");
  }
  TjFfiField *fields = sa->nfields
      ? xmalloc((size_t)sa->nfields * sizeof(TjFfiField))
      : NULL;
  if (fields) {
    memset(fields, 0, (size_t)sa->nfields * sizeof(TjFfiField));
  }
  uint32_t offset = 0;
  uint32_t align = 1;
  for (uint32_t i = 0; i < sa->nfields; i++) {
    for (uint32_t j = 0; j < i; j++) {
      if (name_eq(sa->field_names[i].s, sa->field_names[i].len,
                  sa->field_names[j].s, sa->field_names[j].len)) {
        free(fields);
        cerror(cc, sa->line, "duplicate extern struct field '%.*s'",
               (int)sa->field_names[i].len, sa->field_names[i].s);
      }
    }
    uint32_t tcode =
        ffi_resolve_type(cc, ast, sa->field_types[i], sa->line, false);
    uint32_t fsize = 0;
    uint32_t falign = 1;
    if ((tcode & TJ_FFI_STRUCT) != 0) {
      uint32_t nsid = ffi_layout_struct_impl(cc, ast, tcode & 0x7FFFu,
                                             state);
      fsize = cc->p->ffi_structs[nsid].size;
      falign = cc->p->ffi_structs[nsid].align;
    } else {
      ffi_scalar_info((uint16_t)tcode, &fsize, &falign);
    }
    if (falign < 1u) falign = 1u;
    if (falign > align) align = falign;
    offset = ffi_align_up(offset, falign);
    if ((uint64_t)offset + fsize > 0x07FFFFFFu * 4u) {
      free(fields);
      cerror(cc, sa->line, "extern struct is too large");
    }
    fields[i].off = offset;
    fields[i].size = fsize;
    fields[i].type = (uint16_t)tcode;
    fields[i].key = add_key(cc, sa->field_names[i], sa->line);
    offset += fsize;
  }
  dst->size = ffi_align_up(offset, align);
  dst->align = align;
  dst->nfields = sa->nfields;
  dst->fields = fields;
  state[sid] = 2u;
  return sid;
}

static uint32_t register_ffi_synthetic_func(CC *cc, Name name, uint32_t arity,
                                            uint8_t meta, uint32_t meta_idx,
                                            int line) {
  Program *p = cc->p;
  if (find_func(cc, name.s, name.len) >= 0) {
    cerror(cc, line, "function '%.*s' is already defined",
           (int)name.len, name.s);
  }
  if (p->nfuncs + 1u >= TJ_BUILTIN_BASE) {
    cerror(cc, line, "too many user functions");
  }
  p->funcs = prog_grow(cc, p->funcs, &p->func_cap, p->nfuncs + 1u,
                       sizeof(TjFunc), line);
  uint32_t fid = p->nfuncs++;
  TjFunc *tf = &p->funcs[fid];
  memset(tf, 0, sizeof(*tf));
  tf->name_off = add_name_blob(cc, name.s, name.len, line);
  tf->name_len = (uint16_t)name.len;
  tf->arity = (uint8_t)arity;
  tf->min_arity = (uint8_t)arity;
  tf->flags = F_JIT_DISABLED;
  tf->reserved = meta;
  tf->reserved2 = meta_idx;
  return fid;
}

static void register_ffi_decls(CC *cc, const AstProgram *ast) {
  Program *p = cc->p;
  if (ast->nffi_structs == 0 && ast->nextern_fns == 0) {
    return;
  }
  if (ast->nffi_structs > 0) {
    cc->ffi_types = xmalloc((size_t)ast->nffi_structs * sizeof(Name));
    cc->nffi_types = ast->nffi_structs;
    for (uint32_t i = 0; i < ast->nffi_structs; i++) {
      cc->ffi_types[i] = ast->ffi_structs[i]->name;
    }
    for (uint32_t i = 0; i < ast->nffi_structs; i++) {
      for (uint32_t j = 0; j < i; j++) {
        if (name_eq(ast->ffi_structs[i]->name.s,
                    ast->ffi_structs[i]->name.len,
                    ast->ffi_structs[j]->name.s,
                    ast->ffi_structs[j]->name.len)) {
          cerror(cc, ast->ffi_structs[i]->line,
                 "extern struct '%.*s' is already defined",
                 (int)ast->ffi_structs[i]->name.len,
                 ast->ffi_structs[i]->name.s);
        }
      }
    }
    p->ffi_structs = xmalloc((size_t)ast->nffi_structs *
                             sizeof(TjFfiStruct));
    memset(p->ffi_structs, 0,
           (size_t)ast->nffi_structs * sizeof(TjFfiStruct));
    p->nffi_structs = ast->nffi_structs;
    p->ffi_struct_cap = ast->nffi_structs;
    uint8_t *state = xmalloc((size_t)ast->nffi_structs);
    memset(state, 0, (size_t)ast->nffi_structs);
    for (uint32_t i = 0; i < ast->nffi_structs; i++) {
      (void)ffi_layout_struct_impl(cc, ast, i, state);
    }
    free(state);
    for (uint32_t i = 0; i < ast->nffi_structs; i++) {
      FfiStructAst *sa = ast->ffi_structs[i];
      (void)register_ffi_synthetic_func(
          cc, sa->name, sa->nfields, TJ_FUNC_META_FFI_CTOR, i, sa->line);
    }
  }
  for (uint32_t i = 0; i < ast->nextern_fns; i++) {
    ExternFnAst *ef = ast->extern_fns[i];
    if (ef->nparams > TJ_FFI_MAX_ARGS) {
      cerror(cc, ef->line, "extern function supports at most %u arguments",
             TJ_FFI_MAX_ARGS);
    }
    if (ef->name.len == 0 || ef->name.len > 65535u) {
      cerror(cc, ef->line, "extern function name is invalid");
    }
    if (find_func(cc, ef->name.s, ef->name.len) >= 0) {
      cerror(cc, ef->line, "function '%.*s' is already defined",
             (int)ef->name.len, ef->name.s);
    }
    TjExtern ex;
    memset(&ex, 0, sizeof(ex));
    ex.ret_type = ef->ret_type
        ? (uint16_t)ffi_resolve_type(cc, ast, ef->ret_type, ef->line, true)
        : TJ_FFI_VOID;
    if ((ex.ret_type & TJ_FFI_STRUCT) != 0) {
      cerror(cc, ef->line,
             "extern functions cannot return a struct by value");
    }
    ex.nargs = (uint8_t)ef->nparams;
    for (uint32_t j = 0; j < ef->nparams; j++) {
      uint32_t tc =
          ffi_resolve_type(cc, ast, ef->param_types[j], ef->line, false);
      if (tc == TJ_FFI_VOID) {
        cerror(cc, ef->line, "void parameter is not allowed");
      }
      ex.arg_types[j] = (uint16_t)tc;
    }
    ex.sym_off = add_name_blob(cc, ef->name.s, ef->name.len, ef->line);
    ex.sym_len = (uint16_t)ef->name.len;
    ex.lib_off = add_name_blob(cc, ef->lib.s ? ef->lib.s : "",
                               ef->lib.len, ef->line);
    ex.lib_len = (uint16_t)ef->lib.len;
    uint32_t exidx = p->nexterns;
    p->externs = prog_grow(cc, p->externs, &p->extern_cap,
                           p->nexterns + 1u, sizeof(TjExtern), ef->line);
    p->externs[p->nexterns++] = ex;
    if (p->nfuncs + 1u >= TJ_BUILTIN_BASE) {
      cerror(cc, ef->line, "too many user functions");
    }
    p->funcs = prog_grow(cc, p->funcs, &p->func_cap, p->nfuncs + 1u,
                         sizeof(TjFunc), ef->line);
    uint32_t fid = p->nfuncs++;
    TjFunc *tf = &p->funcs[fid];
    memset(tf, 0, sizeof(*tf));
    tf->name_off = ex.sym_off;
    tf->name_len = ex.sym_len;
    tf->arity = ex.nargs;
    tf->min_arity = ex.nargs;
    tf->flags = F_JIT_DISABLED;
    tf->reserved = TJ_FUNC_META_FFI_FN;
    tf->reserved2 = exidx;
  }
}

static uint16_t add_const_value(CC *cc, TjValue value, int line) {
  Program *p = cc->p;
  for (uint32_t i = 0; i < p->nconsts; i++) {
    if (p->consts[i * 2u + 1u] == UINT32_MAX && p->consts[i * 2u] == value) {
      return (uint16_t)i;
    }
  }
  if (p->nconsts >= 65535u) {
    cerror(cc, line, "too many constants");
  }
  p->consts = prog_grow(cc, p->consts, &p->const_cap,
                        (p->nconsts + 1u) * 2u, sizeof(uint32_t), line);
  p->consts[p->nconsts * 2u] = value;
  p->consts[p->nconsts * 2u + 1u] = UINT32_MAX;
  return (uint16_t)p->nconsts++;
}

static uint32_t const_num_word1(TjNumKind kind) {
  return TJ_CONST_NUM_FLAG |
         ((uint32_t)kind << TJ_CONST_NUM_KIND_SHIFT);
}

static uint16_t add_const_num32(CC *cc, TjNumKind kind, uint32_t bits,
                                int line) {
  Program *p = cc->p;
  uint32_t w1 = const_num_word1(kind);
  for (uint32_t i = 0; i < p->nconsts; i++) {
    if (p->consts[i * 2u + 1u] == w1 && p->consts[i * 2u] == bits) {
      return (uint16_t)i;
    }
  }
  if (p->nconsts >= 65535u) {
    cerror(cc, line, "too many constants");
  }
  p->consts = prog_grow(cc, p->consts, &p->const_cap,
                        (p->nconsts + 1u) * 2u, sizeof(uint32_t), line);
  p->consts[p->nconsts * 2u] = bits;
  p->consts[p->nconsts * 2u + 1u] = w1;
  return (uint16_t)p->nconsts++;
}

static uint16_t add_const_num64(CC *cc, TjNumKind kind, uint64_t bits,
                                int line) {
  Program *p = cc->p;
  uint32_t w1 = const_num_word1(kind);
  for (uint32_t i = 0; i < p->nconsts; i++) {
    if (p->consts[i * 2u + 1u] != w1) {
      continue;
    }
    uint32_t off = p->consts[i * 2u];
    if (p->strings && off <= p->strings_len &&
        p->strings_len - off >= 8u) {
      const uint8_t *q = p->strings + off;
      uint64_t v = (uint64_t)q[0] | ((uint64_t)q[1] << 8) |
                   ((uint64_t)q[2] << 16) | ((uint64_t)q[3] << 24) |
                   ((uint64_t)q[4] << 32) | ((uint64_t)q[5] << 40) |
                   ((uint64_t)q[6] << 48) | ((uint64_t)q[7] << 56);
      if (v == bits) {
        return (uint16_t)i;
      }
    }
  }
  if (p->nconsts >= 65535u) {
    cerror(cc, line, "too many constants");
  }
  if ((uint64_t)p->strings_len + 8u > UINT32_MAX) {
    cerror(cc, line, "string table is too large");
  }
  uint32_t off = p->strings_len;
  p->strings =
      prog_grow(cc, p->strings, &p->strings_cap, p->strings_len + 8u, 1, line);
  for (uint32_t j = 0; j < 8u; j++) {
    p->strings[off + j] = (uint8_t)(bits >> (j * 8u));
  }
  p->strings_len += 8u;
  p->consts = prog_grow(cc, p->consts, &p->const_cap,
                        (p->nconsts + 1u) * 2u, sizeof(uint32_t), line);
  p->consts[p->nconsts * 2u] = off;
  p->consts[p->nconsts * 2u + 1u] = w1;
  return (uint16_t)p->nconsts++;
}

static uint16_t add_const_float(CC *cc, TjNumKind kind, double value,
                                int line) {
  if (kind == NUM_F32) {
    float f = (float)value;
    uint32_t bits = 0;
    memcpy(&bits, &f, sizeof(bits));
    return add_const_num32(cc, kind, bits, line);
  }
  uint64_t bits = 0;
  memcpy(&bits, &value, sizeof(bits));
  return add_const_num64(cc, kind, bits, line);
}

static uint16_t add_const_string(CC *cc, const char *s, uint32_t len,
                                 int line) {
  Program *p = cc->p;
  if (len > 0x07FFFFFFu - 4u) {
    cerror(cc, line, "string literal is too long");
  }
  for (uint32_t i = 0; i < p->nconsts; i++) {
    uint32_t b = p->consts[i * 2u + 1u];
    if (b != UINT32_MAX && !(b & TJ_CONST_NUM_FLAG) && b == len &&
        (len == 0 || memcmp(p->strings + p->consts[i * 2u], s, len) == 0)) {
      return (uint16_t)i;
    }
  }
  if (p->nconsts >= 65535u) {
    cerror(cc, line, "too many constants");
  }
  if ((uint64_t)p->strings_len + len > UINT32_MAX) {
    cerror(cc, line, "string table is too large");
  }
  uint32_t off = p->strings_len;
  p->strings = prog_grow(cc, p->strings, &p->strings_cap,
                         p->strings_len + len, 1, line);
  if (len) {
    memcpy(p->strings + off, s, len);
  }
  p->strings_len += len;
  p->consts = prog_grow(cc, p->consts, &p->const_cap,
                        (p->nconsts + 1u) * 2u, sizeof(uint32_t), line);
  p->consts[p->nconsts * 2u] = off;
  p->consts[p->nconsts * 2u + 1u] = len;
  return (uint16_t)p->nconsts++;
}

static uint16_t add_asm_snippet(CC *cc, const uint32_t *words,
                                uint32_t count, int line) {
  Program *p = cc->p;
  if (count == 0) {
    cerror(cc, line, "inline asm cannot be empty");
  }
  for (uint32_t i = 0; i < p->nasm; i++) {
    TjAsmSnippet *s = &p->asm_snips[i];
    if (s->count == count &&
        memcmp(p->asm_words + s->off, words,
               (size_t)count * sizeof(uint32_t)) == 0) {
      return (uint16_t)i;
    }
  }
  if (p->nasm >= 65535u) {
    cerror(cc, line, "too many inline asm snippets");
  }
  if ((uint64_t)p->asm_len + count > UINT32_MAX) {
    cerror(cc, line, "inline asm program is too large");
  }
  uint32_t off = p->asm_len;
  p->asm_words = prog_grow(cc, p->asm_words, &p->asm_cap,
                           p->asm_len + count, sizeof(uint32_t), line);
  memcpy(p->asm_words + off, words, (size_t)count * sizeof(uint32_t));
  p->asm_len += count;
  p->asm_snips = prog_grow(cc, p->asm_snips, &p->asm_snip_cap,
                           p->nasm + 1u, sizeof(TjAsmSnippet), line);
  p->asm_snips[p->nasm].off = off;
  p->asm_snips[p->nasm].count = count;
  return (uint16_t)p->nasm++;
}

/* ------------------------------------------------------------------------- */
/* Per-function bytecode emitter                                             */
/* ------------------------------------------------------------------------- */

typedef struct {
  Name name;
  uint8_t reg;
  uint8_t depth;
  uint8_t is_capture;
  uint8_t cap_idx;
  uint8_t is_raw;
} Local;

typedef struct {
  uint32_t operand_off;
  int line;
} JumpPatch;

typedef struct {
  CC *cc;
  TjFunc *fn;
  uint32_t fid;
  uint8_t reg_top;
  uint8_t max_reg;
  uint8_t depth;
  Local *locals;
  uint32_t nlocals;
  uint32_t cap_locals;
  JumpPatch *patches;
  uint32_t npatches;
  uint32_t cap_patches;
  struct LoopCtx *loops;
  uint32_t nloops;
  uint32_t cap_loops;
  uint32_t ntry;
  TypeNode *ret_type;
  bool in_module;
  Name module_name;
  int module_cap;
  bool has_module_reg;
  uint8_t module_reg;
} FC;

typedef struct LoopCtx {
  uint32_t *breaks;
  uint32_t nbreaks;
  uint32_t capbreaks;
  uint32_t *continues;
  uint32_t ncontinues;
  uint32_t capcontinues;
  uint32_t try_depth;
} LoopCtx;

typedef struct {
  uint8_t reg_top;
  uint8_t depth;
  uint32_t nlocals;
} ScopeMark;

static uint32_t emit_byte(FC *fc, uint8_t b) {
  CC *cc = fc->cc;
  Program *p = cc->p;
  p->code = prog_grow(cc, p->code, &p->code_cap, p->code_len + 1u, 1, 0);
  uint32_t off = p->code_len++;
  p->code[off] = b;
  return off;
}

static void emit_u16_at(Program *p, uint32_t off, uint16_t v) {
  wr_u16(p->code + off, v);
}

static uint8_t alloc_reg(FC *fc, int line) {
  if (fc->reg_top >= 255u) {
    cerror(fc->cc, line, "too many live temporary registers (limit 255)");
  }
  uint8_t r = fc->reg_top++;
  if (fc->reg_top > fc->max_reg) {
    fc->max_reg = fc->reg_top;
  }
  return r;
}

static void reset_regs(FC *fc, uint8_t top) {
  fc->reg_top = top;
}

static ScopeMark scope_enter(FC *fc) {
  if (fc->depth == 255u) {
    cerror(fc->cc, 0, "blocks are nested too deeply");
  }
  ScopeMark m;
  m.reg_top = fc->reg_top;
  m.depth = fc->depth;
  m.nlocals = fc->nlocals;
  fc->depth++;
  return m;
}

static void scope_leave(FC *fc, ScopeMark m) {
  fc->reg_top = m.reg_top;
  fc->depth = m.depth;
  fc->nlocals = m.nlocals;
}

static int lookup_local(FC *fc, Name name, int line, bool complain) {
  for (uint32_t i = fc->nlocals; i-- > 0;) {
    Local *l = &fc->locals[i];
    if (name_eq(l->name.s, l->name.len, name.s, name.len)) {
      if (l->is_capture) {
        if (complain) {
          cerror(fc->cc, line, "internal error: capture used as local");
        }
        return -1;
      }
      return (int)l->reg;
    }
  }
  if (complain) {
    cerror(fc->cc, line, "undefined variable '%.*s'", (int)name.len, name.s);
  }
  return -1;
}

static Local *find_local(FC *fc, Name name) {
  for (uint32_t i = fc->nlocals; i-- > 0;) {
    Local *l = &fc->locals[i];
    if (name_eq(l->name.s, l->name.len, name.s, name.len)) {
      return l;
    }
  }
  return NULL;
}

static void add_local(FC *fc, Name name, uint8_t reg, int line) {
  for (uint32_t i = fc->nlocals; i-- > 0;) {
    Local *l = &fc->locals[i];
    if (l->depth != fc->depth) {
      break;
    }
    if (l->is_capture) {
      continue;
    }
    if (name_eq(l->name.s, l->name.len, name.s, name.len)) {
      cerror(fc->cc, line, "'%.*s' is already declared in this scope",
             (int)name.len, name.s);
    }
  }
  if (fc->nlocals == fc->cap_locals) {
    uint32_t nc = fc->cap_locals ? fc->cap_locals * 2u : 16u;
    fc->locals = xrealloc(fc->locals, (size_t)nc * sizeof(Local));
    fc->cap_locals = nc;
  }
  fc->locals[fc->nlocals].name = name;
  fc->locals[fc->nlocals].reg = reg;
  fc->locals[fc->nlocals].depth = fc->depth;
  fc->locals[fc->nlocals].is_capture = 0;
  fc->locals[fc->nlocals].cap_idx = 0;
  fc->locals[fc->nlocals].is_raw = 0;
  fc->nlocals++;
}

static void add_capture_local(FC *fc, Name name, uint8_t cap_idx) {
  if (fc->nlocals == fc->cap_locals) {
    uint32_t nc = fc->cap_locals ? fc->cap_locals * 2u : 16u;
    fc->locals = xrealloc(fc->locals, (size_t)nc * sizeof(Local));
    fc->cap_locals = nc;
  }
  Local *l = &fc->locals[fc->nlocals++];
  l->name = name;
  l->reg = 0;
  l->depth = 0;
  l->is_capture = 1;
  l->cap_idx = cap_idx;
  l->is_raw = 0;
}

static uint32_t add_patch(FC *fc, uint32_t operand_off, int line) {
  if (fc->npatches == fc->cap_patches) {
    uint32_t nc = fc->cap_patches ? fc->cap_patches * 2u : 16u;
    fc->patches = xrealloc(fc->patches, (size_t)nc * sizeof(JumpPatch));
    fc->cap_patches = nc;
  }
  uint32_t idx = fc->npatches++;
  fc->patches[idx].operand_off = operand_off;
  fc->patches[idx].line = line;
  return idx;
}

static void patch_jump(FC *fc, uint32_t patch_idx, uint32_t target,
                       int line) {
  JumpPatch *jp = &fc->patches[patch_idx];
  int64_t rel = (int64_t)target - ((int64_t)jp->operand_off + 2);
  if (rel < INT16_MIN || rel > INT16_MAX) {
    cerror(fc->cc, line, "jump target is out of 16-bit range");
  }
  emit_u16_at(fc->cc->p, jp->operand_off, (uint16_t)(int16_t)rel);
}

static uint32_t emit_jump(FC *fc, uint8_t op, bool with_cond, uint8_t cond,
                          int line) {
  emit_byte(fc, op);
  if (with_cond) {
    emit_byte(fc, cond);
  }
  uint32_t operand_off = emit_byte(fc, 0);
  emit_byte(fc, 0);
  return add_patch(fc, operand_off, line);
}

static uint32_t emit_deferred_jump(FC *fc, int line) {
  emit_byte(fc, OP_JMP);
  uint32_t operand_off = emit_byte(fc, 0);
  emit_byte(fc, 0);
  return add_patch(fc, operand_off, line);
}

static void loop_push(FC *fc) {
  if (fc->nloops == fc->cap_loops) {
    uint32_t nc = fc->cap_loops ? fc->cap_loops * 2u : 4u;
    LoopCtx *nl = xrealloc(fc->loops, (size_t)nc * sizeof(LoopCtx));
    fc->loops = nl;
    fc->cap_loops = nc;
  }
  memset(&fc->loops[fc->nloops], 0, sizeof(LoopCtx));
  fc->nloops++;
}

static void loop_pop(FC *fc) {
  LoopCtx *lc = &fc->loops[fc->nloops - 1u];
  free(lc->breaks);
  free(lc->continues);
  fc->nloops--;
}

static void emit_try_pop(FC *fc, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    emit_byte(fc, OP_TRY_END);
  }
}

static void loop_add_patch(uint32_t **patches, uint32_t *count,
                           uint32_t *cap, uint32_t patch_idx) {
  if (*count == *cap) {
    uint32_t nc = *cap ? *cap * 2u : 8u;
    uint32_t *np = xrealloc(*patches, (size_t)nc * sizeof(uint32_t));
    *patches = np;
    *cap = nc;
  }
  (*patches)[(*count)++] = patch_idx;
}

static void emit_jump_to(FC *fc, uint8_t op, uint32_t target, int line) {
  emit_byte(fc, op);
  uint32_t operand_off = emit_byte(fc, 0);
  emit_byte(fc, 0);
  uint32_t pi = add_patch(fc, operand_off, line);
  patch_jump(fc, pi, target, line);
}

static void emit_const_into(FC *fc, uint8_t dst, uint16_t ci) {
  emit_byte(fc, OP_CONST);
  emit_byte(fc, dst);
  emit_byte(fc, (uint8_t)(ci & 0xFF));
  emit_byte(fc, (uint8_t)(ci >> 8));
}

static uint8_t compile_expr(FC *fc, Expr *e);
static void compile_stmt(FC *fc, Stmt *s);
static uint32_t compile_lambda_function_ex(CC *cc, FnAst *ast,
                                           const Name *caps, uint32_t ncap,
                                           bool in_module, Name module_name,
                                           int line);
static void compile_module(FC *fc, struct ModuleAst *m);
static uint32_t register_class_meta(CC *cc, ClassDecl *c, bool in_module,
                                    Name module_name);

static BOp binary_op_from_node(Expr *e) {
  return e->as.binary.op;
}

static uint8_t binopcode(BOp op) {
  switch (op) {
    case BOP_ADD: return OP_ADD;
    case BOP_SUB: return OP_SUB;
    case BOP_MUL: return OP_MUL;
    case BOP_DIV: return OP_DIV;
    case BOP_MOD: return OP_MOD;
    case BOP_EQ: return OP_EQ;
    case BOP_NE: return OP_NE;
    case BOP_LT: return OP_LT;
    case BOP_LE: return OP_LE;
    case BOP_GT: return OP_GT;
    case BOP_GE: return OP_GE;
    default: return OP_COUNT;
  }
}

static const char *num_kind_name_c(TjNumKind kind) {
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

static bool num_kind_is_float_c(TjNumKind kind) {
  return kind == NUM_F32 || kind == NUM_F64;
}

static bool int_kind_bounds(TjNumKind kind, __int128 *lo, __int128 *hi) {
  switch (kind) {
    case NUM_INT29:
      *lo = TJ_INT_MIN;
      *hi = TJ_INT_MAX;
      return true;
    case NUM_I8: *lo = -128; *hi = 127; return true;
    case NUM_I16: *lo = -32768; *hi = 32767; return true;
    case NUM_I32:
      *lo = -((__int128)1 << 31);
      *hi = ((__int128)1 << 31) - 1;
      return true;
    case NUM_I64:
      *lo = -((__int128)1 << 63);
      *hi = ((__int128)1 << 63) - 1;
      return true;
    case NUM_U8: *lo = 0; *hi = 255; return true;
    case NUM_U16: *lo = 0; *hi = 65535; return true;
    case NUM_U32: *lo = 0; *hi = ((__int128)1 << 32) - 1; return true;
    case NUM_U64: *lo = 0; *hi = ((__int128)1 << 64) - 1; return true;
    default: return false;
  }
}

static void emit_int_literal(FC *fc, uint8_t dst, TjNumKind kind,
                             __int128 value, int line) {
  CC *cc = fc->cc;
  __int128 lo = 0;
  __int128 hi = 0;
  if (!int_kind_bounds(kind, &lo, &hi) || value < lo || value > hi) {
    if (kind == NUM_INT29) {
      cerror(cc, line, "integer literal is outside the 29-bit value range");
    }
    cerror(cc, line, "integer literal is out of range for %s",
           num_kind_name_c(kind));
  }
  uint16_t ci;
  switch (kind) {
    case NUM_INT29:
      ci = add_const_value(cc, tj_make_int((int32_t)value), line);
      break;
    case NUM_I8:
      ci = add_const_value(
          cc, tj_make_small_int(TJ_SMALL_I8, (uint32_t)(int32_t)value), line);
      break;
    case NUM_I16:
      ci = add_const_value(
          cc, tj_make_small_int(TJ_SMALL_I16, (uint32_t)(int32_t)value), line);
      break;
    case NUM_U8:
      ci = add_const_value(cc, tj_make_small_int(TJ_SMALL_U8, (uint32_t)value),
                           line);
      break;
    case NUM_U16:
      ci = add_const_value(
          cc, tj_make_small_int(TJ_SMALL_U16, (uint32_t)value), line);
      break;
    case NUM_I32: {
      int32_t v = (int32_t)value;
      uint32_t bits = 0;
      memcpy(&bits, &v, sizeof(bits));
      ci = add_const_num32(cc, kind, bits, line);
      break;
    }
    case NUM_U32:
      ci = add_const_num32(cc, kind, (uint32_t)value, line);
      break;
    case NUM_I64: {
      int64_t v = (int64_t)value;
      uint64_t bits = 0;
      memcpy(&bits, &v, sizeof(bits));
      ci = add_const_num64(cc, kind, bits, line);
      break;
    }
    case NUM_U64:
      ci = add_const_num64(cc, kind, (uint64_t)value, line);
      break;
    default:
      cerror(cc, line, "internal error: invalid integer literal kind");
  }
  emit_const_into(fc, dst, ci);
}

static bool compile_literal_expr(FC *fc, Expr *e, uint8_t dst) {
  if (e->kind == EX_FLOAT) {
    uint16_t ci =
        add_const_float(fc->cc, e->as.fnum.kind, e->as.fnum.fval, e->line);
    emit_const_into(fc, dst, ci);
    return true;
  }
  if (e->kind == EX_INT) {
    TjNumKind kind = e->as.inum.kind;
    if (num_kind_is_float_c(kind)) {
      uint16_t ci =
          add_const_float(fc->cc, kind, (double)e->as.inum.uval, e->line);
      emit_const_into(fc, dst, ci);
      return true;
    }
    emit_int_literal(fc, dst, kind, (__int128)e->as.inum.uval, e->line);
    return true;
  }
  if (e->kind == EX_UNARY && e->as.unary.op == UOP_NEG) {
    Expr *child = e->as.unary.e;
    if (child->kind == EX_FLOAT) {
      uint16_t ci = add_const_float(fc->cc, child->as.fnum.kind,
                                    -child->as.fnum.fval, e->line);
      emit_const_into(fc, dst, ci);
      return true;
    }
    if (child->kind == EX_INT) {
      TjNumKind kind = child->as.inum.kind;
      if (num_kind_is_float_c(kind)) {
        uint16_t ci = add_const_float(fc->cc, kind,
                                      -(double)child->as.inum.uval, e->line);
        emit_const_into(fc, dst, ci);
        return true;
      }
      bool is_unsigned = kind == NUM_U8 || kind == NUM_U16 ||
                         kind == NUM_U32 || kind == NUM_U64;
      if (!is_unsigned) {
        emit_int_literal(fc, dst, kind, -(__int128)child->as.inum.uval,
                         e->line);
        return true;
      }
    }
  }
  return false;
}

static const char *builtin_names[BI_COUNT] = {
    "print", "len", "append", "typeof", "str", "assert", "array",
    "char_code", "str_slice", "str_find", "random", "arg", "tcp_listen",
    "tcp_connect", "sock_accept", "sock_read", "sock_write", "sock_close",
    "sock_error", "net_watch", "net_wait", "net_ready", "int", "i8",
    "i16", "i32", "i64", "u8", "u16", "u32", "u64", "f32", "f64",
    "sqrt", "str_arg", "read_file", "md5_hex", "json_parse",
    "json_stringify",
    "abs", "fabs", "floor", "ceil", "round", "trunc", "sign", "cbrt",
    "exp", "exp2", "expm1", "log", "log2", "log10", "log1p", "sin",
    "cos", "tan", "asin", "acos", "atan", "atan2", "sinh", "cosh",
    "tanh", "asinh", "acosh", "atanh", "pow", "hypot", "fmod",
    "remainder", "copysign", "fma", "ldexp", "scalbn", "frexp", "modf",
    "degrees", "deg", "radians", "rad", "isnan", "isinf", "isfinite",
    "signbit", "erf", "erfc", "gamma", "lgamma", "fround", "clz32",
    "imul", "nextafter", "isclose", "gcd", "lcm", "isqrt", "clamp",
    "min", "max", "proc_spawn", "proc_wait", "proc_try_wait", "proc_kill",
    "str_replace", "str_count", "seq_get", "array_concat", "seq_slice",
    "seq_get_opt", "obj_get_opt", "obj_rest", "object_merge", "object_put",
    "type_check", "regex", "regex_match", "regex_search", "regex_find",
    "regex_index", "regex_replace", "regex_split", "await", "yield",
    "spawn", "resume", "send", "coroutine_done", "join",
    "int_array", "i8_array", "i16_array", "i32_array", "i64_array",
    "u8_array", "u16_array", "u32_array", "u64_array", "f32_array",
    "f64_array", "byte_array", "uint_array", "float_array", "double_array",
    "int8_array", "int16_array", "int32_array", "int64_array",
    "uint8_array", "uint16_array", "uint32_array", "uint64_array",
    "float32_array", "float64_array",
    "map", "map_set", "map_get", "map_has", "map_delete", "map_keys",
    "map_values", "proc_run", "proc_start", "proc_wait_handle",
    "proc_kill_handle", "fd_read", "fd_write", "fd_close", "env_get",
    "env_set", "env_all", "getcwd", "chdir", "getpid", "platform",
    "now_ms", "now_us", "monotonic_ms", "sleep_ms", "write_file",
    "append_file", "file_stat", "list_dir", "path_exists", "remove_file",
    "rename_file", "make_dir", "remove_dir", "sha256_hex",
    "base64_encode", "base64_decode", "url_encode", "url_decode",
    "path_join", "path_dirname", "path_basename",
    "path_extname", "path_is_abs", "path_normalize", "http_get",
    "http_post", "random_bytes", "nested_set",
    "pthread_spawn", "pthread_join", "pthread_self", "pthread_yield",
    "mutex", "mutex_lock", "mutex_trylock", "mutex_unlock", "mutex_free",
    "cond", "cond_wait", "cond_signal", "cond_broadcast", "cond_free",
    "atomic", "atomic_load", "atomic_store", "atomic_add", "atomic_sub",
    "atomic_exchange", "atomic_cas", "atomic_free",
    "run_event_loop", "sleep_async", "task_done", "task_cancel",
    "await_all", "await_any", "await_timeout", "async_pending",
    "raw_alloc", "raw_null", "raw_ptr_of", "raw_slice_of",
    "raw_free_memory", "raw_address", "raw_ptr_from_address",
    "raw_slice_from_address"};

static bool builtin_info(CC *cc, Name callee, uint32_t *bid) {
  for (uint32_t i = 0; i < BI_COUNT; i++) {
    uint32_t n = (uint32_t)strlen(builtin_names[i]);
    if (name_eq(callee.s, callee.len, builtin_names[i], n)) {
      (void)cc;
      *bid = i;
      return true;
    }
  }
  static const struct {
    const char *name;
    uint32_t bid;
  } aliases[] = {
      {"pthread_create", BI_PTHREAD_SPAWN},
      {"pthread_mutex", BI_MUTEX_NEW},
      {"pthread_mutex_init", BI_MUTEX_NEW},
      {"pthread_mutex_destroy", BI_MUTEX_FREE},
      {"pthread_mutex_lock", BI_MUTEX_LOCK},
      {"pthread_mutex_trylock", BI_MUTEX_TRYLOCK},
      {"pthread_mutex_unlock", BI_MUTEX_UNLOCK},
      {"mutex_lock_async", BI_MUTEX_LOCK},
      {"pthread_cond", BI_COND_NEW},
      {"pthread_cond_init", BI_COND_NEW},
      {"pthread_cond_destroy", BI_COND_FREE},
      {"pthread_cond_wait", BI_COND_WAIT},
      {"cond_wait_async", BI_COND_WAIT},
      {"pthread_cond_signal", BI_COND_SIGNAL},
      {"pthread_cond_broadcast", BI_COND_BROADCAST},
      {"pthread_sleep_ms", BI_SLEEP_MS},
      {"async_run", BI_RUN_EVENT_LOOP},
      {"async_sleep", BI_SLEEP_ASYNC},
      {"async_done", BI_TASK_DONE},
      {"async_cancel", BI_TASK_CANCEL},
      {"async_all", BI_AWAIT_ALL},
      {"await_race", BI_AWAIT_ANY},
      {"async_race", BI_AWAIT_ANY},
      {"with_timeout", BI_AWAIT_TIMEOUT},
  };
  for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
    uint32_t n = (uint32_t)strlen(aliases[i].name);
    if (name_eq(callee.s, callee.len, aliases[i].name, n)) {
      (void)cc;
      *bid = aliases[i].bid;
      return true;
    }
  }
  return false;
}

bool tj_builtin_arity_ok(uint32_t bid, uint32_t argc) {
  switch (bid) {
    case BI_PRINT: return argc <= 255u;
    case BI_LEN: return argc == 1u;
    case BI_APPEND: return argc == 2u;
    case BI_TYPEOF: return argc == 1u;
    case BI_STR: return argc == 1u;
    case BI_ASSERT: return argc == 1u;
    case BI_ARRAY: return argc == 2u;
    case BI_CHAR_CODE: return argc == 2u;
    case BI_STR_SLICE: return argc == 3u;
    case BI_STR_FIND: return argc == 3u;
    case BI_RANDOM: return argc <= 1u;
    case BI_ARG: return argc <= 1u;
    case BI_TCP_LISTEN: return argc == 1u;
    case BI_TCP_CONNECT: return argc == 1u;
    case BI_SOCK_ACCEPT: return argc == 1u;
    case BI_SOCK_READ: return argc == 1u;
    case BI_SOCK_WRITE: return argc == 2u;
    case BI_SOCK_CLOSE: return argc == 1u;
    case BI_SOCK_ERROR: return argc == 1u;
    case BI_NET_WATCH: return argc == 2u;
    case BI_NET_WAIT: return argc == 1u;
    case BI_NET_READY: return argc == 1u;
    case BI_INT:
    case BI_I8:
    case BI_I16:
    case BI_I32:
    case BI_I64:
    case BI_U8:
    case BI_U16:
    case BI_U32:
    case BI_U64:
    case BI_F32:
    case BI_F64:
    case BI_SQRT:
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
    case BI_LOG2:
    case BI_LOG10:
    case BI_LOG1P:
    case BI_SIN:
    case BI_COS:
    case BI_TAN:
    case BI_ASIN:
    case BI_ACOS:
    case BI_ATAN:
    case BI_SINH:
    case BI_COSH:
    case BI_TANH:
    case BI_ASINH:
    case BI_ACOSH:
    case BI_ATANH:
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
    case BI_ISQRT:
      return argc == 1u;
    case BI_LOG:
      return argc == 1u || argc == 2u;
    case BI_ATAN2:
    case BI_POW:
    case BI_FMOD:
    case BI_REMAINDER:
    case BI_COPYSIGN:
    case BI_LDEXP:
    case BI_SCALBN:
    case BI_IMUL:
    case BI_NEXTAFTER:
      return argc == 2u;
    case BI_FMA:
    case BI_CLAMP:
      return argc == 3u;
    case BI_HYPOT:
    case BI_GCD:
    case BI_LCM:
    case BI_MIN:
    case BI_MAX:
      return argc <= 255u;
    case BI_ISCLOSE:
      return argc >= 2u && argc <= 4u;
    case BI_PROC_SPAWN:
    case BI_PROC_WAIT:
    case BI_PROC_TRY_WAIT:
      return argc == 1u;
    case BI_PROC_KILL:
      return argc == 2u;
    case BI_STR_REPLACE:
      return argc == 3u;
    case BI_STR_COUNT:
      return argc == 2u;
    case BI_SEQ_GET:
      return argc == 2u;
    case BI_ARRAY_CONCAT:
      return argc == 2u;
    case BI_SEQ_SLICE:
      return argc == 2u;
    case BI_SEQ_GET_OPT:
    case BI_OBJ_GET_OPT:
      return argc == 2u;
    case BI_OBJ_REST:
      return argc == 2u;
    case BI_OBJECT_MERGE:
      return argc == 2u;
    case BI_OBJECT_PUT:
      return argc == 3u;
    case BI_TYPE_CHECK:
      return argc == 2u;
    case BI_REGEX_NEW:
      return argc == 1u || argc == 2u;
    case BI_REGEX_MATCH:
    case BI_REGEX_SEARCH:
    case BI_REGEX_FIND:
    case BI_REGEX_INDEX:
      return argc == 2u;
    case BI_REGEX_REPLACE:
      return argc == 3u;
    case BI_REGEX_SPLIT:
      return argc == 2u;
    case BI_AWAIT:
    case BI_YIELD:
    case BI_COROUTINE_DONE:
    case BI_JOIN:
      return argc == 1u;
    case BI_SPAWN:
      return argc == 2u;
    case BI_RESUME:
      return argc == 1u || argc == 2u;
    case BI_SEND:
      return argc == 2u;
    case BI_INT_ARRAY:
    case BI_I8_ARRAY:
    case BI_I16_ARRAY:
    case BI_I32_ARRAY:
    case BI_I64_ARRAY:
    case BI_U8_ARRAY:
    case BI_U16_ARRAY:
    case BI_U32_ARRAY:
    case BI_U64_ARRAY:
    case BI_F32_ARRAY:
    case BI_F64_ARRAY:
    case BI_BYTE_ARRAY:
    case BI_UINT_ARRAY:
    case BI_FLOAT_ARRAY:
    case BI_DOUBLE_ARRAY:
    case BI_INT8_ARRAY:
    case BI_INT16_ARRAY:
    case BI_INT32_ARRAY:
    case BI_INT64_ARRAY:
    case BI_UINT8_ARRAY:
    case BI_UINT16_ARRAY:
    case BI_UINT32_ARRAY:
    case BI_UINT64_ARRAY:
    case BI_FLOAT32_ARRAY:
    case BI_FLOAT64_ARRAY:
      return argc == 1u || argc == 2u;
    case BI_STR_ARG:
      return argc == 0u;
    case BI_READ_FILE:
    case BI_MD5_HEX:
    case BI_JSON_PARSE:
    case BI_JSON_STRINGIFY:
      return argc == 1u;
    case BI_MAP_NEW:
      return argc <= 254u && (argc % 2u) == 0u;
    case BI_MAP_SET:
      return argc == 3u;
    case BI_MAP_GET:
    case BI_MAP_HAS:
    case BI_MAP_DELETE:
      return argc == 2u;
    case BI_MAP_KEYS:
    case BI_MAP_VALUES:
      return argc == 1u;
    case BI_PROC_RUN:
    case BI_PROC_START:
      return argc >= 1u && argc <= 4u;
    case BI_PROC_WAIT_HANDLE:
      return argc == 1u || argc == 2u;
    case BI_PROC_KILL_HANDLE:
      return argc == 1u || argc == 2u;
    case BI_FD_READ:
      return argc == 1u || argc == 2u;
    case BI_FD_WRITE:
      return argc == 2u;
    case BI_FD_CLOSE:
    case BI_ENV_GET:
    case BI_CHDIR:
    case BI_SLEEP_MS:
    case BI_FILE_STAT:
    case BI_LIST_DIR:
    case BI_PATH_EXISTS:
    case BI_REMOVE_FILE:
    case BI_MAKE_DIR:
    case BI_REMOVE_DIR:
    case BI_SHA256_HEX:
    case BI_BASE64_ENCODE:
    case BI_BASE64_DECODE:
    case BI_URL_ENCODE:
    case BI_URL_DECODE:
      return argc == 1u;
    case BI_ENV_SET:
    case BI_WRITE_FILE:
    case BI_APPEND_FILE:
    case BI_RENAME_FILE:
      return argc == 2u;
    case BI_ENV_ALL:
    case BI_GETCWD:
    case BI_GETPID:
    case BI_PLATFORM:
    case BI_NOW_MS:
    case BI_NOW_US:
    case BI_MONOTONIC_MS:
      return argc == 0u;
    case BI_PATH_JOIN:
      return argc <= 255u;
    case BI_PATH_DIRNAME:
    case BI_PATH_BASENAME:
    case BI_PATH_EXTNAME:
    case BI_PATH_IS_ABS:
    case BI_PATH_NORMALIZE:
    case BI_RANDOM_BYTES:
      return argc == 1u;
    case BI_HTTP_GET:
      return argc == 1u || argc == 2u;
    case BI_HTTP_POST:
      return argc >= 1u && argc <= 3u;
    case BI_NESTED_SET:
      return argc == 4u;
    case BI_PTHREAD_SPAWN:
      return argc >= 1u && argc <= 255u;
    case BI_MUTEX_LOCK:
    case BI_MUTEX_TRYLOCK:
    case BI_MUTEX_UNLOCK:
    case BI_MUTEX_FREE:
    case BI_COND_SIGNAL:
    case BI_COND_BROADCAST:
    case BI_COND_FREE:
    case BI_ATOMIC_LOAD:
    case BI_ATOMIC_FREE:
      return argc == 1u;
    case BI_PTHREAD_JOIN:
      return argc == 1u || argc == 2u;
    case BI_PTHREAD_SELF:
    case BI_PTHREAD_YIELD:
      return argc == 0u;
    case BI_MUTEX_NEW:
    case BI_COND_NEW:
      return argc <= 1u;
    case BI_COND_WAIT:
      return argc == 2u;
    case BI_ATOMIC_NEW:
      return argc <= 1u;
    case BI_ATOMIC_STORE:
    case BI_ATOMIC_ADD:
    case BI_ATOMIC_SUB:
    case BI_ATOMIC_EXCHANGE:
      return argc == 2u;
    case BI_ATOMIC_CAS:
      return argc == 3u;
    case BI_RUN_EVENT_LOOP:
      return argc <= 1u;
    case BI_SLEEP_ASYNC:
    case BI_TASK_DONE:
    case BI_TASK_CANCEL:
    case BI_AWAIT_ALL:
    case BI_AWAIT_ANY:
      return argc == 1u;
    case BI_AWAIT_TIMEOUT:
      return argc == 2u;
    case BI_ASYNC_PENDING:
      return argc == 0u;
    case BI_RAW_ALLOC:
      return argc == 2u;
    case BI_RAW_NULL:
      return argc == 1u;
    case BI_RAW_PTR_OF:
    case BI_RAW_FREE_MEMORY:
    case BI_RAW_ADDRESS:
      return argc == 1u;
    case BI_RAW_SLICE_OF:
      return argc == 2u;
    case BI_RAW_PTR_FROM_ADDRESS:
      return argc == 2u;
    case BI_RAW_SLICE_FROM_ADDRESS:
      return argc == 3u;
    default: return false;
  }
}

static bool numeric_builtin_kind(uint32_t bid, TjNumKind *out) {
  switch (bid) {
    case BI_INT: *out = NUM_INT29; return true;
    case BI_I8: *out = NUM_I8; return true;
    case BI_I16: *out = NUM_I16; return true;
    case BI_I32: *out = NUM_I32; return true;
    case BI_I64: *out = NUM_I64; return true;
    case BI_U8: *out = NUM_U8; return true;
    case BI_U16: *out = NUM_U16; return true;
    case BI_U32: *out = NUM_U32; return true;
    case BI_U64: *out = NUM_U64; return true;
    case BI_F32: *out = NUM_F32; return true;
    case BI_F64: *out = NUM_F64; return true;
    default: return false;
  }
}

static bool extract_literal_number(Expr *e, bool *is_float, __int128 *iv,
                                   double *dv) {
  if (e->kind == EX_INT) {
    if (num_kind_is_float_c(e->as.inum.kind)) {
      *is_float = true;
      *dv = (double)e->as.inum.uval;
    } else {
      *is_float = false;
      *iv = (__int128)e->as.inum.uval;
    }
    return true;
  }
  if (e->kind == EX_FLOAT) {
    *is_float = true;
    *dv = e->as.fnum.fval;
    return true;
  }
  if (e->kind == EX_UNARY && e->as.unary.op == UOP_NEG) {
    Expr *child = e->as.unary.e;
    if (child->kind == EX_FLOAT) {
      *is_float = true;
      *dv = -child->as.fnum.fval;
      return true;
    }
    if (child->kind == EX_INT) {
      TjNumKind kind = child->as.inum.kind;
      if (num_kind_is_float_c(kind)) {
        *is_float = true;
        *dv = -(double)child->as.inum.uval;
        return true;
      }
      bool is_unsigned = kind == NUM_U8 || kind == NUM_U16 ||
                         kind == NUM_U32 || kind == NUM_U64;
      if (!is_unsigned) {
        *is_float = false;
        *iv = -(__int128)child->as.inum.uval;
        return true;
      }
    }
  }
  return false;
}

static bool try_compile_numeric_conversion(FC *fc, uint32_t bid, Expr *arg,
                                           uint8_t dst, int line) {
  TjNumKind target;
  if (!numeric_builtin_kind(bid, &target)) {
    return false;
  }
  bool is_float = false;
  __int128 iv = 0;
  double dv = 0.0;
  if (!extract_literal_number(arg, &is_float, &iv, &dv)) {
    return false;
  }
  CC *cc = fc->cc;
  if (num_kind_is_float_c(target)) {
    double d = is_float ? dv : (double)iv;
    uint16_t ci = add_const_float(cc, target, d, line);
    emit_const_into(fc, dst, ci);
    return true;
  }
  __int128 value;
  if (is_float) {
    if (isnan(dv) || isinf(dv)) {
      cerror(cc, line, "cannot convert non-finite float to %s",
             num_kind_name_c(target));
    }
    double t = trunc(dv);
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
      default: cerror(cc, line, "internal error: bad conversion target");
    }
    if ((long double)t < minv || (long double)t >= max_exclusive) {
      cerror(cc, line, "float value is out of range for %s",
             num_kind_name_c(target));
    }
    if (target == NUM_U64) {
      value = (__int128)(uint64_t)t;
    } else {
      value = (__int128)(int64_t)t;
    }
  } else {
    value = iv;
  }
  emit_int_literal(fc, dst, target, value, line);
  return true;
}

static void emit_builtin_call_regs(FC *fc, uint8_t dst, uint32_t bid,
                                   const uint8_t *args, uint32_t argc,
                                   int line) {
  uint8_t mark = fc->reg_top;
  uint8_t base = mark;
  for (uint32_t i = 0; i < argc; i++) {
    uint8_t r = alloc_reg(fc, line);
    if (r != args[i]) {
      emit_byte(fc, OP_MOV);
      emit_byte(fc, r);
      emit_byte(fc, args[i]);
    }
  }
  uint16_t fid = (uint16_t)(TJ_BUILTIN_BASE | bid);
  emit_byte(fc, OP_CALL);
  emit_byte(fc, dst);
  emit_byte(fc, base);
  emit_byte(fc, (uint8_t)argc);
  emit_byte(fc, (uint8_t)(fid & 0xFF));
  emit_byte(fc, (uint8_t)(fid >> 8));
  reset_regs(fc, mark);
}

static bool type_name_is_primitive(const char *s, uint32_t len) {
  static const char *names[] = {
      "any",   "number", "float", "int",   "i8",    "i16", "i32",
      "i64",   "u8",     "u16",   "u32",   "u64",   "f32", "f64",
      "bool",  "string", "array", "object", "function", "nil",
      "int_array", "i8_array", "i16_array", "i32_array", "i64_array",
      "u8_array", "u16_array", "u32_array", "u64_array", "f32_array",
      "f64_array", "byte_array", "uint_array", "float_array",
      "double_array", "int8_array", "int16_array", "int32_array",
      "int64_array", "uint8_array", "uint16_array", "uint32_array",
      "uint64_array", "float32_array", "float64_array",
      "raw_ptr", "raw_slice", "raw_memory_ptr", "raw_memory_slice"};
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    if (name_eq(s, len, names[i], (uint32_t)strlen(names[i]))) {
      return true;
    }
  }
  return false;
}

static TypeDecl *find_type_decl(CC *cc, Name name) {
  for (uint32_t i = 0; i < cc->ntypes; i++) {
    if (name_eq(cc->types[i]->name.s, cc->types[i]->name.len, name.s,
                name.len)) {
      return cc->types[i];
    }
  }
  return NULL;
}

static TjNumKind cc_raw_elem_kind(CC *cc, TypeNode *t, int line) {
  for (int depth = 0; t && depth < 16; depth++) {
    if (t->kind != TY_NAMED || t->nparams != 0) {
      cerror(cc, line,
             "raw memory element type must be a concrete numeric type");
    }
    TypeDecl *alias = find_type_decl(cc, t->name);
    if (alias) {
      t = alias->type;
      continue;
    }
    static const struct {
      const char *name;
      TjNumKind kind;
    } names[] = {
        {"int", NUM_INT29}, {"i8", NUM_I8},   {"i16", NUM_I16},
        {"i32", NUM_I32},   {"i64", NUM_I64}, {"u8", NUM_U8},
        {"u16", NUM_U16},   {"u32", NUM_U32}, {"u64", NUM_U64},
        {"f32", NUM_F32},   {"f64", NUM_F64},
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
      if (name_eq(t->name.s, t->name.len, names[i].name,
                  (uint32_t)strlen(names[i].name))) {
        return names[i].kind;
      }
    }
    break;
  }
  cerror(cc, line, "raw memory element type must be a concrete numeric type");
  return NUM_NONE;
}

static bool is_known_class(CC *cc, Name name) {
  for (uint32_t i = 0; i < cc->nclasses; i++) {
    ClassDecl *c = cc->classes[i].decl;
    if (name_eq(c->name.s, c->name.len, name.s, name.len)) {
      return true;
    }
  }
  return false;
}

static bool is_known_ffi_struct(CC *cc, Name name) {
  for (uint32_t i = 0; i < cc->nffi_types; i++) {
    if (name_eq(cc->ffi_types[i].s, cc->ffi_types[i].len, name.s,
                name.len)) {
      return true;
    }
  }
  return false;
}

static void type_append_text(char *buf, size_t cap, size_t *len,
                             const char *s, size_t n) {
  if (*len + n + 1u > cap) {
    return;
  }
  memcpy(buf + *len, s, n);
  *len += n;
  buf[*len] = '\0';
}

static void type_to_buffer(CC *cc, TypeNode *t, char *buf, size_t cap,
                           size_t *len, int depth, int line) {
  if (!t) {
    type_append_text(buf, cap, len, "any", 3);
    return;
  }
  if (depth > 32) {
    cerror(cc, line, "recursive type alias");
  }
  switch (t->kind) {
    case TY_ARRAY:
      type_append_text(buf, cap, len, "array<", 6);
      type_to_buffer(cc, t->elem, buf, cap, len, depth + 1, line);
      type_append_text(buf, cap, len, ">", 1);
      return;
    case TY_NULLABLE:
      type_append_text(buf, cap, len, "optional<", 9);
      type_to_buffer(cc, t->elem, buf, cap, len, depth + 1, line);
      type_append_text(buf, cap, len, ">", 1);
      return;
    case TY_NAMED: {
      TypeDecl *alias = find_type_decl(cc, t->name);
      if (alias) {
        type_to_buffer(cc, alias->type, buf, cap, len, depth + 1, line);
        return;
      }
      if (t->nparams) {
        if (name_is_literal(t->name, "array") && t->nparams == 1u) {
          type_append_text(buf, cap, len, "array<", 6);
          type_to_buffer(cc, t->params[0], buf, cap, len, depth + 1, line);
          type_append_text(buf, cap, len, ">", 1);
          return;
        }
        if ((name_is_literal(t->name, "optional") ||
             name_is_literal(t->name, "Option")) &&
            t->nparams == 1u) {
          type_append_text(buf, cap, len, "optional<", 9);
          type_to_buffer(cc, t->params[0], buf, cap, len, depth + 1, line);
          type_append_text(buf, cap, len, ">", 1);
          return;
        }
        if ((name_is_literal(t->name, "task") ||
             name_is_literal(t->name, "Task")) &&
            t->nparams == 1u) {
          type_append_text(buf, cap, len, "task<", 5);
          type_to_buffer(cc, t->params[0], buf, cap, len, depth + 1, line);
          type_append_text(buf, cap, len, ">", 1);
          return;
        }
        if ((name_is_literal(t->name, "coroutine") ||
             name_is_literal(t->name, "Coroutine")) &&
            t->nparams == 1u) {
          type_append_text(buf, cap, len, "coroutine<", 10);
          type_to_buffer(cc, t->params[0], buf, cap, len, depth + 1, line);
          type_append_text(buf, cap, len, ">", 1);
          return;
        }
        if ((name_is_literal(t->name, "raw_ptr") ||
             name_is_literal(t->name, "raw_memory_ptr")) &&
            t->nparams == 1u) {
          type_append_text(buf, cap, len, "raw_ptr<", 8);
          type_to_buffer(cc, t->params[0], buf, cap, len, depth + 1, line);
          type_append_text(buf, cap, len, ">", 1);
          return;
        }
        if ((name_is_literal(t->name, "raw_slice") ||
             name_is_literal(t->name, "raw_memory_slice")) &&
            t->nparams == 1u) {
          type_append_text(buf, cap, len, "raw_slice<", 10);
          type_to_buffer(cc, t->params[0], buf, cap, len, depth + 1, line);
          type_append_text(buf, cap, len, ">", 1);
          return;
        }
        cerror(cc, line, "unsupported generic type '%.*s'",
               (int)t->name.len, t->name.s);
      }
      Name base = t->name;
      for (uint32_t k = t->name.len; k-- > 0;) {
        if (t->name.s[k] == '.') {
          base.s = t->name.s + k + 1u;
          base.len = t->name.len - k - 1u;
          break;
        }
      }
      if (!type_name_is_primitive(t->name.s, t->name.len) &&
          !is_known_class(cc, base) && !is_known_ffi_struct(cc, base)) {
        cerror(cc, line, "unknown type '%.*s'", (int)t->name.len,
               t->name.s);
      }
      type_append_text(buf, cap, len, t->name.s, t->name.len);
      return;
    }
  }
}

static void emit_type_check(FC *fc, uint8_t reg, TypeNode *type, int line) {
  if (!type) {
    return;
  }
  CC *cc = fc->cc;
  char tbuf[256];
  tbuf[0] = '\0';
  size_t tlen = 0;
  type_to_buffer(cc, type, tbuf, sizeof(tbuf), &tlen, 0, line);
  uint16_t ci = add_const_string(cc, tbuf, (uint32_t)tlen, line);
  uint8_t base = fc->reg_top;
  uint8_t strr = alloc_reg(fc, line);
  emit_const_into(fc, strr, ci);
  uint8_t out = alloc_reg(fc, line);
  uint8_t args[2] = {reg, strr};
  emit_builtin_call_regs(fc, out, BI_TYPE_CHECK, args, 2u, line);
  if (out != reg) {
    emit_byte(fc, OP_MOV);
    emit_byte(fc, reg);
    emit_byte(fc, out);
  }
  reset_regs(fc, base);
}

static uint8_t compile_runtime_array(FC *fc, Expr **items, uint32_t count,
                                     int line) {
  CC *cc = fc->cc;
  uint8_t acc = alloc_reg(fc, line);
  emit_byte(fc, OP_ARRAY);
  emit_byte(fc, acc);
  emit_byte(fc, fc->reg_top);
  emit_byte(fc, 0);
  uint32_t i = 0;
  while (i < count) {
    if (items[i]->kind == EX_SPREAD) {
      uint8_t val = compile_expr(fc, items[i]->as.spread);
      uint8_t args[2] = {acc, val};
      emit_builtin_call_regs(fc, acc, BI_ARRAY_CONCAT, args, 2u, line);
      reset_regs(fc, (uint8_t)(acc + 1u));
      i++;
      continue;
    }
    uint8_t chunk = alloc_reg(fc, line);
    uint8_t base = fc->reg_top;
    uint32_t n = 0;
    while (i < count && items[i]->kind != EX_SPREAD && n < 255u) {
      uint8_t r = compile_expr(fc, items[i]);
      if (r != (uint8_t)(base + n)) {
        cerror(cc, line,
               "internal compiler error: non-contiguous spread array items");
      }
      i++;
      n++;
    }
    emit_byte(fc, OP_ARRAY);
    emit_byte(fc, chunk);
    emit_byte(fc, base);
    emit_byte(fc, (uint8_t)n);
    uint8_t args[2] = {acc, chunk};
    emit_builtin_call_regs(fc, acc, BI_ARRAY_CONCAT, args, 2u, line);
    reset_regs(fc, (uint8_t)(acc + 1u));
  }
  return acc;
}

static bool expr_list_has_spread(Expr **items, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    if (items[i]->kind == EX_SPREAD) {
      return true;
    }
  }
  return false;
}

static void compile_pattern_bind(FC *fc, Pattern *pat, uint8_t src,
                                 int line);

static void compile_pattern_bind(FC *fc, Pattern *pat, uint8_t src,
                                 int line) {
  CC *cc = fc->cc;
  switch (pat->kind) {
    case PAT_IDENT: {
      uint8_t dst = alloc_reg(fc, line);
      if (pat->def) {
        uint8_t miss = alloc_reg(fc, line);
        uint16_t mci = add_const_value(cc, TJ_MISSING, line);
        emit_const_into(fc, miss, mci);
        uint8_t cmp = alloc_reg(fc, line);
        emit_byte(fc, OP_EQ);
        emit_byte(fc, cmp);
        emit_byte(fc, src);
        emit_byte(fc, miss);
        uint32_t jdef = emit_jump(fc, OP_JNZ, true, cmp, line);
        emit_byte(fc, OP_MOV);
        emit_byte(fc, dst);
        emit_byte(fc, src);
        uint32_t jend = emit_jump(fc, OP_JMP, false, 0, line);
        patch_jump(fc, jdef, cc->p->code_len, line);
        uint8_t dr = compile_expr(fc, pat->def);
        if (dr != dst) {
          emit_byte(fc, OP_MOV);
          emit_byte(fc, dst);
          emit_byte(fc, dr);
        }
        reset_regs(fc, (uint8_t)(dst + 1u));
        patch_jump(fc, jend, cc->p->code_len, line);
      } else {
        uint8_t miss = alloc_reg(fc, line);
        uint16_t mci = add_const_value(cc, TJ_MISSING, line);
        emit_const_into(fc, miss, mci);
        uint8_t cmp = alloc_reg(fc, line);
        emit_byte(fc, OP_EQ);
        emit_byte(fc, cmp);
        emit_byte(fc, src);
        emit_byte(fc, miss);
        uint32_t jnot = emit_jump(fc, OP_JZ, true, cmp, line);
        uint16_t nci = add_const_value(cc, TJ_NIL, line);
        emit_const_into(fc, dst, nci);
        uint32_t jend = emit_jump(fc, OP_JMP, false, 0, line);
        patch_jump(fc, jnot, cc->p->code_len, line);
        emit_byte(fc, OP_MOV);
        emit_byte(fc, dst);
        emit_byte(fc, src);
        patch_jump(fc, jend, cc->p->code_len, line);
      }
      reset_regs(fc, (uint8_t)(dst + 1u));
      add_local(fc, pat->as.ident, dst, line);
      break;
    }
    case PAT_ARRAY: {
      for (uint32_t i = 0; i < pat->as.arr.count; i++) {
        Pattern *item = pat->as.arr.items[i];
        uint8_t tmp = alloc_reg(fc, line);
        uint8_t args[2];
        args[0] = src;
        uint8_t idxr = alloc_reg(fc, line);
        uint16_t ici = add_const_value(cc, tj_make_int((int32_t)i), line);
        emit_const_into(fc, idxr, ici);
        args[1] = idxr;
        emit_builtin_call_regs(fc, tmp,
                               item->rest ? BI_SEQ_SLICE : BI_SEQ_GET_OPT,
                               args, 2u, line);
        compile_pattern_bind(fc, item, tmp, pat->line);
      }
      break;
    }
    case PAT_OBJECT: {
      for (uint32_t i = 0; i < pat->as.obj.count; i++) {
        uint16_t key = add_key(cc, pat->as.obj.keys[i], pat->line);
        uint8_t tmp = alloc_reg(fc, line);
        uint8_t keyr = alloc_reg(fc, line);
        uint16_t kci = add_const_value(cc, tj_make_int((int32_t)key),
                                       pat->line);
        emit_const_into(fc, keyr, kci);
        uint8_t args[2] = {src, keyr};
        emit_builtin_call_regs(fc, tmp, BI_OBJ_GET_OPT, args, 2u, pat->line);
        compile_pattern_bind(fc, pat->as.obj.vals[i], tmp, pat->line);
      }
      if (pat->as.obj.rest) {
        uint8_t keyarr = alloc_reg(fc, line);
        uint8_t kbase = fc->reg_top;
        uint32_t nkeys = pat->as.obj.count;
        for (uint32_t i = 0; i < nkeys; i++) {
          uint16_t key = add_key(cc, pat->as.obj.keys[i], pat->line);
          uint8_t kr = alloc_reg(fc, line);
          uint16_t kci = add_const_value(cc, tj_make_int((int32_t)key),
                                         pat->line);
          emit_const_into(fc, kr, kci);
        }
        emit_byte(fc, OP_ARRAY);
        emit_byte(fc, keyarr);
        emit_byte(fc, kbase);
        emit_byte(fc, (uint8_t)nkeys);
        uint8_t tmp = alloc_reg(fc, line);
        uint8_t args[2] = {src, keyarr};
        emit_builtin_call_regs(fc, tmp, BI_OBJ_REST, args, 2u, pat->line);
        compile_pattern_bind(fc, pat->as.obj.rest, tmp, pat->line);
      }
      break;
    }
  }
}

static bool is_module_name(CC *cc, Name name) {
  for (uint32_t i = 0; i < cc->nmodules; i++) {
    if (name_eq(cc->modules[i].s, cc->modules[i].len, name.s, name.len)) {
      return true;
    }
  }
  return false;
}

static uint8_t emit_module_object(FC *fc, int line) {
  uint8_t reg = alloc_reg(fc, line);
  if (fc->has_module_reg) {
    emit_byte(fc, OP_MOV);
    emit_byte(fc, reg);
    emit_byte(fc, fc->module_reg);
  } else if (fc->module_cap >= 0) {
    emit_byte(fc, OP_GETCAP);
    emit_byte(fc, reg);
    emit_byte(fc, (uint8_t)fc->module_cap);
  } else {
    cerror(fc->cc, line, "internal compiler error: missing module object");
  }
  return reg;
}

static void emit_module_prop_get(FC *fc, uint8_t dst, Name name, int line) {
  uint16_t key = add_key(fc->cc, name, line);
  uint8_t obj = emit_module_object(fc, line);
  emit_byte(fc, OP_GETPROP);
  emit_byte(fc, dst);
  emit_byte(fc, obj);
  emit_byte(fc, (uint8_t)(key & 0xFF));
  emit_byte(fc, (uint8_t)(key >> 8));
  reset_regs(fc, obj);
}

static void emit_module_prop_set(FC *fc, uint8_t val, Name name, int line) {
  uint16_t key = add_key(fc->cc, name, line);
  uint8_t obj = emit_module_object(fc, line);
  emit_byte(fc, OP_SETPROP);
  emit_byte(fc, obj);
  emit_byte(fc, val);
  emit_byte(fc, (uint8_t)(key & 0xFF));
  emit_byte(fc, (uint8_t)(key >> 8));
  reset_regs(fc, obj);
}

static uint8_t compile_expr(FC *fc, Expr *e) {
  CC *cc = fc->cc;
  int line = e->line;
  uint8_t dst = alloc_reg(fc, line);
  uint8_t after_dst = (uint8_t)(dst + 1);
  TjValue cv;

  switch (e->kind) {
    case EX_INT:
    case EX_FLOAT:
      (void)compile_literal_expr(fc, e, dst);
      break;
    case EX_BOOL:
    case EX_NIL: {
      cv = (e->kind == EX_BOOL)
               ? (e->as.bval ? TJ_TRUE : TJ_FALSE)
               : TJ_NIL;
      uint16_t ci = add_const_value(cc, cv, line);
      emit_const_into(fc, dst, ci);
      break;
    }
    case EX_STR: {
      uint16_t ci = add_const_string(cc, e->as.str.s, e->as.str.len, line);
      emit_const_into(fc, dst, ci);
      break;
    }
    case EX_REGEX: {
      uint8_t base = fc->reg_top;
      uint8_t pr = alloc_reg(fc, line);
      uint16_t pci = add_const_string(cc, e->as.regex_e.pattern,
                                      e->as.regex_e.pattern_len, line);
      emit_const_into(fc, pr, pci);
      uint8_t fr = alloc_reg(fc, line);
      uint16_t fci = add_const_string(cc, e->as.regex_e.flags,
                                      e->as.regex_e.flags_len, line);
      emit_const_into(fc, fr, fci);
      uint8_t args[2] = {pr, fr};
      emit_builtin_call_regs(fc, dst, BI_REGEX_NEW, args, 2u, line);
      reset_regs(fc, base);
      break;
    }
    case EX_IDENT: {
      Local *loc = find_local(fc, e->as.ident);
      if (loc) {
        if (loc->is_capture) {
          emit_byte(fc, OP_GETCAP);
          emit_byte(fc, dst);
          emit_byte(fc, loc->cap_idx);
        } else {
          emit_byte(fc, OP_MOV);
          emit_byte(fc, dst);
          emit_byte(fc, loc->reg);
        }
        break;
      }
      int fid = find_func(cc, e->as.ident.s, e->as.ident.len);
      uint32_t bid = 0;
      if (is_module_name(cc, e->as.ident)) {
        uint16_t key = add_key(cc, e->as.ident, line);
        emit_byte(fc, OP_GETGLOBAL);
        emit_byte(fc, dst);
        emit_byte(fc, (uint8_t)(key & 0xFF));
        emit_byte(fc, (uint8_t)(key >> 8));
      } else if (fid >= 0) {
        emit_byte(fc, OP_CLOSURE);
        emit_byte(fc, dst);
        emit_byte(fc, 0);
        emit_byte(fc, 0);
        emit_byte(fc, (uint8_t)(fid & 0xFF));
        emit_byte(fc, (uint8_t)((fid >> 8) & 0xFF));
      } else if (builtin_info(cc, e->as.ident, &bid)) {
        uint32_t bfid = TJ_BUILTIN_BASE | bid;
        emit_byte(fc, OP_CLOSURE);
        emit_byte(fc, dst);
        emit_byte(fc, 0);
        emit_byte(fc, 0);
        emit_byte(fc, (uint8_t)(bfid & 0xFF));
        emit_byte(fc, (uint8_t)((bfid >> 8) & 0xFF));
      } else if (fc->in_module) {
        emit_module_prop_get(fc, dst, e->as.ident, line);
      } else {
        cerror(cc, line, "undefined variable '%.*s'", (int)e->as.ident.len,
               e->as.ident.s);
      }
      break;
    }
    case EX_UNARY: {
      if (e->as.unary.op == UOP_NEG && compile_literal_expr(fc, e, dst)) {
        break;
      }
      uint8_t src = compile_expr(fc, e->as.unary.e);
      emit_byte(fc, e->as.unary.op == UOP_NEG ? OP_NEG : OP_NOT);
      emit_byte(fc, dst);
      emit_byte(fc, src);
      break;
    }
    case EX_BINARY: {
      BOp bop = binary_op_from_node(e);
      if (bop == BOP_AND || bop == BOP_OR) {
        uint8_t lhs = compile_expr(fc, e->as.binary.l);
        emit_byte(fc, OP_NOT);
        emit_byte(fc, dst);
        emit_byte(fc, lhs);
        emit_byte(fc, OP_NOT);
        emit_byte(fc, dst);
        emit_byte(fc, dst);
        reset_regs(fc, after_dst);
        uint8_t jop = (bop == BOP_AND) ? OP_JZ : OP_JNZ;
        uint32_t jp = emit_jump(fc, jop, true, dst, line);
        uint8_t rhs = compile_expr(fc, e->as.binary.r);
        emit_byte(fc, OP_NOT);
        emit_byte(fc, dst);
        emit_byte(fc, rhs);
        emit_byte(fc, OP_NOT);
        emit_byte(fc, dst);
        emit_byte(fc, dst);
        reset_regs(fc, after_dst);
        patch_jump(fc, jp, cc->p->code_len, line);
        break;
      }
      uint8_t lhs = compile_expr(fc, e->as.binary.l);
      uint8_t rhs = compile_expr(fc, e->as.binary.r);
      uint8_t op = binopcode(bop);
      emit_byte(fc, op);
      emit_byte(fc, dst);
      emit_byte(fc, lhs);
      emit_byte(fc, rhs);
      break;
    }
    case EX_CALL: {
      TypeNode *type_arg = expr_call_type_arg(e);
      bool has_spread = expr_list_has_spread(e->as.call.args, e->aux);
      Local *local_callee = find_local(fc, e->as.call.callee);
      if (local_callee) {
        uint8_t fnreg = alloc_reg(fc, line);
        if (local_callee->is_capture) {
          emit_byte(fc, OP_GETCAP);
          emit_byte(fc, fnreg);
          emit_byte(fc, local_callee->cap_idx);
        } else {
          emit_byte(fc, OP_MOV);
          emit_byte(fc, fnreg);
          emit_byte(fc, local_callee->reg);
        }
        if (has_spread) {
          uint8_t arr =
              compile_runtime_array(fc, e->as.call.args, e->aux, line);
          emit_byte(fc, OP_CALLVA);
          emit_byte(fc, dst);
          emit_byte(fc, fnreg);
          emit_byte(fc, arr);
          break;
        }
        if (e->aux > 255u) {
          cerror(cc, line, "too many arguments");
        }
        uint8_t base = fc->reg_top;
        for (uint32_t i = 0; i < e->aux; i++) {
          uint8_t ar = compile_expr(fc, e->as.call.args[i]);
          if (ar != (uint8_t)(base + i)) {
            cerror(cc, line,
                   "internal compiler error: non-contiguous call args");
          }
        }
        emit_byte(fc, OP_CALLV);
        emit_byte(fc, dst);
        emit_byte(fc, fnreg);
        emit_byte(fc, base);
        emit_byte(fc, (uint8_t)e->aux);
        break;
      }
      uint32_t fid = 0;
      int uf = find_func(cc, e->as.call.callee.s, e->as.call.callee.len);
      uint32_t bid = 0;
      bool module_callee = false;
      if (uf >= 0) {
        TjFunc *callee = &cc->p->funcs[uf];
        if (has_spread) {
          /* Arity is checked dynamically after the spread is expanded. */
        } else if (callee->min_arity == callee->arity && !callee->variadic) {
          if (e->aux != callee->arity) {
            cerror(cc, line,
                   "function '%.*s' expects %u argument%s, got %u",
                   (int)e->as.call.callee.len, e->as.call.callee.s,
                   callee->arity, callee->arity == 1u ? "" : "s",
                   e->aux);
          }
        } else if (e->aux < callee->min_arity ||
                   (!callee->variadic &&
                    e->aux > callee->arity)) {
          cerror(cc, line,
                 "function '%.*s' expects %u..%u arguments, got %u",
                 (int)e->as.call.callee.len, e->as.call.callee.s,
                 callee->min_arity,
                 callee->variadic ? 255u : (uint32_t)callee->arity,
                 e->aux);
        }
        fid = (uint32_t)uf;
      } else if (builtin_info(cc, e->as.call.callee, &bid)) {
        if (bid == BI_RAW_ALLOC || bid == BI_RAW_NULL ||
            bid == BI_RAW_PTR_FROM_ADDRESS ||
            bid == BI_RAW_SLICE_FROM_ADDRESS) {
          if (has_spread) {
            cerror(cc, line, "%.*s does not support spread arguments",
                   (int)e->as.call.callee.len, e->as.call.callee.s);
          }
          if (!type_arg) {
            cerror(cc, line, "%.*s requires a type argument",
                   (int)e->as.call.callee.len, e->as.call.callee.s);
          }
          if (bid == BI_RAW_ALLOC && e->aux != 1u) {
            cerror(cc, line, "raw_alloc expects 1 argument");
          }
          if (bid == BI_RAW_NULL && e->aux != 0u) {
            cerror(cc, line, "raw_null expects 0 arguments");
          }
          if (bid == BI_RAW_PTR_FROM_ADDRESS &&
              e->aux != 1u) {
            cerror(cc, line,
                   "raw_ptr_from_address expects 1 argument");
          }
          if (bid == BI_RAW_SLICE_FROM_ADDRESS &&
              e->aux != 2u) {
            cerror(cc, line,
                   "raw_slice_from_address expects 2 arguments");
          }
        } else if (!has_spread &&
                   !tj_builtin_arity_ok(bid, e->aux)) {
          cerror(cc, line, "wrong number of arguments for builtin '%.*s'",
                 (int)e->as.call.callee.len, e->as.call.callee.s);
        }
        fid = TJ_BUILTIN_BASE | bid;
      } else if (fc->in_module) {
        module_callee = true;
      } else {
        cerror(cc, line, "undefined function '%.*s'",
               (int)e->as.call.callee.len, e->as.call.callee.s);
      }
      if (module_callee) {
        uint8_t fnreg = alloc_reg(fc, line);
        emit_module_prop_get(fc, fnreg, e->as.call.callee, line);
        if (has_spread) {
          uint8_t arr = compile_runtime_array(fc, e->as.call.args,
                                              e->aux, line);
          emit_byte(fc, OP_CALLVA);
          emit_byte(fc, dst);
          emit_byte(fc, fnreg);
          emit_byte(fc, arr);
          break;
        }
        if (e->aux > 255u) {
          cerror(cc, line, "too many arguments");
        }
        uint8_t base = fc->reg_top;
        for (uint32_t i = 0; i < e->aux; i++) {
          uint8_t ar = compile_expr(fc, e->as.call.args[i]);
          if (ar != (uint8_t)(base + i)) {
            cerror(cc, line,
                   "internal compiler error: non-contiguous call args");
          }
        }
        emit_byte(fc, OP_CALLV);
        emit_byte(fc, dst);
        emit_byte(fc, fnreg);
        emit_byte(fc, base);
        emit_byte(fc, (uint8_t)e->aux);
        break;
      }
      if (uf < 0 &&
          (bid == BI_RAW_ALLOC || bid == BI_RAW_NULL ||
           bid == BI_RAW_PTR_FROM_ADDRESS ||
           bid == BI_RAW_SLICE_FROM_ADDRESS)) {
        TjNumKind ek =
            cc_raw_elem_kind(cc, type_arg, line);
        uint8_t base = fc->reg_top;
        uint8_t r0 = alloc_reg(fc, line);
        uint16_t mci =
            add_const_value(cc, tj_make_int((int32_t)ek), line);
        emit_const_into(fc, r0, mci);
        uint32_t emit_argc = 1u;
        if (bid == BI_RAW_ALLOC) {
          uint8_t r1 = compile_expr(fc, e->as.call.args[0]);
          if (r1 != (uint8_t)(base + 1u)) {
            cerror(cc, line,
                   "internal compiler error: raw_alloc arg");
          }
          emit_argc = 2u;
        } else if (bid == BI_RAW_PTR_FROM_ADDRESS) {
          uint8_t r1 = compile_expr(fc, e->as.call.args[0]);
          if (r1 != (uint8_t)(base + 1u)) {
            cerror(cc, line,
                   "internal compiler error: raw_ptr_from_address arg");
          }
          emit_argc = 2u;
        } else if (bid == BI_RAW_SLICE_FROM_ADDRESS) {
          uint8_t r1 = compile_expr(fc, e->as.call.args[0]);
          uint8_t r2 = compile_expr(fc, e->as.call.args[1]);
          if (r1 != (uint8_t)(base + 1u) ||
              r2 != (uint8_t)(base + 2u)) {
            cerror(cc, line,
                   "internal compiler error: raw_slice_from_address args");
          }
          emit_argc = 3u;
        }
        emit_byte(fc, OP_CALL);
        emit_byte(fc, dst);
        emit_byte(fc, base);
        emit_byte(fc, (uint8_t)emit_argc);
        emit_byte(fc, (uint8_t)(fid & 0xFF));
        emit_byte(fc, (uint8_t)((fid >> 8) & 0xFF));
        break;
      }
      if (has_spread) {
        uint8_t fnreg = alloc_reg(fc, line);
        emit_byte(fc, OP_CLOSURE);
        emit_byte(fc, fnreg);
        emit_byte(fc, 0);
        emit_byte(fc, 0);
        emit_byte(fc, (uint8_t)(fid & 0xFF));
        emit_byte(fc, (uint8_t)((fid >> 8) & 0xFF));
        uint8_t arr =
            compile_runtime_array(fc, e->as.call.args, e->aux, line);
        emit_byte(fc, OP_CALLVA);
        emit_byte(fc, dst);
        emit_byte(fc, fnreg);
        emit_byte(fc, arr);
        break;
      }
      if (uf < 0 && e->aux == 1u &&
          try_compile_numeric_conversion(fc, bid, e->as.call.args[0], dst,
                                         line)) {
        break;
      }
      if (e->aux > 255u) {
        cerror(cc, line, "too many arguments");
      }
      uint8_t base = fc->reg_top;
      for (uint32_t i = 0; i < e->aux; i++) {
        uint8_t ar = compile_expr(fc, e->as.call.args[i]);
        if (ar != (uint8_t)(base + i)) {
          cerror(cc, line, "internal compiler error: non-contiguous call args");
        }
      }
      emit_byte(fc, OP_CALL);
      emit_byte(fc, dst);
      emit_byte(fc, base);
      emit_byte(fc, (uint8_t)e->aux);
      emit_byte(fc, (uint8_t)(fid & 0xFF));
      emit_byte(fc, (uint8_t)((fid >> 8) & 0xFF));
      break;
    }
    case EX_CALLV: {
      if (expr_list_has_spread(e->as.callv.args, e->as.callv.argc)) {
        uint8_t fnreg = compile_expr(fc, e->as.callv.callee);
        uint8_t arr = compile_runtime_array(fc, e->as.callv.args,
                                            e->as.callv.argc, line);
        emit_byte(fc, OP_CALLVA);
        emit_byte(fc, dst);
        emit_byte(fc, fnreg);
        emit_byte(fc, arr);
        break;
      }
      uint8_t fnreg = compile_expr(fc, e->as.callv.callee);
      if (e->as.callv.argc > 255u) {
        cerror(cc, line, "too many arguments");
      }
      uint8_t base = fc->reg_top;
      for (uint32_t i = 0; i < e->as.callv.argc; i++) {
        uint8_t ar = compile_expr(fc, e->as.callv.args[i]);
        if (ar != (uint8_t)(base + i)) {
          cerror(cc, line,
                 "internal compiler error: non-contiguous call args");
        }
      }
      emit_byte(fc, OP_CALLV);
      emit_byte(fc, dst);
      emit_byte(fc, fnreg);
      emit_byte(fc, base);
      emit_byte(fc, (uint8_t)e->as.callv.argc);
      break;
    }
    case EX_INDEX: {
      uint8_t base = compile_expr(fc, e->as.index.base);
      uint8_t idx = compile_expr(fc, e->as.index.index);
      emit_byte(fc, OP_GETIDX);
      emit_byte(fc, dst);
      emit_byte(fc, base);
      emit_byte(fc, idx);
      break;
    }
    case EX_PROP: {
      uint8_t base = compile_expr(fc, e->as.prop.base);
      uint16_t key = add_key(cc, e->as.prop.prop, line);
      emit_byte(fc, OP_GETPROP);
      emit_byte(fc, dst);
      emit_byte(fc, base);
      emit_byte(fc, (uint8_t)(key & 0xFF));
      emit_byte(fc, (uint8_t)(key >> 8));
      break;
    }
    case EX_ARRAY: {
      if (expr_list_has_spread(e->as.array.items, e->as.array.count)) {
        uint8_t acc = compile_runtime_array(fc, e->as.array.items,
                                            e->as.array.count, line);
        if (acc != dst) {
          emit_byte(fc, OP_MOV);
          emit_byte(fc, dst);
          emit_byte(fc, acc);
        }
        reset_regs(fc, after_dst);
        break;
      }
      if (e->as.array.count > 255u) {
        cerror(cc, line, "array literal has too many elements");
      }
      uint8_t base = fc->reg_top;
      for (uint32_t i = 0; i < e->as.array.count; i++) {
        uint8_t r = compile_expr(fc, e->as.array.items[i]);
        if (r != (uint8_t)(base + i)) {
          cerror(cc, line,
                 "internal compiler error: non-contiguous array elements");
        }
      }
      emit_byte(fc, OP_ARRAY);
      emit_byte(fc, dst);
      emit_byte(fc, base);
      emit_byte(fc, (uint8_t)e->as.array.count);
      break;
    }
    case EX_OBJECT: {
      bool has_computed = false;
      if (e->as.object.key_exprs) {
        for (uint32_t i = 0; i < e->aux; i++) {
          if (e->as.object.key_exprs[i]) {
            has_computed = true;
            break;
          }
        }
      }
      if (has_computed || cc->dynamic_objects ||
          e->aux == 0u) {
        emit_builtin_call_regs(fc, dst, BI_MAP_NEW, NULL, 0u, line);
        for (uint32_t i = 0; i < e->aux; i++) {
          uint8_t mark = fc->reg_top;
          Expr *val = e->as.object.vals[i];
          if (val->kind == EX_SPREAD) {
            uint8_t r = compile_expr(fc, val->as.spread);
            uint8_t args[2] = {dst, r};
            emit_builtin_call_regs(fc, dst, BI_OBJECT_MERGE, args, 2u,
                                   line);
            reset_regs(fc, mark);
            continue;
          }
          uint8_t kr = alloc_reg(fc, line);
          if (e->as.object.key_exprs && e->as.object.key_exprs[i]) {
            uint8_t kt = compile_expr(fc, e->as.object.key_exprs[i]);
            if (kt != kr) {
              emit_byte(fc, OP_MOV);
              emit_byte(fc, kr);
              emit_byte(fc, kt);
            }
          } else {
            uint16_t ci = add_const_string(cc, e->as.object.keys[i].s,
                                           e->as.object.keys[i].len, line);
            emit_const_into(fc, kr, ci);
          }
          uint8_t vr = compile_expr(fc, val);
          uint8_t args[3] = {dst, kr, vr};
          emit_builtin_call_regs(fc, dst, BI_MAP_SET, args, 3u, line);
          reset_regs(fc, mark);
        }
        break;
      }
      if (expr_list_has_spread(e->as.object.vals, e->aux)) {
        emit_byte(fc, OP_OBJ);
        emit_byte(fc, dst);
        emit_byte(fc, fc->reg_top);
        emit_byte(fc, 0);
        for (uint32_t i = 0; i < e->aux; i++) {
          uint8_t mark = fc->reg_top;
          Expr *val = e->as.object.vals[i];
          if (val->kind == EX_SPREAD) {
            uint8_t r = compile_expr(fc, val->as.spread);
            uint8_t args[2] = {dst, r};
            emit_builtin_call_regs(fc, dst, BI_OBJECT_MERGE, args, 2u, line);
            reset_regs(fc, mark);
            continue;
          }
          uint16_t key = add_key(cc, e->as.object.keys[i], line);
          uint8_t kr = alloc_reg(fc, line);
          uint8_t rv = compile_expr(fc, val);
          uint16_t kci = add_const_value(cc, tj_make_int((int32_t)key), line);
          emit_const_into(fc, kr, kci);
          uint8_t args[3] = {dst, kr, rv};
          emit_builtin_call_regs(fc, dst, BI_OBJECT_PUT, args, 3u, line);
          reset_regs(fc, mark);
        }
        break;
      }
      if (e->aux > 127u) {
        cerror(cc, line, "object literal has too many fields");
      }
      uint8_t base = fc->reg_top;
      for (uint32_t i = 0; i < e->aux; i++) {
        uint16_t key = add_key(cc, e->as.object.keys[i], line);
        for (uint32_t j = 0; j < i; j++) {
          uint16_t prev = add_key(cc, e->as.object.keys[j], line);
          if (prev == key) {
            cerror(cc, line, "duplicate object field '%.*s'",
                   (int)e->as.object.keys[i].len, e->as.object.keys[i].s);
          }
        }
        uint8_t kr = alloc_reg(fc, line);
        emit_byte(fc, OP_KEY);
        emit_byte(fc, kr);
        emit_byte(fc, (uint8_t)(key & 0xFF));
        emit_byte(fc, (uint8_t)(key >> 8));
        uint8_t vr = compile_expr(fc, e->as.object.vals[i]);
        if (vr != (uint8_t)(kr + 1u)) {
          cerror(cc, line,
                 "internal compiler error: non-contiguous object fields");
        }
      }
      emit_byte(fc, OP_OBJ);
      emit_byte(fc, dst);
      emit_byte(fc, base);
      emit_byte(fc, (uint8_t)e->aux);
      break;
    }
    case EX_AWAIT: {
      uint8_t v = compile_expr(fc, e->as.await_e);
      uint8_t args[1] = {v};
      emit_builtin_call_regs(fc, dst, BI_AWAIT, args, 1u, line);
      break;
    }
    case EX_YIELD: {
      uint8_t v = compile_expr(fc, e->as.yield_e);
      uint8_t args[1] = {v};
      emit_builtin_call_regs(fc, dst, BI_YIELD, args, 1u, line);
      break;
    }
    case EX_SPAWN: {
      Expr *op = e->as.spawn_e;
      if (op->kind != EX_CALL && op->kind != EX_CALLV) {
        cerror(cc, line, "'spawn' expects a function call");
      }
      uint8_t fnreg = alloc_reg(fc, line);
      Expr **sargs = NULL;
      uint32_t sargc = 0;
      if (op->kind == EX_CALL) {
        Local *loc = find_local(fc, op->as.call.callee);
        if (loc) {
          if (loc->is_capture) {
            emit_byte(fc, OP_GETCAP);
            emit_byte(fc, fnreg);
            emit_byte(fc, loc->cap_idx);
          } else {
            emit_byte(fc, OP_MOV);
            emit_byte(fc, fnreg);
            emit_byte(fc, loc->reg);
          }
        } else {
          int uf = find_func(cc, op->as.call.callee.s, op->as.call.callee.len);
          uint32_t bid = 0;
          if (uf >= 0) {
            emit_byte(fc, OP_CLOSURE);
            emit_byte(fc, fnreg);
            emit_byte(fc, 0);
            emit_byte(fc, 0);
            emit_byte(fc, (uint8_t)(uf & 0xFF));
            emit_byte(fc, (uint8_t)((uf >> 8) & 0xFF));
          } else if (builtin_info(cc, op->as.call.callee, &bid)) {
            uint32_t bfid = TJ_BUILTIN_BASE | bid;
            emit_byte(fc, OP_CLOSURE);
            emit_byte(fc, fnreg);
            emit_byte(fc, 0);
            emit_byte(fc, 0);
            emit_byte(fc, (uint8_t)(bfid & 0xFF));
            emit_byte(fc, (uint8_t)((bfid >> 8) & 0xFF));
          } else if (fc->in_module) {
            emit_module_prop_get(fc, fnreg, op->as.call.callee, line);
          } else {
            cerror(cc, line, "undefined function '%.*s'",
                   (int)op->as.call.callee.len, op->as.call.callee.s);
          }
        }
        sargs = op->as.call.args;
        sargc = op->aux;
      } else {
        uint8_t f = compile_expr(fc, op->as.callv.callee);
        if (f != fnreg) {
          emit_byte(fc, OP_MOV);
          emit_byte(fc, fnreg);
          emit_byte(fc, f);
        }
        reset_regs(fc, (uint8_t)(fnreg + 1u));
        sargs = op->as.callv.args;
        sargc = op->as.callv.argc;
      }
      uint8_t arr = compile_runtime_array(fc, sargs, sargc, line);
      uint8_t args[2] = {fnreg, arr};
      emit_builtin_call_regs(fc, dst,
                             (e->flags & EX_F_PTHREAD_SPAWN)
                                 ? BI_PTHREAD_SPAWN
                                 : BI_SPAWN,
                             args, 2u, line);
      break;
    }
    case EX_SPREAD:
      cerror(cc, line,
             "spread expression is only valid in arrays, objects, or calls");
      break;
    case EX_ASSIGN: {
      Expr *t = e->as.assign.target;
      if (t->kind == EX_IDENT) {
        uint8_t rv = compile_expr(fc, e->as.assign.value);
        Local *loc = find_local(fc, t->as.ident);
        if (loc && loc->is_capture) {
          emit_byte(fc, OP_SETCAP);
          emit_byte(fc, loc->cap_idx);
          emit_byte(fc, rv);
        } else if (loc) {
          emit_byte(fc, OP_MOV);
          emit_byte(fc, loc->reg);
          emit_byte(fc, rv);
        } else if (fc->in_module) {
          emit_module_prop_set(fc, rv, t->as.ident, line);
        } else {
          cerror(cc, line, "undefined variable '%.*s'",
                 (int)t->as.ident.len, t->as.ident.s);
        }
        emit_byte(fc, OP_MOV);
        emit_byte(fc, dst);
        emit_byte(fc, rv);
      } else if (t->kind == EX_INDEX) {
        uint8_t base = compile_expr(fc, t->as.index.base);
        uint8_t idx = compile_expr(fc, t->as.index.index);
        uint8_t rv = compile_expr(fc, e->as.assign.value);
        emit_byte(fc, OP_MOV);
        emit_byte(fc, dst);
        emit_byte(fc, rv);
        emit_byte(fc, OP_SETIDX);
        emit_byte(fc, base);
        emit_byte(fc, idx);
        emit_byte(fc, dst);
      } else if (t->kind == EX_PROP && t->as.prop.base &&
                 t->as.prop.base->kind == EX_PROP) {
        Expr *inner = t->as.prop.base;
        uint8_t obj = compile_expr(fc, inner->as.prop.base);
        uint8_t rv = compile_expr(fc, e->as.assign.value);
        uint16_t k1 = add_key(cc, inner->as.prop.prop, line);
        uint16_t k2 = add_key(cc, t->as.prop.prop, line);
        uint8_t k1r = alloc_reg(fc, line);
        uint16_t k1c = add_const_value(cc, tj_make_int((int32_t)k1), line);
        emit_const_into(fc, k1r, k1c);
        uint8_t k2r = alloc_reg(fc, line);
        uint16_t k2c = add_const_value(cc, tj_make_int((int32_t)k2), line);
        emit_const_into(fc, k2r, k2c);
        uint8_t args[4] = {obj, k1r, k2r, rv};
        emit_builtin_call_regs(fc, dst, BI_NESTED_SET, args, 4u, line);
      } else if (t->kind == EX_PROP) {
        uint8_t base = compile_expr(fc, t->as.prop.base);
        uint8_t rv = compile_expr(fc, e->as.assign.value);
        uint16_t key = add_key(cc, t->as.prop.prop, line);
        emit_byte(fc, OP_MOV);
        emit_byte(fc, dst);
        emit_byte(fc, rv);
        emit_byte(fc, OP_SETPROP);
        emit_byte(fc, base);
        emit_byte(fc, dst);
        emit_byte(fc, (uint8_t)(key & 0xFF));
        emit_byte(fc, (uint8_t)(key >> 8));
      } else {
        cerror(cc, line, "invalid assignment target");
      }
      break;
    }
    case EX_ASM: {
      TjAsmBuffer ab;
      memset(&ab, 0, sizeof(ab));
      char aerr[192];
      if (!tj_asm_assemble(e->as.asm_e.text, e->as.asm_e.text_len,
                           &ab, aerr, sizeof(aerr))) {
        cerror(cc, line, "inline asm: %s", aerr);
      }
      uint16_t snippet = add_asm_snippet(cc, ab.words, ab.count, line);
      tj_asm_buffer_free(&ab);
      if (e->aux > 4u) {
        cerror(cc, line, "inline asm supports at most 4 input arguments");
      }
      uint8_t base = fc->reg_top;
      for (uint32_t i = 0; i < e->aux; i++) {
        uint8_t ar = compile_expr(fc, e->as.asm_e.args[i]);
        if (ar != (uint8_t)(base + i)) {
          cerror(cc, line,
                 "internal compiler error: non-contiguous asm arguments");
        }
        emit_byte(fc, OP_CALL);
        emit_byte(fc, (uint8_t)(base + i));
        emit_byte(fc, (uint8_t)(base + i));
        emit_byte(fc, 1u);
        uint16_t conv = (uint16_t)(TJ_BUILTIN_BASE | BI_I64);
        emit_byte(fc, (uint8_t)(conv & 0xFF));
        emit_byte(fc, (uint8_t)(conv >> 8));
      }
      emit_byte(fc, OP_ASM);
      emit_byte(fc, dst);
      emit_byte(fc, base);
      emit_byte(fc, (uint8_t)e->aux);
      emit_byte(fc, (uint8_t)(snippet & 0xFF));
      emit_byte(fc, (uint8_t)(snippet >> 8));
      break;
    }
    case EX_LAMBDA: {
      uint32_t ncap = 0;
      Name *caps = fc->nlocals
                       ? xmalloc((size_t)fc->nlocals * sizeof(Name))
                       : NULL;
      Local **srcs = fc->nlocals
                         ? xmalloc((size_t)fc->nlocals * sizeof(Local *))
                         : NULL;
      for (uint32_t i = fc->nlocals; i-- > 0;) {
        Local *l = &fc->locals[i];
        bool seen = false;
        for (uint32_t j = 0; j < ncap; j++) {
          if (name_eq(caps[j].s, caps[j].len, l->name.s, l->name.len)) {
            seen = true;
            break;
          }
        }
        if (!seen) {
          caps[ncap] = l->name;
          srcs[ncap] = l;
          ncap++;
        }
      }
      if (ncap > 255u) {
        cerror(cc, line, "too many captured variables for lambda");
      }
      uint32_t lfid = compile_lambda_function_ex(
          cc, e->as.lambda, caps, ncap, fc->in_module, fc->module_name, line);
      uint8_t base = fc->reg_top;
      for (uint32_t i = 0; i < ncap; i++) {
        uint8_t r = alloc_reg(fc, line);
        (void)r;
        Local *l = srcs[i];
        if (l->is_capture) {
          emit_byte(fc, OP_GETCAP);
          emit_byte(fc, (uint8_t)(base + i));
          emit_byte(fc, l->cap_idx);
        } else {
          emit_byte(fc, OP_MOV);
          emit_byte(fc, (uint8_t)(base + i));
          emit_byte(fc, l->reg);
        }
      }
      emit_byte(fc, OP_CLOSURE);
      emit_byte(fc, dst);
      emit_byte(fc, base);
      emit_byte(fc, (uint8_t)ncap);
      emit_byte(fc, (uint8_t)(lfid & 0xFF));
      emit_byte(fc, (uint8_t)((lfid >> 8) & 0xFF));
      free(caps);
      free(srcs);
      break;
    }
    default:
      cerror(cc, line, "internal compiler error: unhandled expression");
  }

  reset_regs(fc, after_dst);
  return dst;
}

static void cc_add_type(CC *cc, TypeDecl *d) {
  if (find_type_decl(cc, d->name)) {
    cerror(cc, d->line, "type '%.*s' is already defined", (int)d->name.len,
           d->name.s);
  }
  cc->types = xrealloc(cc->types, (size_t)(cc->ntypes + 1u) * sizeof(TypeDecl *));
  cc->types[cc->ntypes++] = d;
}

static void compile_module(FC *fc, struct ModuleAst *m) {
  CC *cc = fc->cc;
  int line = m->line;
  uint16_t gkey = add_key(cc, m->name, line);
  Name *field_names = NULL;
  uint32_t nfields = 0;
  uint32_t capfields = 0;
  for (uint32_t i = 0; i < m->count; i++) {
    ModuleItem *it = &m->items[i];
    Name candidate = {NULL, 0};
    bool has_name = false;
    if (it->kind == MOD_FN) {
      candidate = it->as.fn->name;
      has_name = true;
    } else if (it->kind == MOD_MODULE) {
      candidate = it->as.module->name;
      has_name = true;
    } else if (it->kind == MOD_CLASS) {
      candidate = it->as.klass->name;
      has_name = true;
    } else if (it->kind == MOD_STMT && it->as.stmt->kind == ST_LET) {
      candidate = it->as.stmt->as.let.name;
      has_name = true;
    }
    if (!has_name) {
      continue;
    }
    bool dup = false;
    for (uint32_t j = 0; j < nfields; j++) {
      if (name_eq(field_names[j].s, field_names[j].len, candidate.s,
                  candidate.len)) {
        dup = true;
        break;
      }
    }
    if (!dup) {
      if (nfields == capfields) {
        capfields = capfields ? capfields * 2u : 8u;
        field_names =
            xrealloc(field_names, (size_t)capfields * sizeof(Name));
      }
      field_names[nfields++] = candidate;
    }
  }
  uint8_t mreg = alloc_reg(fc, line);
  {
    uint8_t base = fc->reg_top;
    if (nfields > 127u) {
      cerror(cc, line, "module has too many exported names");
    }
    for (uint32_t i = 0; i < nfields; i++) {
      uint16_t key = add_key(cc, field_names[i], line);
      uint8_t kr = alloc_reg(fc, line);
      emit_byte(fc, OP_KEY);
      emit_byte(fc, kr);
      emit_byte(fc, (uint8_t)(key & 0xFF));
      emit_byte(fc, (uint8_t)(key >> 8));
      uint8_t vr = alloc_reg(fc, line);
      uint16_t nci = add_const_value(cc, TJ_NIL, line);
      emit_const_into(fc, vr, nci);
    }
    emit_byte(fc, OP_OBJ);
    emit_byte(fc, mreg);
    emit_byte(fc, base);
    emit_byte(fc, (uint8_t)nfields);
  }
  free(field_names);
  reset_regs(fc, (uint8_t)(mreg + 1u));
  emit_byte(fc, OP_SETGLOBAL);
  emit_byte(fc, (uint8_t)(gkey & 0xFF));
  emit_byte(fc, (uint8_t)(gkey >> 8));
  emit_byte(fc, mreg);
  if (fc->has_module_reg) {
    emit_module_prop_set(fc, mreg, m->name, line);
  }
  add_local(fc, m->name, mreg, line);

  bool prev_in = fc->in_module;
  Name prev_name = fc->module_name;
  int prev_cap = fc->module_cap;
  bool prev_has_reg = fc->has_module_reg;
  uint8_t prev_reg = fc->module_reg;
  fc->in_module = true;
  fc->module_name = m->name;
  fc->module_cap = -1;
  fc->has_module_reg = true;
  fc->module_reg = mreg;

  ScopeMark mod_scope = scope_enter(fc);
  for (uint32_t i = 0; i < m->count; i++) {
    ModuleItem *it = &m->items[i];
    switch (it->kind) {
      case MOD_FN: {
        FnAst *fn = it->as.fn;
        Name cap = m->name;
        int fline = fn->line;
        uint32_t mfid = compile_lambda_function_ex(
            cc, fn, &cap, 1u, true, m->name, fline);
        uint8_t mark = fc->reg_top;
        uint8_t envr = alloc_reg(fc, fline);
        emit_byte(fc, OP_MOV);
        emit_byte(fc, envr);
        emit_byte(fc, mreg);
        uint8_t creg = alloc_reg(fc, fline);
        emit_byte(fc, OP_CLOSURE);
        emit_byte(fc, creg);
        emit_byte(fc, envr);
        emit_byte(fc, 1u);
        emit_byte(fc, (uint8_t)(mfid & 0xFF));
        emit_byte(fc, (uint8_t)((mfid >> 8) & 0xFF));
        emit_module_prop_set(fc, creg, fn->name, fline);
        reset_regs(fc, mark);
        break;
      }
      case MOD_TYPE:
        cc_add_type(cc, it->as.type_decl);
        break;
      case MOD_MODULE:
        compile_module(fc, it->as.module);
        break;
      case MOD_CLASS:
        {
          ClassDecl *klass = it->as.klass;
          uint32_t cfid =
              register_class_meta(cc, klass, true, m->name);
          uint8_t mark = fc->reg_top;
          uint8_t envr = alloc_reg(fc, klass->line);
          emit_byte(fc, OP_MOV);
          emit_byte(fc, envr);
          emit_byte(fc, mreg);
          uint8_t creg = alloc_reg(fc, klass->line);
          emit_byte(fc, OP_CLOSURE);
          emit_byte(fc, creg);
          emit_byte(fc, envr);
          emit_byte(fc, 1u);
          emit_byte(fc, (uint8_t)(cfid & 0xFF));
          emit_byte(fc, (uint8_t)((cfid >> 8) & 0xFF));
          emit_module_prop_set(fc, creg, klass->name, klass->line);
          reset_regs(fc, mark);
        }
        break;
      case MOD_STMT: {
        Stmt *s = it->as.stmt;
        if (s->kind == ST_LET) {
          uint8_t mark = fc->reg_top;
          uint8_t rv;
          if (s->as.let.init) {
            rv = compile_expr(fc, s->as.let.init);
          } else {
            rv = alloc_reg(fc, s->line);
            uint16_t ci = add_const_value(cc, TJ_NIL, s->line);
            emit_const_into(fc, rv, ci);
          }
          if (s->as.let.type) {
            emit_type_check(fc, rv, s->as.let.type, s->line);
          }
          emit_module_prop_set(fc, rv, s->as.let.name, s->line);
          reset_regs(fc, mark);
        } else {
          compile_stmt(fc, s);
        }
        break;
      }
    }
  }
  scope_leave(fc, mod_scope);

  fc->in_module = prev_in;
  fc->module_name = prev_name;
  fc->module_cap = prev_cap;
  fc->has_module_reg = prev_has_reg;
  fc->module_reg = prev_reg;
}

static void compile_stmt_scoped(FC *fc, Stmt *s) {
  ScopeMark m = scope_enter(fc);
  compile_stmt(fc, s);
  scope_leave(fc, m);
}

/* ------------------------------------------------------------------------- */
/* True parallel loop lowering (isolated-VM worker pool tasks)               */
/* ------------------------------------------------------------------------- */

typedef struct {
  Name *items;
  uint32_t count;
  uint32_t cap;
} PNameList;

static void pnl_add(PNameList *l, Name n) {
  for (uint32_t i = 0; i < l->count; i++) {
    if (name_eq(l->items[i].s, l->items[i].len, n.s, n.len)) {
      return;
    }
  }
  if (l->count == l->cap) {
    uint32_t nc = l->cap ? l->cap * 2u : 8u;
    l->items = xrealloc(l->items, (size_t)nc * sizeof(Name));
    l->cap = nc;
  }
  l->items[l->count++] = n;
}

static bool pnl_has(const PNameList *l, Name n) {
  for (uint32_t i = 0; i < l->count; i++) {
    if (name_eq(l->items[i].s, l->items[i].len, n.s, n.len)) {
      return true;
    }
  }
  return false;
}

static void par_collect_decls(Stmt *s, PNameList *l) {
  if (!s) return;
  switch (s->kind) {
    case ST_LET:
      pnl_add(l, s->as.let.name);
      break;
    case ST_FOR:
      par_collect_decls(s->as.fors.init, l);
      par_collect_decls(s->as.fors.body, l);
      break;
    case ST_FOREACH:
      pnl_add(l, s->as.foreachs.var);
      par_collect_decls(s->as.foreachs.body, l);
      break;
    case ST_IF:
      par_collect_decls(s->as.ifs.then_s, l);
      par_collect_decls(s->as.ifs.else_s, l);
      break;
    case ST_WHILE:
      par_collect_decls(s->as.whiles.body, l);
      break;
    case ST_BLOCK:
      for (uint32_t i = 0; i < s->as.block.count; i++) {
        par_collect_decls(s->as.block.stmts[i], l);
      }
      break;
    default:
      break;
  }
}

static bool par_builtin_name_unsafe(Name n) {
  static const char *unsafe[] = {
      "print", "append", "map_set", "map_delete", "object_put",
      "object_merge", "nested_set", "raw_free_memory", "write_file",
      "append_file", "remove_file", "rename_file", "make_dir",
      "remove_dir", "chdir", "env_set", "spawn", "pthread_spawn",
      "pthread_join", "join", "resume", "send", "yield", "await",
      "run_event_loop", "sleep_async", "task_done", "task_cancel",
      "http_get", "http_post", "proc_spawn", "proc_wait",
      "proc_try_wait", "proc_kill", "proc_run", "proc_start",
      "proc_wait_handle", "proc_kill_handle", "tcp_listen",
      "tcp_connect", "sock_accept", "sock_read", "sock_write",
      "sock_close", "net_watch", "net_wait", "fd_read", "fd_write",
      "fd_close", "sleep_ms"};
  for (size_t i = 0; i < sizeof(unsafe) / sizeof(unsafe[0]); i++) {
    size_t len = strlen(unsafe[i]);
    if (name_eq(n.s, n.len, unsafe[i], (uint32_t)len)) {
      return true;
    }
  }
  return false;
}

static bool par_expr_safe(FC *fc, Expr *e, const PNameList *locals,
                          Name protected_var, bool has_protected);

static bool par_outer_raw(FC *fc, Name n) {
  for (uint32_t i = fc->nlocals; i-- > 0;) {
    Local *l = &fc->locals[i];
    if (name_eq(l->name.s, l->name.len, n.s, n.len)) {
      return l->is_raw != 0;
    }
  }
  return false;
}

static bool par_expr_safe(FC *fc, Expr *e, const PNameList *locals,
                          Name protected_var, bool has_protected) {
  if (!e) return true;
  switch (e->kind) {
    case EX_INT:
    case EX_FLOAT:
    case EX_BOOL:
    case EX_NIL:
    case EX_STR:
    case EX_IDENT:
    case EX_REGEX:
      return true;
    case EX_UNARY:
      return par_expr_safe(fc, e->as.unary.e, locals, protected_var,
                           has_protected);
    case EX_BINARY:
      return par_expr_safe(fc, e->as.binary.l, locals, protected_var,
                           has_protected) &&
             par_expr_safe(fc, e->as.binary.r, locals, protected_var,
                           has_protected);
    case EX_CALL: {
      if (par_builtin_name_unsafe(e->as.call.callee)) {
        return false;
      }
      for (uint32_t i = 0; i < e->aux; i++) {
        if (!par_expr_safe(fc, e->as.call.args[i], locals, protected_var,
                           has_protected)) {
          return false;
        }
      }
      return true;
    }
    case EX_INDEX:
      return par_expr_safe(fc, e->as.index.base, locals, protected_var,
                           has_protected) &&
             par_expr_safe(fc, e->as.index.index, locals, protected_var,
                           has_protected);
    case EX_PROP:
      return par_expr_safe(fc, e->as.prop.base, locals, protected_var,
                           has_protected);
    case EX_ARRAY:
      for (uint32_t i = 0; i < e->as.array.count; i++) {
        if (!par_expr_safe(fc, e->as.array.items[i], locals, protected_var,
                           has_protected)) {
          return false;
        }
      }
      return true;
    case EX_OBJECT:
      for (uint32_t i = 0; i < e->aux; i++) {
        if (e->as.object.key_exprs && e->as.object.key_exprs[i] &&
            !par_expr_safe(fc, e->as.object.key_exprs[i], locals,
                           protected_var, has_protected)) {
          return false;
        }
        if (!par_expr_safe(fc, e->as.object.vals[i], locals, protected_var,
                           has_protected)) {
          return false;
        }
      }
      return true;
    case EX_ASSIGN: {
      Expr *t = e->as.assign.target;
      if (!t) return false;
      if (t->kind == EX_IDENT) {
        if (has_protected &&
            name_eq(t->as.ident.s, t->as.ident.len, protected_var.s,
                    protected_var.len)) {
          return false;
        }
        if (!pnl_has(locals, t->as.ident)) {
          return false;
        }
        return par_expr_safe(fc, e->as.assign.value, locals,
                             protected_var, has_protected);
      }
      if (t->kind == EX_INDEX) {
        if (!par_expr_safe(fc, t->as.index.index, locals, protected_var,
                           has_protected) ||
            !par_expr_safe(fc, e->as.assign.value, locals, protected_var,
                           has_protected)) {
          return false;
        }
        Expr *b = t->as.index.base;
        if (b && b->kind == EX_IDENT) {
          if (pnl_has(locals, b->as.ident) ||
              par_outer_raw(fc, b->as.ident)) {
            return true;
          }
        }
        return false;
      }
      if (t->kind == EX_PROP) {
        Expr *b = t->as.prop.base;
        if (!b || b->kind != EX_IDENT || !pnl_has(locals, b->as.ident)) {
          return false;
        }
        return par_expr_safe(fc, e->as.assign.value, locals,
                             protected_var, has_protected);
      }
      return false;
    }
    case EX_SPREAD:
      return false;
    case EX_LAMBDA:
    case EX_ASM:
    case EX_AWAIT:
    case EX_YIELD:
    case EX_SPAWN:
    case EX_CALLV:
      return false;
    default:
      return false;
  }
}

static bool par_stmt_safe(FC *fc, Stmt *s, const PNameList *locals,
                          Name protected_var, bool has_protected) {
  if (!s) return true;
  switch (s->kind) {
    case ST_EXPR:
      return par_expr_safe(fc, s->as.expr, locals, protected_var,
                           has_protected);
    case ST_LET:
      return par_expr_safe(fc, s->as.let.init, locals, protected_var,
                           has_protected);
    case ST_IF:
      return par_expr_safe(fc, s->as.ifs.cond, locals, protected_var,
                           has_protected) &&
             par_stmt_safe(fc, s->as.ifs.then_s, locals, protected_var,
                           has_protected) &&
             par_stmt_safe(fc, s->as.ifs.else_s, locals, protected_var,
                           has_protected);
    case ST_WHILE:
      return par_expr_safe(fc, s->as.whiles.cond, locals, protected_var,
                           has_protected) &&
             par_stmt_safe(fc, s->as.whiles.body, locals, protected_var,
                           has_protected);
    case ST_FOR: {
      if (!par_stmt_safe(fc, s->as.fors.init, locals, protected_var,
                         has_protected) ||
          !par_expr_safe(fc, s->as.fors.cond, locals, protected_var,
                         has_protected) ||
          !par_expr_safe(fc, s->as.fors.update, locals, protected_var,
                         has_protected)) {
        return false;
      }
      Name nested = {NULL, 0};
      bool has_nested = false;
      if (s->as.fors.init && s->as.fors.init->kind == ST_LET) {
        nested = s->as.fors.init->as.let.name;
        has_nested = true;
      }
      return par_stmt_safe(fc, s->as.fors.body, locals,
                           has_nested ? nested : protected_var,
                           has_nested || has_protected);
    }
    case ST_FOREACH:
      return par_expr_safe(fc, s->as.foreachs.iterable, locals,
                           protected_var, has_protected) &&
             par_stmt_safe(fc, s->as.foreachs.body, locals,
                           s->as.foreachs.var, true);
    case ST_BLOCK:
      for (uint32_t i = 0; i < s->as.block.count; i++) {
        if (!par_stmt_safe(fc, s->as.block.stmts[i], locals,
                           protected_var, has_protected)) {
          return false;
        }
      }
      return true;
    default:
      return false;
  }
}

static bool parallel_body_is_safe(FC *fc, Stmt *body, Name loop_var) {
  PNameList locals;
  memset(&locals, 0, sizeof(locals));
  pnl_add(&locals, loop_var);
  par_collect_decls(body, &locals);
  bool ok = par_stmt_safe(fc, body, &locals, loop_var, true);
  free(locals.items);
  return ok;
}

static bool par_int_const(Expr *e, int64_t *out) {
  if (!e || e->kind != EX_INT || num_kind_is_float_c(e->as.inum.kind)) {
    return false;
  }
  if (e->as.inum.uval > (uint64_t)TJ_INT_MAX) {
    return false;
  }
  *out = (int64_t)e->as.inum.uval;
  return true;
}

static uint32_t compile_parallel_body_closure(FC *fc, Stmt *body,
                                              Name param, uint8_t dst,
                                              int line) {
  CC *cc = fc->cc;
  FnAst *fnast = calloc(1, sizeof(*fnast));
  Name *params = calloc(1, sizeof(Name));
  if (!fnast || !params) {
    free(fnast);
    free(params);
    cerror(cc, line, "out of memory creating parallel loop closure");
  }
  fnast->line = line;
  fnast->nparams = 1;
  params[0] = param;
  fnast->params = params;
  fnast->body = body;

  uint32_t ncap = 0;
  Name *caps = fc->nlocals ? xmalloc((size_t)fc->nlocals * sizeof(Name)) : NULL;
  Local **srcs = fc->nlocals
                     ? xmalloc((size_t)fc->nlocals * sizeof(Local *))
                     : NULL;
  for (uint32_t i = fc->nlocals; i-- > 0;) {
    Local *l = &fc->locals[i];
    bool seen = false;
    for (uint32_t j = 0; j < ncap; j++) {
      if (name_eq(caps[j].s, caps[j].len, l->name.s, l->name.len)) {
        seen = true;
        break;
      }
    }
    if (!seen) {
      caps[ncap] = l->name;
      srcs[ncap] = l;
      ncap++;
    }
  }
  if (ncap > 255u) {
    cerror(cc, line, "too many captured variables for parallel loop");
  }
  uint32_t lfid = compile_lambda_function_ex(
      cc, fnast, caps, ncap, fc->in_module, fc->module_name, line);
  PendingLambda *pl = &cc->lambdas[cc->nlambdas - 1u];
  pl->owned_ast = fnast;
  pl->owned_params = params;
  uint8_t mark = fc->reg_top;
  uint8_t base = mark;
  for (uint32_t i = 0; i < ncap; i++) {
    (void)alloc_reg(fc, line);
    Local *l = srcs[i];
    if (l->is_capture) {
      emit_byte(fc, OP_GETCAP);
      emit_byte(fc, (uint8_t)(base + i));
      emit_byte(fc, l->cap_idx);
    } else {
      emit_byte(fc, OP_MOV);
      emit_byte(fc, (uint8_t)(base + i));
      emit_byte(fc, l->reg);
    }
  }
  emit_byte(fc, OP_CLOSURE);
  emit_byte(fc, dst);
  emit_byte(fc, base);
  emit_byte(fc, (uint8_t)ncap);
  emit_byte(fc, (uint8_t)(lfid & 0xFF));
  emit_byte(fc, (uint8_t)(lfid >> 8));
  reset_regs(fc, mark);
  free(caps);
  free(srcs);
  return lfid;
}

static void emit_const_int_reg(FC *fc, uint8_t reg, int64_t v, int line) {
  uint16_t ci = add_const_value(fc->cc, tj_make_int((int32_t)v), line);
  emit_const_into(fc, reg, ci);
}

/*
 * Emit dispatch/join around a closure: each iteration packs its argument in a
 * one-element array, submits it to the shared pthread worker pool, records
 * the handle, then joins all handles.  Worker VMs copy ordinary heap values
 * by value while atomic handles and raw memory addresses remain shared.
 */
static void emit_parallel_worker_dispatch(FC *fc, Stmt *s, Stmt *body,
                                          Name loop_var, bool range_mode,
                                          int64_t start, int64_t end_excl,
                                          int64_t step) {
  CC *cc = fc->cc;
  int line = s->line;
  ScopeMark sm = scope_enter(fc);
  uint8_t mark = fc->reg_top;
  uint8_t seq = 0xFF;
  if (!range_mode) {
    seq = compile_expr(fc, s->as.foreachs.iterable);
    if (seq != mark) {
      cerror(cc, line,
             "internal compiler error: parallel foreach iterable register");
    }
  }
  uint8_t idx = alloc_reg(fc, line);
  uint8_t lenr = alloc_reg(fc, line);
  uint8_t stepr = alloc_reg(fc, line);
  uint8_t fnr = alloc_reg(fc, line);
  uint8_t hs = alloc_reg(fc, line);
  uint8_t item = alloc_reg(fc, line);
  uint8_t tmp = alloc_reg(fc, line);
  uint8_t cmp = alloc_reg(fc, line);
  uint8_t pos = alloc_reg(fc, line);
  uint8_t cnt = alloc_reg(fc, line);
  uint8_t nilr = alloc_reg(fc, line);
  uint8_t oner = alloc_reg(fc, line);
  compile_parallel_body_closure(fc, body, loop_var, fnr, line);
  uint16_t nil_ci = add_const_value(cc, TJ_NIL, line);
  emit_const_into(fc, nilr, nil_ci);
  emit_const_int_reg(fc, oner, 1, line);
  if (range_mode) {
    int64_t count = 0;
    if (end_excl > start) {
      count = (end_excl - start + step - 1) / step;
    }
    emit_const_int_reg(fc, cnt, count, line);
    emit_const_int_reg(fc, pos, 0, line);
    emit_const_int_reg(fc, idx, start, line);
    emit_const_int_reg(fc, lenr, end_excl, line);
    emit_const_int_reg(fc, stepr, step, line);
  } else {
    emit_const_int_reg(fc, idx, 0, line);
    uint8_t largs[1] = {seq};
    emit_builtin_call_regs(fc, cnt, BI_LEN, largs, 1u, line);
    (void)emit_byte(fc, OP_MOV);
    (void)emit_byte(fc, lenr);
    (void)emit_byte(fc, cnt);
    emit_const_int_reg(fc, stepr, 1, line);
  }
  uint8_t aargs[2] = {cnt, nilr};
  emit_builtin_call_regs(fc, hs, BI_ARRAY, aargs, 2u, line);
  uint32_t test_pc = cc->p->code_len;
  emit_byte(fc, OP_LT);
  emit_byte(fc, cmp);
  emit_byte(fc, idx);
  emit_byte(fc, lenr);
  uint32_t jexit = emit_jump(fc, OP_JZ, true, cmp, line);
  if (!range_mode) {
    uint8_t gargs[2] = {seq, idx};
    emit_builtin_call_regs(fc, item, BI_SEQ_GET, gargs, 2u, line);
    (void)emit_byte(fc, OP_ARRAY);
    (void)emit_byte(fc, tmp);
    (void)emit_byte(fc, item);
    (void)emit_byte(fc, 1);
  } else {
    (void)emit_byte(fc, OP_ARRAY);
    (void)emit_byte(fc, tmp);
    (void)emit_byte(fc, idx);
    (void)emit_byte(fc, 1);
  }
  uint8_t sargs[2] = {fnr, tmp};
  emit_builtin_call_regs(fc, item, BI_PTHREAD_SPAWN, sargs, 2u, line);
  uint8_t hpos = range_mode ? pos : idx;
  (void)emit_byte(fc, OP_SETIDX);
  (void)emit_byte(fc, hs);
  (void)emit_byte(fc, hpos);
  (void)emit_byte(fc, item);
  if (range_mode) {
    emit_byte(fc, OP_ADD);
    emit_byte(fc, pos);
    emit_byte(fc, pos);
    emit_byte(fc, oner);
  }
  emit_byte(fc, OP_ADD);
  emit_byte(fc, idx);
  emit_byte(fc, idx);
  emit_byte(fc, stepr);
  emit_jump_to(fc, OP_JMP, test_pc, line);
  patch_jump(fc, jexit, cc->p->code_len, line);

  /* Drain every worker handle before resuming sequential execution. */
  emit_const_int_reg(fc, idx, 0, line);
  uint32_t join_test = cc->p->code_len;
  emit_byte(fc, OP_LT);
  emit_byte(fc, cmp);
  emit_byte(fc, idx);
  emit_byte(fc, cnt);
  uint32_t jdone = emit_jump(fc, OP_JZ, true, cmp, line);
  emit_byte(fc, OP_GETIDX);
  emit_byte(fc, item);
  emit_byte(fc, hs);
  emit_byte(fc, idx);
  uint8_t jargs[1] = {item};
  emit_builtin_call_regs(fc, tmp, BI_JOIN, jargs, 1u, line);
  emit_byte(fc, OP_ADD);
  emit_byte(fc, idx);
  emit_byte(fc, idx);
  emit_byte(fc, oner);
  emit_jump_to(fc, OP_JMP, join_test, line);
  patch_jump(fc, jdone, cc->p->code_len, line);
  scope_leave(fc, sm);
  cc->p->funcs[fc->fid].reserved |= 8u;
}

typedef struct {
  Name var;
  int64_t start;
  int64_t end_excl;
  int64_t step;
  bool ok;
} ParallelRange;

static ParallelRange parallel_range_info(Stmt *s) {
  ParallelRange r;
  memset(&r, 0, sizeof(r));
  Stmt *init = s->as.fors.init;
  Expr *cond = s->as.fors.cond;
  Expr *upd = s->as.fors.update;
  if (!init || init->kind != ST_LET || !cond || cond->kind != EX_BINARY ||
      !upd || upd->kind != EX_ASSIGN || !upd->as.assign.target ||
      upd->as.assign.target->kind != EX_IDENT ||
      !upd->as.assign.value || upd->as.assign.value->kind != EX_BINARY) {
    return r;
  }
  Name var = init->as.let.name;
  int64_t start = 0;
  if (!par_int_const(init->as.let.init, &start)) {
    return r;
  }
  Expr *c = cond;
  if (c->as.binary.op != BOP_LT && c->as.binary.op != BOP_LE) {
    return r;
  }
  if (!c->as.binary.l || c->as.binary.l->kind != EX_IDENT ||
      !name_eq(c->as.binary.l->as.ident.s, c->as.binary.l->as.ident.len,
               var.s, var.len) ||
      !name_eq(upd->as.assign.target->as.ident.s,
               upd->as.assign.target->as.ident.len, var.s, var.len)) {
    return r;
  }
  int64_t end = 0;
  if (!par_int_const(c->as.binary.r, &end)) {
    return r;
  }
  Expr *u = upd->as.assign.value;
  if (u->as.binary.op != BOP_ADD || !u->as.binary.l ||
      u->as.binary.l->kind != EX_IDENT ||
      !name_eq(u->as.binary.l->as.ident.s, u->as.binary.l->as.ident.len,
               var.s, var.len)) {
    return r;
  }
  int64_t step = 0;
  if (!par_int_const(u->as.binary.r, &step) || step <= 0 ||
      end > (int64_t)TJ_INT_MAX) {
    return r;
  }
  int64_t end_excl = end + (c->as.binary.op == BOP_LE ? 1 : 0);
  if (end_excl > (int64_t)TJ_INT_MAX) {
    return r;
  }
  r.var = var;
  r.start = start;
  r.end_excl = end_excl;
  r.step = step;
  r.ok = true;
  return r;
}

static void compile_stmt(FC *fc, Stmt *s) {
  CC *cc = fc->cc;
  int line = s->line;
  switch (s->kind) {
    case ST_EXPR: {
      uint8_t mark = fc->reg_top;
      (void)compile_expr(fc, s->as.expr);
      reset_regs(fc, mark);
      break;
    }
    case ST_LET: {
      uint8_t mark = fc->reg_top;
      uint8_t rv;
      if (s->as.let.init) {
        rv = compile_expr(fc, s->as.let.init);
      } else {
        rv = alloc_reg(fc, line);
        uint16_t ci = add_const_value(cc, TJ_NIL, line);
        emit_const_into(fc, rv, ci);
      }
      if (rv != mark) {
        cerror(cc, line, "internal compiler error: let result not at scope top");
      }
      if (s->as.let.type) {
        emit_type_check(fc, rv, s->as.let.type, line);
      }
      /*
       * The initializer result was already allocated as a fresh temporary at
       * the top of the register window. Keep that exact slot as the local;
       * this avoids both a copy and a wasted stack slot per variable.
       */
      reset_regs(fc, (uint8_t)(rv + 1u));
      add_local(fc, s->as.let.name, rv, line);
      Local *decl = find_local(fc, s->as.let.name);
      if (decl && s->as.let.type && s->as.let.type->kind == TY_NAMED &&
          s->as.let.type->name.len >= 4u &&
          (memcmp(s->as.let.type->name.s, "raw_", 4u) == 0)) {
        decl->is_raw = 1;
      }
      break;
    }
    case ST_LET_PAT: {
      uint8_t mark = fc->reg_top;
      uint8_t rv = compile_expr(fc, s->as.letpat.init);
      if (rv != mark) {
        cerror(cc, line, "internal compiler error: destructuring source");
      }
      if (s->as.letpat.type) {
        emit_type_check(fc, rv, s->as.letpat.type, line);
      }
      compile_pattern_bind(fc, s->as.letpat.pat, rv, line);
      break;
    }
    case ST_IF: {
      uint8_t mark = fc->reg_top;
      uint8_t cond = compile_expr(fc, s->as.ifs.cond);
      uint32_t jfalse = emit_jump(fc, OP_JZ, true, cond, line);
      reset_regs(fc, mark);
      compile_stmt_scoped(fc, s->as.ifs.then_s);
      if (s->as.ifs.else_s) {
        uint32_t jend = emit_jump(fc, OP_JMP, false, 0, line);
        patch_jump(fc, jfalse, cc->p->code_len, line);
        compile_stmt_scoped(fc, s->as.ifs.else_s);
        patch_jump(fc, jend, cc->p->code_len, line);
      } else {
        patch_jump(fc, jfalse, cc->p->code_len, line);
      }
      break;
    }
    case ST_WHILE: {
      uint32_t loop_start = cc->p->code_len;
      loop_push(fc);
      fc->loops[fc->nloops - 1u].try_depth = fc->ntry;
      uint8_t mark = fc->reg_top;
      uint8_t cond = compile_expr(fc, s->as.whiles.cond);
      uint32_t jexit = emit_jump(fc, OP_JZ, true, cond, line);
      {
        LoopCtx *lc = &fc->loops[fc->nloops - 1u];
        loop_add_patch(&lc->breaks, &lc->nbreaks, &lc->capbreaks, jexit);
      }
      reset_regs(fc, mark);
      compile_stmt_scoped(fc, s->as.whiles.body);
      emit_jump_to(fc, OP_JMP, loop_start, line);
      uint32_t end = cc->p->code_len;
      {
        LoopCtx *lc = &fc->loops[fc->nloops - 1u];
        for (uint32_t i = 0; i < lc->nbreaks; i++) {
          patch_jump(fc, lc->breaks[i], end, line);
        }
        for (uint32_t i = 0; i < lc->ncontinues; i++) {
          patch_jump(fc, lc->continues[i], loop_start, line);
        }
      }
      loop_pop(fc);
      cc->p->funcs[fc->fid].flags |= F_HAS_LOOP;
      break;
    }
    case ST_FOR: {
      if ((s->flags & ST_F_PARALLEL) && !fc->in_module) {
        ParallelRange pr = parallel_range_info(s);
        if (pr.ok &&
            parallel_body_is_safe(fc, s->as.fors.body, pr.var)) {
          emit_parallel_worker_dispatch(fc, s, s->as.fors.body, pr.var,
                                        true, pr.start, pr.end_excl,
                                        pr.step);
          break;
        }
      }
      ScopeMark sm = scope_enter(fc);
      if (s->as.fors.init) {
        compile_stmt(fc, s->as.fors.init);
      }
      loop_push(fc);
      fc->loops[fc->nloops - 1u].try_depth = fc->ntry;
      uint32_t cond_pc = cc->p->code_len;
      uint8_t mark = fc->reg_top;
      if (s->as.fors.cond) {
        uint8_t cr = compile_expr(fc, s->as.fors.cond);
        uint32_t jexit = emit_jump(fc, OP_JZ, true, cr, line);
        LoopCtx *lc = &fc->loops[fc->nloops - 1u];
        loop_add_patch(&lc->breaks, &lc->nbreaks, &lc->capbreaks, jexit);
        reset_regs(fc, mark);
      }
      compile_stmt_scoped(fc, s->as.fors.body);
      if (s->as.fors.update) {
        uint32_t up = cc->p->code_len;
        LoopCtx *lc = &fc->loops[fc->nloops - 1u];
        for (uint32_t i = 0; i < lc->ncontinues; i++) {
          patch_jump(fc, lc->continues[i], up, line);
        }
        uint8_t umark = fc->reg_top;
        (void)compile_expr(fc, s->as.fors.update);
        reset_regs(fc, umark);
      } else {
        LoopCtx *lc = &fc->loops[fc->nloops - 1u];
        for (uint32_t i = 0; i < lc->ncontinues; i++) {
          patch_jump(fc, lc->continues[i], cond_pc, line);
        }
      }
      emit_jump_to(fc, OP_JMP, cond_pc, line);
      uint32_t end = cc->p->code_len;
      {
        LoopCtx *lc = &fc->loops[fc->nloops - 1u];
        for (uint32_t i = 0; i < lc->nbreaks; i++) {
          patch_jump(fc, lc->breaks[i], end, line);
        }
      }
      loop_pop(fc);
      scope_leave(fc, sm);
      cc->p->funcs[fc->fid].flags |= F_HAS_LOOP;
      if (s->flags & ST_F_PARALLEL) {
        cc->p->funcs[fc->fid].reserved |= 8u;
      }
      break;
    }
    case ST_FOREACH: {
      if ((s->flags & ST_F_PARALLEL) && !fc->in_module) {
        Name lv = s->as.foreachs.var;
        if (parallel_body_is_safe(fc, s->as.foreachs.body, lv)) {
          emit_parallel_worker_dispatch(fc, s, s->as.foreachs.body, lv,
                                        false, 0, 0, 0);
          break;
        }
      }
      ScopeMark sm = scope_enter(fc);
      uint8_t mark = fc->reg_top;
      uint8_t seq = compile_expr(fc, s->as.foreachs.iterable);
      if (seq != mark) {
        cerror(cc, line, "internal compiler error: foreach iterable register");
      }
      uint8_t idx = alloc_reg(fc, line);
      uint16_t zero_c = add_const_value(cc, tj_make_int(0), line);
      emit_const_into(fc, idx, zero_c);
      uint8_t item = alloc_reg(fc, line);
      uint8_t one = alloc_reg(fc, line);
      uint16_t one_c = add_const_value(cc, tj_make_int(1), line);
      emit_const_into(fc, one, one_c);
      uint8_t lenr = alloc_reg(fc, line);
      uint8_t cmpr = alloc_reg(fc, line);
      add_local(fc, s->as.foreachs.var, item, line);
      reset_regs(fc, (uint8_t)(cmpr + 1u));
      loop_push(fc);
      fc->loops[fc->nloops - 1u].try_depth = fc->ntry;
      uint32_t test_pc = cc->p->code_len;
      uint16_t len_id = (uint16_t)(TJ_BUILTIN_BASE | BI_LEN);
      emit_byte(fc, OP_CALL);
      emit_byte(fc, lenr);
      emit_byte(fc, seq);
      emit_byte(fc, 1u);
      emit_byte(fc, (uint8_t)(len_id & 0xFF));
      emit_byte(fc, (uint8_t)(len_id >> 8));
      emit_byte(fc, OP_LT);
      emit_byte(fc, cmpr);
      emit_byte(fc, idx);
      emit_byte(fc, lenr);
      uint32_t jexit = emit_jump(fc, OP_JZ, true, cmpr, line);
      {
        LoopCtx *lc = &fc->loops[fc->nloops - 1u];
        loop_add_patch(&lc->breaks, &lc->nbreaks, &lc->capbreaks, jexit);
      }
      uint16_t get_id = (uint16_t)(TJ_BUILTIN_BASE | BI_SEQ_GET);
      emit_byte(fc, OP_CALL);
      emit_byte(fc, item);
      emit_byte(fc, seq);
      emit_byte(fc, 2u);
      emit_byte(fc, (uint8_t)(get_id & 0xFF));
      emit_byte(fc, (uint8_t)(get_id >> 8));
      compile_stmt_scoped(fc, s->as.foreachs.body);
      uint32_t inc_pc = cc->p->code_len;
      {
        LoopCtx *lc = &fc->loops[fc->nloops - 1u];
        for (uint32_t i = 0; i < lc->ncontinues; i++) {
          patch_jump(fc, lc->continues[i], inc_pc, line);
        }
      }
      emit_byte(fc, OP_ADD);
      emit_byte(fc, idx);
      emit_byte(fc, idx);
      emit_byte(fc, one);
      emit_jump_to(fc, OP_JMP, test_pc, line);
      uint32_t end = cc->p->code_len;
      {
        LoopCtx *lc = &fc->loops[fc->nloops - 1u];
        for (uint32_t i = 0; i < lc->nbreaks; i++) {
          patch_jump(fc, lc->breaks[i], end, line);
        }
      }
      loop_pop(fc);
      scope_leave(fc, sm);
      cc->p->funcs[fc->fid].flags |= F_HAS_LOOP;
      if (s->flags & ST_F_PARALLEL) {
        cc->p->funcs[fc->fid].reserved |= 8u;
      }
      break;
    }
    case ST_BREAK: {
      if (fc->nloops == 0) {
        cerror(cc, line, "'break' outside loop");
      }
      LoopCtx *lc = &fc->loops[fc->nloops - 1u];
      emit_try_pop(fc, fc->ntry - lc->try_depth);
      uint32_t pi = emit_deferred_jump(fc, line);
      loop_add_patch(&lc->breaks, &lc->nbreaks, &lc->capbreaks, pi);
      break;
    }
    case ST_CONTINUE: {
      if (fc->nloops == 0) {
        cerror(cc, line, "'continue' outside loop");
      }
      LoopCtx *lc = &fc->loops[fc->nloops - 1u];
      emit_try_pop(fc, fc->ntry - lc->try_depth);
      uint32_t pi = emit_deferred_jump(fc, line);
      loop_add_patch(&lc->continues, &lc->ncontinues, &lc->capcontinues, pi);
      break;
    }
    case ST_TRY: {
      uint32_t tp = emit_jump(fc, OP_TRY, false, 0, line);
      fc->ntry++;
      compile_stmt_scoped(fc, s->as.trys.body);
      fc->ntry--;
      emit_byte(fc, OP_TRY_END);
      uint32_t jend = emit_jump(fc, OP_JMP, false, 0, line);
      uint32_t catch_pc = cc->p->code_len;
      patch_jump(fc, tp, catch_pc, line);
      ScopeMark cm = scope_enter(fc);
      uint8_t mark = fc->reg_top;
      uint8_t er = alloc_reg(fc, line);
      emit_byte(fc, OP_GETEXC);
      emit_byte(fc, er);
      if (s->flags & ST_F_HAS_VAR) {
        reset_regs(fc, (uint8_t)(er + 1u));
        add_local(fc, s->as.trys.var, er, line);
      } else {
        reset_regs(fc, mark);
      }
      compile_stmt(fc, s->as.trys.catch_body);
      scope_leave(fc, cm);
      patch_jump(fc, jend, cc->p->code_len, line);
      break;
    }
    case ST_THROW: {
      uint8_t mark = fc->reg_top;
      uint8_t r = compile_expr(fc, s->as.throws.value);
      emit_byte(fc, OP_THROW);
      emit_byte(fc, r);
      reset_regs(fc, mark);
      break;
    }
    case ST_RETURN: {
      uint8_t mark = fc->reg_top;
      if (s->as.ret.value) {
        uint8_t r = compile_expr(fc, s->as.ret.value);
        if (fc->ret_type) {
          emit_type_check(fc, r, fc->ret_type, line);
        }
        emit_try_pop(fc, fc->ntry);
        emit_byte(fc, OP_RET);
        emit_byte(fc, r);
      } else {
        if (fc->ret_type) {
          uint8_t mark = fc->reg_top;
          uint8_t nr = alloc_reg(fc, line);
          uint16_t nci = add_const_value(cc, TJ_NIL, line);
          emit_const_into(fc, nr, nci);
          emit_type_check(fc, nr, fc->ret_type, line);
          reset_regs(fc, mark);
        }
        emit_try_pop(fc, fc->ntry);
        emit_byte(fc, OP_RETNIL);
      }
      reset_regs(fc, mark);
      break;
    }
    case ST_BLOCK: {
      ScopeMark m = scope_enter(fc);
      for (uint32_t i = 0; i < s->as.block.count; i++) {
        compile_stmt(fc, s->as.block.stmts[i]);
      }
      scope_leave(fc, m);
      break;
    }
    case ST_MODULE:
      compile_module(fc, s->as.module);
      break;
  }
}

static void compile_function_impl(CC *cc, uint32_t fid, FnAst *ast,
                                  bool closure, const Name *caps,
                                  uint32_t ncap, bool in_module,
                                  Name module_name) {
  Program *p = cc->p;
  TjFunc *fn = &p->funcs[fid];
  uint32_t start = p->code_len;
  fn->code_off = start;
  if (ast->nparams > 255u) {
    cerror(cc, ast->line, "function has too many parameters");
  }
  fn->arity = (uint8_t)ast->nparams;
  uint32_t fixed = ast->variadic ? ast->nparams - 1u : ast->nparams;
  uint32_t min_arity = 0;
  bool has_defaults = false;
  for (uint32_t i = 0; i < fixed; i++) {
    if (ast->defaults && ast->defaults[i]) {
      has_defaults = true;
    } else {
      min_arity = i + 1u;
    }
  }
  fn->min_arity = (uint8_t)min_arity;
  fn->variadic = ast->variadic ? 1u : 0u;
  if (has_defaults) {
    fn->flags |= F_DEFAULT_ARGS;
  }
  if (ast->variadic) {
    fn->flags |= F_VARIADIC;
  }
  if (closure) {
    fn->flags |= F_CLOSURE;
  }
  fn->reserved = (uint8_t)((ast->is_async ? 1u : 0u) |
                           (ast->is_coroutine ? 2u : 0u) |
                           (ast->is_thread ? 4u : 0u) |
                           (ast->is_pthread ? TJ_FUNC_PTHREAD : 0u));
  if (ast->is_async || ast->is_coroutine || ast->is_thread) {
    fn->flags |= F_COROUTINE | F_JIT_DISABLED;
  }

  FC fc;
  memset(&fc, 0, sizeof(fc));
  fc.cc = cc;
  fc.fid = fid;
  fc.in_module = in_module;
  fc.module_name = module_name;
  fc.module_cap = -1;
  fc.ret_type = ast->ret_type;
  if (closure) {
    fc.reg_top = 1u;
    fc.max_reg = 1u;
    for (uint32_t i = 0; i < ncap; i++) {
      add_capture_local(&fc, caps[i], (uint8_t)i);
      if (in_module &&
          name_eq(caps[i].s, caps[i].len, module_name.s, module_name.len)) {
        fc.module_cap = (int)i;
      }
    }
    if (in_module && fc.module_cap < 0) {
      cerror(cc, ast->line, "internal error: module capture missing");
    }
  }
  for (uint32_t i = 0; i < ast->nparams; i++) {
    uint8_t r = alloc_reg(&fc, ast->line);
    add_local(&fc, ast->params[i], r, ast->line);
  }

  if (ast->defaults) {
    for (uint32_t i = 0; i < fixed; i++) {
      if (!ast->defaults[i]) {
        continue;
      }
      int preg = lookup_local(&fc, ast->params[i], ast->line, true);
      uint8_t mark = fc.reg_top;
      uint8_t missing = alloc_reg(&fc, ast->line);
      uint16_t mci = add_const_value(cc, TJ_MISSING, ast->line);
      emit_const_into(&fc, missing, mci);
      uint8_t cmp = alloc_reg(&fc, ast->line);
      emit_byte(&fc, OP_EQ);
      emit_byte(&fc, cmp);
      emit_byte(&fc, (uint8_t)preg);
      emit_byte(&fc, missing);
      uint32_t jskip = emit_jump(&fc, OP_JZ, true, cmp, ast->line);
      uint8_t dr = compile_expr(&fc, ast->defaults[i]);
      if (dr != (uint8_t)preg) {
        emit_byte(&fc, OP_MOV);
        emit_byte(&fc, (uint8_t)preg);
        emit_byte(&fc, dr);
      }
      reset_regs(&fc, mark);
      patch_jump(&fc, jskip, cc->p->code_len, ast->line);
    }
  }

  if (ast->param_types) {
    for (uint32_t i = 0; i < ast->nparams; i++) {
      if (ast->param_types[i]) {
        int preg = lookup_local(&fc, ast->params[i], ast->line, true);
        emit_type_check(&fc, (uint8_t)preg, ast->param_types[i], ast->line);
      }
    }
  }
  if (ast->param_patterns) {
    for (uint32_t i = 0; i < ast->nparams; i++) {
      if (ast->param_patterns[i]) {
        int preg = lookup_local(&fc, ast->params[i], ast->line, true);
        compile_pattern_bind(&fc, ast->param_patterns[i], (uint8_t)preg,
                             ast->line);
      }
    }
  }

  compile_stmt(&fc, ast->body);
  if (ast->ret_type) {
    uint8_t nr = alloc_reg(&fc, ast->line);
    uint16_t nci = add_const_value(cc, TJ_NIL, ast->line);
    emit_const_into(&fc, nr, nci);
    emit_type_check(&fc, nr, ast->ret_type, ast->line);
    reset_regs(&fc, 0);
  }
  emit_byte(&fc, OP_RETNIL);

  p->funcs[fid].code_len = p->code_len - start;
  p->funcs[fid].nregs = fc.max_reg;
  free(fc.locals);
  free(fc.patches);
  free(fc.loops);
}

static uint32_t compile_lambda_function_ex(CC *cc, FnAst *ast,
                                           const Name *caps, uint32_t ncap,
                                           bool in_module, Name module_name,
                                           int line) {
  Program *p = cc->p;
  if (p->nfuncs + 1u >= TJ_BUILTIN_BASE) {
    cerror(cc, line, "too many user functions");
  }
  uint32_t fid = p->nfuncs;
  p->funcs = prog_grow(cc, p->funcs, &p->func_cap, p->nfuncs + 1u,
                       sizeof(TjFunc), line);
  TjFunc *tf = &p->funcs[p->nfuncs++];
  memset(tf, 0, sizeof(*tf));
  char name[32];
  int nlen = snprintf(name, sizeof(name), "<lambda:%u>", fid);
  if (nlen < 0) {
    nlen = 0;
  }
  tf->name_off = add_name_blob(cc, name, (uint32_t)nlen, line);
  tf->name_len = (uint16_t)nlen;
  if (cc->nlambdas == cc->cap_lambdas) {
    uint32_t nc = cc->cap_lambdas ? cc->cap_lambdas * 2u : 8u;
    PendingLambda *nl =
        xrealloc(cc->lambdas, (size_t)nc * sizeof(PendingLambda));
    cc->lambdas = nl;
    cc->cap_lambdas = nc;
  }
  Name *cap_copy = ncap ? xmalloc((size_t)ncap * sizeof(Name)) : NULL;
  if (ncap) {
    memcpy(cap_copy, caps, (size_t)ncap * sizeof(Name));
  }
  PendingLambda *pl = &cc->lambdas[cc->nlambdas++];
  pl->fid = fid;
  pl->ast = ast;
  pl->caps = cap_copy;
  pl->ncap = ncap;
  pl->in_module = in_module;
  pl->module_name = module_name;
  pl->owned_ast = NULL;
  pl->owned_params = NULL;
  return fid;
}

static void compile_function(CC *cc, uint32_t fid, FnAst *ast) {
  Name none = {NULL, 0};
  compile_function_impl(cc, fid, ast, false, NULL, 0, false, none);
}

static FnAst *class_init_method(ClassDecl *c) {
  for (uint32_t i = 0; i < c->nmethods; i++) {
    if (c->method_init[i]) {
      return c->methods[i];
    }
  }
  return NULL;
}

static ClassInfo *find_class_info(CC *cc, Name name, bool in_module,
                                  Name module_name) {
  for (uint32_t i = 0; i < cc->nclasses; i++) {
    ClassInfo *ci = &cc->classes[i];
    ClassDecl *c = ci->decl;
    if (ci->in_module == in_module &&
        (!in_module ||
         (module_name.len == ci->module_name.len &&
          (module_name.len == 0 ||
           memcmp(module_name.s, ci->module_name.s, module_name.len) == 0))) &&
        name_eq(c->name.s, c->name.len, name.s, name.len)) {
      return &cc->classes[i];
    }
  }
  return NULL;
}

static uint32_t register_class_meta(CC *cc, ClassDecl *c, bool in_module,
                                    Name module_name) {
  if (c->name.len == 0 || c->name.len > 65535u) {
    cerror(cc, c->line, "class name is too long");
  }
  if (find_class_info(cc, c->name, in_module, module_name)) {
    cerror(cc, c->line, "class '%.*s' is already defined", (int)c->name.len,
           c->name.s);
  }
  if (!in_module && find_func(cc, c->name.s, c->name.len) >= 0) {
    cerror(cc, c->line, "function or class '%.*s' is already defined",
           (int)c->name.len, c->name.s);
  }
  for (uint32_t i = 0; i < c->nfields; i++) {
    for (uint32_t j = 0; j < i; j++) {
      if (name_eq(c->fields[i].name.s, c->fields[i].name.len,
                  c->fields[j].name.s, c->fields[j].name.len)) {
        cerror(cc, c->fields[i].line, "duplicate field '%.*s'",
               (int)c->fields[i].name.len, c->fields[i].name.s);
      }
    }
  }
  FnAst *init = class_init_method(c);
  if (init && init->variadic) {
    cerror(cc, init->line, "constructor cannot be variadic");
  }
  uint32_t nparams = init ? init->nparams
                          : (c->is_struct ? c->nfields : 0u);
  if (nparams > 255u) {
    cerror(cc, c->line, "constructor has too many parameters");
  }
  bool has_defaults = false;
  uint32_t min_arity = 0;
  for (uint32_t i = 0; i < nparams; i++) {
    Expr *def = NULL;
    if (init) {
      def = init->defaults ? init->defaults[i] : NULL;
    } else if (c->is_struct) {
      def = c->fields[i].init;
    }
    if (def) {
      has_defaults = true;
    } else {
      min_arity = i + 1u;
    }
  }
  Program *p = cc->p;
  p->funcs = prog_grow(cc, p->funcs, &p->func_cap, p->nfuncs + 1u,
                       sizeof(TjFunc), c->line);
  uint32_t fid = p->nfuncs++;
  TjFunc *tf = &p->funcs[fid];
  memset(tf, 0, sizeof(*tf));
  if (in_module) {
    uint32_t flen = module_name.len + 1u + c->name.len;
    char *fname = xmalloc(flen);
    memcpy(fname, module_name.s, module_name.len);
    fname[module_name.len] = '.';
    memcpy(fname + module_name.len + 1u, c->name.s, c->name.len);
    tf->name_off = add_name_blob(cc, fname, flen, c->line);
    tf->name_len = (uint16_t)flen;
    free(fname);
  } else {
    tf->name_off = add_name_blob(cc, c->name.s, c->name.len, c->line);
    tf->name_len = (uint16_t)c->name.len;
  }
  tf->arity = (uint8_t)nparams;
  tf->min_arity = (uint8_t)min_arity;
  if (in_module) {
    tf->flags |= F_CLOSURE;
  }
  if (has_defaults) {
    tf->flags |= F_DEFAULT_ARGS;
  }
  if (cc->nclasses == cc->cap_classes) {
    uint32_t nc = cc->cap_classes ? cc->cap_classes * 2u : 8u;
    cc->classes = xrealloc(cc->classes,
                           (size_t)nc * sizeof(ClassInfo));
    cc->cap_classes = nc;
  }
  cc->classes[cc->nclasses].decl = c;
  cc->classes[cc->nclasses].ctor_fid = fid;
  cc->classes[cc->nclasses].in_module = in_module;
  cc->classes[cc->nclasses].module_name = module_name;
  cc->nclasses++;
  return fid;
}

static void compile_class_constructor(CC *cc, ClassInfo *ci) {
  Program *p = cc->p;
  ClassDecl *c = ci->decl;
  uint32_t fid = ci->ctor_fid;
  uint32_t start = p->code_len;
  p->funcs[fid].code_off = start;
  FnAst *init = class_init_method(c);
  Name *params = NULL;
  Expr **defaults = NULL;
  TypeNode **ptypes = NULL;
  uint32_t nparams = 0;
  int line = c->line;
  if (init) {
    params = init->params;
    defaults = init->defaults;
    ptypes = init->param_types;
    nparams = init->nparams;
    line = init->line;
  } else if (c->is_struct) {
    nparams = c->nfields;
    params = nparams ? xmalloc((size_t)nparams * sizeof(Name)) : NULL;
    defaults = nparams ? xmalloc((size_t)nparams * sizeof(Expr *)) : NULL;
    ptypes = nparams ? xmalloc((size_t)nparams * sizeof(TypeNode *)) : NULL;
    for (uint32_t i = 0; i < nparams; i++) {
      params[i] = c->fields[i].name;
      defaults[i] = c->fields[i].init;
      ptypes[i] = c->fields[i].type;
    }
  }

  FC fc;
  memset(&fc, 0, sizeof(fc));
  fc.cc = cc;
  fc.fid = fid;
  fc.module_cap = -1;
  uint32_t param_base = 0;
  if (ci->in_module) {
    fc.reg_top = 1u;
    fc.max_reg = 1u;
    add_capture_local(&fc, ci->module_name, 0);
    fc.in_module = true;
    fc.module_name = ci->module_name;
    fc.module_cap = 0;
    param_base = 1u;
  }
  for (uint32_t i = 0; i < nparams; i++) {
    uint8_t r = alloc_reg(&fc, line);
    add_local(&fc, params[i], r, line);
  }
  for (uint32_t i = 0; i < nparams; i++) {
    if (!defaults || !defaults[i]) {
      continue;
    }
    int preg = lookup_local(&fc, params[i], line, true);
    uint8_t mark = fc.reg_top;
    uint8_t missing = alloc_reg(&fc, line);
    uint16_t mci = add_const_value(cc, TJ_MISSING, line);
    emit_const_into(&fc, missing, mci);
    uint8_t cmp = alloc_reg(&fc, line);
    emit_byte(&fc, OP_EQ);
    emit_byte(&fc, cmp);
    emit_byte(&fc, (uint8_t)preg);
    emit_byte(&fc, missing);
    uint32_t jskip = emit_jump(&fc, OP_JZ, true, cmp, line);
    uint8_t dr = compile_expr(&fc, defaults[i]);
    if (dr != (uint8_t)preg) {
      emit_byte(&fc, OP_MOV);
      emit_byte(&fc, (uint8_t)preg);
      emit_byte(&fc, dr);
    }
    reset_regs(&fc, mark);
    patch_jump(&fc, jskip, cc->p->code_len, line);
  }
  if (ptypes) {
    for (uint32_t i = 0; i < nparams; i++) {
      if (ptypes[i]) {
        int preg = lookup_local(&fc, params[i], line, true);
        emit_type_check(&fc, (uint8_t)preg, ptypes[i], line);
      }
    }
  }

  uint8_t this_reg = alloc_reg(&fc, line);
  uint8_t base = fc.reg_top;
  uint16_t class_key = add_key(cc, (Name){"__class", 7}, line);
  if (c->nfields + c->nmethods + 1u > 255u) {
    cerror(cc, c->line, "class has too many fields");
  }
  for (uint32_t i = 0; i < c->nfields; i++) {
    FieldDecl *fd = &c->fields[i];
    uint16_t key = add_key(cc, fd->name, fd->line);
    uint8_t kr = alloc_reg(&fc, line);
    emit_byte(&fc, OP_KEY);
    emit_byte(&fc, kr);
    emit_byte(&fc, (uint8_t)(key & 0xFF));
    emit_byte(&fc, (uint8_t)(key >> 8));
    uint8_t vr;
    if (c->is_struct && !init) {
      vr = alloc_reg(&fc, line);
      emit_byte(&fc, OP_MOV);
      emit_byte(&fc, vr);
      emit_byte(&fc, (uint8_t)(param_base + i));
    } else if (fd->init) {
      vr = compile_expr(&fc, fd->init);
      if (vr != (uint8_t)(kr + 1u)) {
        cerror(cc, fd->line,
               "internal compiler error: non-contiguous field default");
      }
    } else {
      vr = alloc_reg(&fc, line);
      uint16_t nci = add_const_value(cc, TJ_NIL, fd->line);
      emit_const_into(&fc, vr, nci);
    }
    (void)vr;
  }
  for (uint32_t i = 0; i < c->nmethods; i++) {
    FnAst *m = c->methods[i];
    uint16_t mk = add_key(cc, m->name, m->line);
    uint8_t kr = alloc_reg(&fc, line);
    emit_byte(&fc, OP_KEY);
    emit_byte(&fc, kr);
    emit_byte(&fc, (uint8_t)(mk & 0xFF));
    emit_byte(&fc, (uint8_t)(mk >> 8));
    uint8_t vr = alloc_reg(&fc, line);
    uint16_t nci = add_const_value(cc, TJ_NIL, m->line);
    emit_const_into(&fc, vr, nci);
  }
  {
    uint8_t kr = alloc_reg(&fc, line);
    emit_byte(&fc, OP_KEY);
    emit_byte(&fc, kr);
    emit_byte(&fc, (uint8_t)(class_key & 0xFF));
    emit_byte(&fc, (uint8_t)(class_key >> 8));
    uint8_t vr = alloc_reg(&fc, line);
    uint16_t sci = add_const_string(cc, c->name.s, c->name.len, c->line);
    emit_const_into(&fc, vr, sci);
  }
  emit_byte(&fc, OP_OBJ);
  emit_byte(&fc, this_reg);
  emit_byte(&fc, base);
  emit_byte(&fc, (uint8_t)(c->nfields + c->nmethods + 1u));
  reset_regs(&fc, (uint8_t)(this_reg + 1u));
  Name this_name = {"this", 4};
  add_local(&fc, this_name, this_reg, line);

  for (uint32_t i = 0; i < c->nmethods; i++) {
    FnAst *m = c->methods[i];
    Name caps[2] = {this_name, ci->module_name};
    uint32_t ncap = ci->in_module ? 2u : 1u;
    uint32_t mfid = compile_lambda_function_ex(
        cc, m, caps, ncap, ci->in_module, ci->module_name, m->line);
    uint8_t mark = fc.reg_top;
    uint8_t envr = alloc_reg(&fc, m->line);
    emit_byte(&fc, OP_MOV);
    emit_byte(&fc, envr);
    emit_byte(&fc, this_reg);
    if (ci->in_module) {
      uint8_t envr2 = alloc_reg(&fc, m->line);
      emit_byte(&fc, OP_GETCAP);
      emit_byte(&fc, envr2);
      emit_byte(&fc, (uint8_t)fc.module_cap);
    }
    uint8_t creg = alloc_reg(&fc, m->line);
    emit_byte(&fc, OP_CLOSURE);
    emit_byte(&fc, creg);
    emit_byte(&fc, envr);
    emit_byte(&fc, (uint8_t)ncap);
    emit_byte(&fc, (uint8_t)(mfid & 0xFF));
    emit_byte(&fc, (uint8_t)((mfid >> 8) & 0xFF));
    uint16_t mk = add_key(cc, m->name, m->line);
    emit_byte(&fc, OP_SETPROP);
    emit_byte(&fc, this_reg);
    emit_byte(&fc, creg);
    emit_byte(&fc, (uint8_t)(mk & 0xFF));
    emit_byte(&fc, (uint8_t)(mk >> 8));
    reset_regs(&fc, mark);
  }
  if (init) {
    uint8_t mark = fc.reg_top;
    uint8_t fnreg = alloc_reg(&fc, init->line);
    uint16_t ik = add_key(cc, init->name, init->line);
    emit_byte(&fc, OP_GETPROP);
    emit_byte(&fc, fnreg);
    emit_byte(&fc, this_reg);
    emit_byte(&fc, (uint8_t)(ik & 0xFF));
    emit_byte(&fc, (uint8_t)(ik >> 8));
    emit_byte(&fc, OP_CALLV);
    emit_byte(&fc, fnreg);
    emit_byte(&fc, fnreg);
    emit_byte(&fc, (uint8_t)param_base);
    emit_byte(&fc, (uint8_t)nparams);
    reset_regs(&fc, mark);
  }
  for (uint32_t i = 0; i < c->nfields; i++) {
    FieldDecl *fd = &c->fields[i];
    if (!fd->type) {
      continue;
    }
    uint8_t mark = fc.reg_top;
    uint8_t fv = alloc_reg(&fc, fd->line);
    uint16_t fk = add_key(cc, fd->name, fd->line);
    emit_byte(&fc, OP_GETPROP);
    emit_byte(&fc, fv);
    emit_byte(&fc, this_reg);
    emit_byte(&fc, (uint8_t)(fk & 0xFF));
    emit_byte(&fc, (uint8_t)(fk >> 8));
    emit_type_check(&fc, fv, fd->type, fd->line);
    reset_regs(&fc, mark);
  }
  emit_byte(&fc, OP_RET);
  emit_byte(&fc, this_reg);

  p->funcs[fid].code_len = p->code_len - start;
  p->funcs[fid].nregs = fc.max_reg;
  free(fc.locals);
  free(fc.patches);
  free(fc.loops);
  if (!init && c->is_struct) {
    free(params);
    free(defaults);
    free(ptypes);
  }
}

/* ========================================================================= */
/* Mandatory static type checking and type inference                         */
/* ========================================================================= */

/*
 * The runtime is deliberately gradual at dynamic boundaries (any/unknown
 * values), but everything the compiler can prove is checked before codegen.
 * This pass runs on the parsed AST, before scalar replacement and bytecode
 * emission, so it adds zero bytes to the generated Program/VM.
 */

typedef struct TC TC;
typedef struct ST ST;
typedef struct TCFunc TCFunc;
typedef struct TCClass TCClass;
typedef struct TCFfiStruct TCFfiStruct;
typedef struct TCModule TCModule;
typedef struct TCShape TCShape;

typedef enum {
  ST_UNKNOWN = 0,
  ST_ANY,
  ST_NIL,
  ST_BOOL,
  ST_STRING,
  ST_REGEX,
  ST_NUM,
  ST_NUMBER,
  ST_FLOAT,
  ST_ARRAY,
  ST_TYPED_ARRAY,
  ST_OBJECT,
  ST_MAP,
  ST_FUNCTION,
  ST_CLASS,
  ST_FFI_STRUCT,
  ST_MOD,
  ST_COROUTINE,
  ST_TASK,
  ST_RAW_PTR,
  ST_RAW_SLICE,
  ST_OPTIONAL
} STKind;

typedef struct {
  Name name;
  ST *type;
} TCShapeField;

struct TCShape {
  TCShapeField *fields;
  uint32_t nfields;
  bool open;
};

struct ST {
  STKind kind;
  TjNumKind num;
  ST *elem;
  TCFunc *func;
  TCClass *klass;
  TCFfiStruct *ffi;
  TCModule *mod;
  TCShape *shape;
};

typedef struct {
  Name name;
  ST *type;
  ST *ann_type;
  TypeNode *ann_node;
  ST *infer_acc;
  bool explicit_type;
  bool is_module;
  uint32_t depth;
} TCVar;

struct TCFunc {
  Name name;
  FnAst *ast;
  TCModule *mod;
  TCClass *klass;
  bool is_method;
  bool is_lambda;
  bool is_extern;
  bool is_ffi_ctor;
  bool is_ctor;
  bool is_async;
  bool is_coroutine;
  bool is_thread;
  bool is_pthread;
  bool variadic;
  uint32_t nparams;
  uint32_t fixed_count;
  uint32_t min_arity;
  Name *param_names;
  TypeNode **param_nodes;
  Expr **defaults;
  Pattern **patterns;
  ST **param_types;
  bool *param_explicit;
  ST **param_acc;
  ST *rest_acc;
  TypeNode *ret_node;
  ST *ret_type;
  bool ret_explicit;
  ST *pass_ret_acc;
  ST *self_type;
  TCFunc *next_all;
};

struct TCClass {
  ClassDecl *decl;
  TCModule *mod;
  ST *type;
  ST **field_types;
  bool *field_explicit;
  ST **field_acc;
  TCFunc **methods;
  uint32_t nmethods;
  FnAst *init_ast;
  TCFunc *init_method;
  TCFunc *ctor;
  TCClass *next_all;
};

struct TCFfiStruct {
  FfiStructAst *decl;
  Name name;
  ST *type;
  ST **field_types;
  uint32_t nfields;
  TCFfiStruct *next_all;
};

struct TCModule {
  Name name;
  struct ModuleAst *ast;
  TCModule *parent;
  ST *type;
  TCFunc **funcs;
  uint32_t nfuncs;
  TCClass **classes;
  uint32_t nclasses;
  TCModule **submodules;
  uint32_t nsubmodules;
  TCVar *vars;
  uint32_t nvars;
  TypeDecl **types;
  uint32_t ntypes;
  TCModule *next_all;
};

typedef struct TCLambdaEntry {
  Expr *expr;
  TCFunc *fn;
  struct TCLambdaEntry *next;
} TCLambdaEntry;

struct TC {
  jmp_buf jb;
  char *err;
  size_t errcap;
  AstProgram *ast;
  Arena arena;
  bool report;
  int pass;

  ST *t_unknown;
  ST *t_any;
  ST *t_nil;
  ST *t_bool;
  ST *t_string;
  ST *t_regex;
  ST *t_number;
  ST *t_float;
  ST *t_object;
  ST *t_map;
  ST *t_array_any;
  ST *t_function_any;
  ST *t_nums[NUM_F64 + 1];
  ST *t_typed[NUM_F64 + 1];

  TCFunc **user_funcs;
  uint32_t nuser;
  TCFunc **extern_funcs;
  uint32_t nextern;
  TCFunc **ffi_ctors;
  uint32_t nffi_ctors;
  TCClass **top_classes;
  uint32_t ntop_classes;
  TCModule **top_modules;
  uint32_t ntop_modules;
  TCFfiStruct **ffi_structs;
  uint32_t nffi_structs;

  TCFunc *all_funcs;
  TCClass *all_classes;
  TCModule *all_modules;
  TCFfiStruct *all_ffis;
  TCLambdaEntry *lambdas;

  TCVar *vars;
  uint32_t nvars;
  uint32_t cap_vars;
  uint32_t depth;
  uint32_t local_floor;

  TCFunc *cur_fn;
  TCModule *cur_module;
  int loop_depth;
};

static void *tc_zalloc(TC *tc, size_t n) {
  return arena_zalloc(&tc->arena, n ? n : 1u, 8);
}

static void tc_error(TC *tc, int line, const char *fmt, ...)
    __attribute__((noreturn, format(printf, 3, 4)));

static void tc_error(TC *tc, int line, const char *fmt, ...) {
  char msg[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  if (tc->err && tc->errcap) {
    snprintf(tc->err, tc->errcap, "line %d: %s", line, msg);
  }
  longjmp(tc->jb, 1);
}

static void tc_report(TC *tc, int line, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void tc_report(TC *tc, int line, const char *fmt, ...) {
  if (!tc->report) {
    return;
  }
  char msg[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  if (tc->err && tc->errcap) {
    snprintf(tc->err, tc->errcap, "line %d: %s", line, msg);
  }
  longjmp(tc->jb, 1);
}

static ST *tc_new_type(TC *tc, STKind kind) {
  ST *t = tc_zalloc(tc, sizeof(*t));
  t->kind = kind;
  t->num = NUM_NONE;
  return t;
}

static ST *tc_num_type(TC *tc, TjNumKind kind) {
  if (kind < NUM_INT29 || kind > NUM_F64) {
    return tc->t_unknown;
  }
  if (!tc->t_nums[kind]) {
    ST *t = tc_new_type(tc, ST_NUM);
    t->num = kind;
    tc->t_nums[kind] = t;
  }
  return tc->t_nums[kind];
}

static ST *tc_typed_type(TC *tc, TjNumKind kind) {
  if (kind < NUM_INT29 || kind > NUM_F64) {
    return tc->t_unknown;
  }
  if (!tc->t_typed[kind]) {
    ST *t = tc_new_type(tc, ST_TYPED_ARRAY);
    t->num = kind;
    tc->t_typed[kind] = t;
  }
  return tc->t_typed[kind];
}

static ST *tc_array_type(TC *tc, ST *elem) {
  ST *t = tc_new_type(tc, ST_ARRAY);
  t->elem = elem ? elem : tc->t_unknown;
  return t;
}

static ST *tc_optional_type(TC *tc, ST *elem) {
  if (!elem) {
    elem = tc->t_unknown;
  }
  if (elem->kind == ST_OPTIONAL) {
    return elem;
  }
  ST *t = tc_new_type(tc, ST_OPTIONAL);
  t->elem = elem;
  return t;
}

static ST *tc_func_type(TC *tc, TCFunc *fn) {
  if (!fn) {
    return tc->t_function_any;
  }
  if (!fn->self_type) {
    ST *t = tc_new_type(tc, ST_FUNCTION);
    t->func = fn;
    fn->self_type = t;
  }
  return fn->self_type;
}

static ST *tc_wrap_type(TC *tc, STKind kind, ST *elem) {
  ST *t = tc_new_type(tc, kind);
  t->elem = elem ? elem : tc->t_unknown;
  return t;
}

static TjNumKind tc_raw_elem_kind(ST *elem) {
  if (!elem || elem->kind != ST_NUM) {
    return NUM_NONE;
  }
  if (elem->num < NUM_INT29 || elem->num > NUM_F64) {
    return NUM_NONE;
  }
  return elem->num;
}

static ST *tc_raw_type(TC *tc, STKind kind, ST *elem, TjNumKind ek) {
  ST *t = tc_new_type(tc, kind);
  t->elem = elem ? elem : tc->t_unknown;
  t->num = ek;
  return t;
}

static bool tc_num_is_float_kind(TjNumKind k) {
  return k == NUM_F32 || k == NUM_F64;
}

static bool tc_num_is_unsigned_kind(TjNumKind k) {
  return k == NUM_U8 || k == NUM_U16 || k == NUM_U32 || k == NUM_U64;
}

static int tc_num_rank_kind(TjNumKind k) {
  switch (k) {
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

static bool tc_is_unknownish(ST *t) {
  return !t || t->kind == ST_UNKNOWN || t->kind == ST_ANY;
}

static bool tc_is_numeric(ST *t) {
  return t && (t->kind == ST_NUM || t->kind == ST_NUMBER ||
               t->kind == ST_FLOAT);
}

static bool tc_is_integer(ST *t) {
  if (!t) {
    return false;
  }
  if (t->kind == ST_NUM) {
    return !tc_num_is_float_kind(t->num);
  }
  return t->kind == ST_NUMBER;
}

static bool tc_is_float_type(ST *t) {
  if (!t) {
    return false;
  }
  if (t->kind == ST_FLOAT) {
    return true;
  }
  return t->kind == ST_NUM && tc_num_is_float_kind(t->num);
}

static bool tc_type_same(ST *a, ST *b) {
  if (a == b) {
    return true;
  }
  if (!a || !b || a->kind != b->kind) {
    return false;
  }
  switch (a->kind) {
    case ST_NUM:
    case ST_TYPED_ARRAY:
      return a->num == b->num;
    case ST_ARRAY:
    case ST_OPTIONAL:
    case ST_COROUTINE:
    case ST_TASK:
    case ST_RAW_PTR:
    case ST_RAW_SLICE:
      return tc_type_same(a->elem, b->elem);
    case ST_CLASS:
      return a->klass == b->klass;
    case ST_FFI_STRUCT:
      return a->ffi == b->ffi;
    case ST_MOD:
      return a->mod == b->mod;
    case ST_FUNCTION:
      return a->func == b->func;
    default:
      return true;
  }
}

static void tc_buf_add_n(char *buf, size_t cap, size_t *used,
                         const char *s, size_t n) {
  if (!cap || *used >= cap) {
    return;
  }
  size_t room = cap - *used - 1u;
  if (n > room) {
    n = room;
  }
  if (n) {
    memcpy(buf + *used, s, n);
    *used += n;
  }
  buf[*used] = '\0';
}

static void tc_buf_add(char *buf, size_t cap, size_t *used, const char *s) {
  tc_buf_add_n(buf, cap, used, s, strlen(s));
}

static const char *tc_num_name(TjNumKind k) {
  switch (k) {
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
    default: return "any";
  }
}

static const char *tc_typed_name(TjNumKind k) {
  switch (k) {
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
    default: return "array";
  }
}

static void tc_st_append(TC *tc, ST *t, char *buf, size_t cap,
                         size_t *used, int depth) {
  if (!t || depth > 32) {
    tc_buf_add(buf, cap, used, "unknown");
    return;
  }
  switch (t->kind) {
    case ST_UNKNOWN: tc_buf_add(buf, cap, used, "unknown"); return;
    case ST_ANY: tc_buf_add(buf, cap, used, "any"); return;
    case ST_NIL: tc_buf_add(buf, cap, used, "nil"); return;
    case ST_BOOL: tc_buf_add(buf, cap, used, "bool"); return;
    case ST_STRING: tc_buf_add(buf, cap, used, "string"); return;
    case ST_REGEX: tc_buf_add(buf, cap, used, "regex"); return;
    case ST_NUM: tc_buf_add(buf, cap, used, tc_num_name(t->num)); return;
    case ST_NUMBER: tc_buf_add(buf, cap, used, "number"); return;
    case ST_FLOAT: tc_buf_add(buf, cap, used, "float"); return;
    case ST_ARRAY:
      tc_buf_add(buf, cap, used, "array<");
      tc_st_append(tc, t->elem, buf, cap, used, depth + 1);
      tc_buf_add(buf, cap, used, ">");
      return;
    case ST_TYPED_ARRAY:
      tc_buf_add(buf, cap, used, tc_typed_name(t->num));
      return;
    case ST_OBJECT: tc_buf_add(buf, cap, used, "object"); return;
    case ST_MAP: tc_buf_add(buf, cap, used, "map"); return;
    case ST_FUNCTION: tc_buf_add(buf, cap, used, "function"); return;
    case ST_CLASS:
      if (t->klass) {
        tc_buf_add_n(buf, cap, used, t->klass->decl->name.s,
                     t->klass->decl->name.len);
      } else {
        tc_buf_add(buf, cap, used, "object");
      }
      return;
    case ST_FFI_STRUCT:
      if (t->ffi) {
        tc_buf_add_n(buf, cap, used, t->ffi->name.s, t->ffi->name.len);
      } else {
        tc_buf_add(buf, cap, used, "struct");
      }
      return;
    case ST_MOD: tc_buf_add(buf, cap, used, "module"); return;
    case ST_COROUTINE: tc_buf_add(buf, cap, used, "coroutine"); return;
    case ST_TASK: tc_buf_add(buf, cap, used, "task"); return;
    case ST_RAW_PTR:
      tc_buf_add(buf, cap, used, "raw_ptr<");
      tc_st_append(tc, t->elem, buf, cap, used, depth + 1);
      tc_buf_add(buf, cap, used, ">");
      return;
    case ST_RAW_SLICE:
      tc_buf_add(buf, cap, used, "raw_slice<");
      tc_st_append(tc, t->elem, buf, cap, used, depth + 1);
      tc_buf_add(buf, cap, used, ">");
      return;
    case ST_OPTIONAL:
      tc_buf_add(buf, cap, used, "optional<");
      tc_st_append(tc, t->elem, buf, cap, used, depth + 1);
      tc_buf_add(buf, cap, used, ">");
      return;
  }
  tc_buf_add(buf, cap, used, "unknown");
}

static void tc_st_name(TC *tc, ST *t, char *buf, size_t cap) {
  if (!buf || !cap) {
    return;
  }
  buf[0] = '\0';
  size_t used = 0;
  tc_st_append(tc, t, buf, cap, &used, 0);
}

static TCFunc *tc_find_user_func(TC *tc, Name name) {
  for (uint32_t i = 0; i < tc->nuser; i++) {
    TCFunc *f = tc->user_funcs[i];
    if (name_eq(f->name.s, f->name.len, name.s, name.len)) {
      return f;
    }
  }
  return NULL;
}

static TCFunc *tc_find_extern_func(TC *tc, Name name) {
  for (uint32_t i = 0; i < tc->nextern; i++) {
    TCFunc *f = tc->extern_funcs[i];
    if (name_eq(f->name.s, f->name.len, name.s, name.len)) {
      return f;
    }
  }
  return NULL;
}

static TCFunc *tc_find_ffi_ctor(TC *tc, Name name) {
  for (uint32_t i = 0; i < tc->nffi_ctors; i++) {
    TCFunc *f = tc->ffi_ctors[i];
    if (name_eq(f->name.s, f->name.len, name.s, name.len)) {
      return f;
    }
  }
  return NULL;
}

static TCClass *tc_find_top_class(TC *tc, Name name) {
  for (uint32_t i = 0; i < tc->ntop_classes; i++) {
    TCClass *c = tc->top_classes[i];
    if (name_eq(c->decl->name.s, c->decl->name.len, name.s, name.len)) {
      return c;
    }
  }
  return NULL;
}

static TCFunc *tc_find_global_func(TC *tc, Name name) {
  TCFunc *f = tc_find_user_func(tc, name);
  if (f) {
    return f;
  }
  f = tc_find_extern_func(tc, name);
  if (f) {
    return f;
  }
  f = tc_find_ffi_ctor(tc, name);
  if (f) {
    return f;
  }
  TCClass *c = tc_find_top_class(tc, name);
  if (c) {
    return c->ctor;
  }
  return NULL;
}

static TCModule *tc_find_module_name(TC *tc, Name name) {
  for (uint32_t i = 0; i < tc->ntop_modules; i++) {
    TCModule *m = tc->top_modules[i];
    if (name_eq(m->name.s, m->name.len, name.s, name.len)) {
      return m;
    }
  }
  return NULL;
}

static TCModule *tc_find_submodule(TCModule *mod, Name name) {
  if (!mod) {
    return NULL;
  }
  for (uint32_t i = 0; i < mod->nsubmodules; i++) {
    TCModule *m = mod->submodules[i];
    if (name_eq(m->name.s, m->name.len, name.s, name.len)) {
      return m;
    }
  }
  return NULL;
}

static TCFunc *tc_find_module_func(TCModule *mod, Name name) {
  if (!mod) {
    return NULL;
  }
  for (uint32_t i = 0; i < mod->nfuncs; i++) {
    TCFunc *f = mod->funcs[i];
    if (name_eq(f->name.s, f->name.len, name.s, name.len)) {
      return f;
    }
  }
  return NULL;
}

static TCClass *tc_find_module_class(TCModule *mod, Name name) {
  if (!mod) {
    return NULL;
  }
  for (uint32_t i = 0; i < mod->nclasses; i++) {
    TCClass *c = mod->classes[i];
    if (name_eq(c->decl->name.s, c->decl->name.len, name.s, name.len)) {
      return c;
    }
  }
  return NULL;
}

static TCVar *tc_find_module_var(TCModule *mod, Name name) {
  if (!mod) {
    return NULL;
  }
  for (uint32_t i = 0; i < mod->nvars; i++) {
    TCVar *v = &mod->vars[i];
    if (name_eq(v->name.s, v->name.len, name.s, name.len)) {
      return v;
    }
  }
  return NULL;
}

static TCFfiStruct *tc_find_ffi_struct(TC *tc, Name name) {
  for (uint32_t i = 0; i < tc->nffi_structs; i++) {
    TCFfiStruct *f = tc->ffi_structs[i];
    if (name_eq(f->name.s, f->name.len, name.s, name.len)) {
      return f;
    }
  }
  return NULL;
}

static TypeDecl *tc_find_alias_owner(TC *tc, Name name, TCModule *mod,
                                     TCModule **owner) {
  for (TCModule *m = mod; m; m = m->parent) {
    for (uint32_t i = 0; i < m->ntypes; i++) {
      TypeDecl *d = m->types[i];
      if (name_eq(d->name.s, d->name.len, name.s, name.len)) {
        if (owner) *owner = m;
        return d;
      }
    }
  }
  if (tc->ast) {
    for (uint32_t i = 0; i < tc->ast->ntypes; i++) {
      TypeDecl *d = tc->ast->types[i];
      if (name_eq(d->name.s, d->name.len, name.s, name.len)) {
        if (owner) *owner = NULL;
        return d;
      }
    }
  }
  return NULL;
}

static bool tc_typed_array_kind(Name name, TjNumKind *out) {
  static const struct {
    const char *name;
    TjNumKind kind;
  } names[] = {
      {"int_array", NUM_INT29},     {"i8_array", NUM_I8},
      {"int8_array", NUM_I8},       {"i16_array", NUM_I16},
      {"int16_array", NUM_I16},     {"i32_array", NUM_I32},
      {"int32_array", NUM_I32},     {"i64_array", NUM_I64},
      {"int64_array", NUM_I64},     {"u8_array", NUM_U8},
      {"byte_array", NUM_U8},       {"uint8_array", NUM_U8},
      {"u16_array", NUM_U16},       {"uint16_array", NUM_U16},
      {"u32_array", NUM_U32},       {"uint_array", NUM_U32},
      {"uint32_array", NUM_U32},    {"u64_array", NUM_U64},
      {"uint64_array", NUM_U64},    {"f32_array", NUM_F32},
      {"float32_array", NUM_F32},   {"f64_array", NUM_F64},
      {"float_array", NUM_F64},     {"double_array", NUM_F64},
      {"float64_array", NUM_F64},
  };
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    size_t n = strlen(names[i].name);
    if (name_eq(name.s, name.len, names[i].name, (uint32_t)n)) {
      *out = names[i].kind;
      return true;
    }
  }
  return false;
}

static Name tc_name_base(Name name) {
  for (uint32_t i = name.len; i-- > 0;) {
    if (name.s[i] == '.') {
      Name out;
      out.s = name.s + i + 1u;
      out.len = name.len - i - 1u;
      return out;
    }
  }
  return name;
}

static TCModule *tc_module_by_path(TC *tc, const char *s, uint32_t len) {
  if (!s || !len) {
    return NULL;
  }
  uint32_t start = 0;
  TCModule *mod = NULL;
  while (start < len) {
    uint32_t end = start;
    while (end < len && s[end] != '.') {
      end++;
    }
    Name seg = {s + start, end - start};
    if (!mod) {
      mod = tc_find_module_name(tc, seg);
    } else {
      mod = tc_find_submodule(mod, seg);
    }
    if (!mod) {
      return NULL;
    }
    start = end + 1u;
  }
  return mod;
}

static TCClass *tc_find_class(TC *tc, Name name, TCModule *mod) {
  Name base = tc_name_base(name);
  if (base.len != name.len) {
    TCModule *owner =
        tc_module_by_path(tc, name.s, name.len - base.len - 1u);
    if (owner) {
      TCClass *c = tc_find_module_class(owner, base);
      if (c) return c;
    }
  }
  for (TCModule *m = mod; m; m = m->parent) {
    TCClass *c = tc_find_module_class(m, name);
    if (c) return c;
  }
  return tc_find_top_class(tc, name);
}

static bool tc_resolve_type_node(TC *tc, TypeNode *node, TCModule *mod,
                                 int depth, ST **out) {
  if (!node) {
    *out = tc->t_unknown;
    return true;
  }
  if (depth > 32) {
    *out = tc->t_unknown;
    return false;
  }
  switch (node->kind) {
    case TY_ARRAY: {
      ST *elem = tc->t_unknown;
      if (!tc_resolve_type_node(tc, node->elem, mod, depth + 1, &elem)) {
        return false;
      }
      *out = tc_array_type(tc, elem);
      return true;
    }
    case TY_NULLABLE: {
      ST *elem = tc->t_unknown;
      if (!tc_resolve_type_node(tc, node->elem, mod, depth + 1, &elem)) {
        return false;
      }
      *out = tc_optional_type(tc, elem);
      return true;
    }
    case TY_NAMED: {
      TCModule *owner = mod;
      TypeDecl *alias = tc_find_alias_owner(tc, node->name, mod, &owner);
      if (alias) {
        return tc_resolve_type_node(tc, alias->type, owner, depth + 1, out);
      }
      if (node->nparams) {
        if (name_is_literal(node->name, "array") && node->nparams == 1u) {
          ST *elem = tc->t_unknown;
          if (!tc_resolve_type_node(tc, node->params[0], mod, depth + 1,
                                    &elem)) {
            return false;
          }
          *out = tc_array_type(tc, elem);
          return true;
        }
        if ((name_is_literal(node->name, "optional") ||
             name_is_literal(node->name, "Option")) &&
            node->nparams == 1u) {
          ST *elem = tc->t_unknown;
          if (!tc_resolve_type_node(tc, node->params[0], mod, depth + 1,
                                    &elem)) {
            return false;
          }
          *out = tc_optional_type(tc, elem);
          return true;
        }
        if ((name_is_literal(node->name, "task") ||
             name_is_literal(node->name, "Task")) &&
            node->nparams == 1u) {
          ST *elem = tc->t_unknown;
          if (!tc_resolve_type_node(tc, node->params[0], mod, depth + 1,
                                    &elem)) {
            return false;
          }
          *out = tc_wrap_type(tc, ST_TASK, elem);
          return true;
        }
        if ((name_is_literal(node->name, "coroutine") ||
             name_is_literal(node->name, "Coroutine")) &&
            node->nparams == 1u) {
          ST *elem = tc->t_unknown;
          if (!tc_resolve_type_node(tc, node->params[0], mod, depth + 1,
                                    &elem)) {
            return false;
          }
          *out = tc_wrap_type(tc, ST_COROUTINE, elem);
          return true;
        }
        if ((name_is_literal(node->name, "raw_ptr") ||
             name_is_literal(node->name, "raw_memory_ptr")) &&
            node->nparams == 1u) {
          ST *elem = tc->t_unknown;
          if (!tc_resolve_type_node(tc, node->params[0], mod, depth + 1,
                                    &elem)) {
            return false;
          }
          TjNumKind ek = tc_raw_elem_kind(elem);
          if (ek == NUM_NONE && tc->report) {
            tc_report(tc, node->line,
                      "raw_ptr element type must be a concrete numeric type");
          }
          *out = tc_raw_type(tc, ST_RAW_PTR, elem, ek);
          return true;
        }
        if ((name_is_literal(node->name, "raw_slice") ||
             name_is_literal(node->name, "raw_memory_slice")) &&
            node->nparams == 1u) {
          ST *elem = tc->t_unknown;
          if (!tc_resolve_type_node(tc, node->params[0], mod, depth + 1,
                                    &elem)) {
            return false;
          }
          TjNumKind ek = tc_raw_elem_kind(elem);
          if (ek == NUM_NONE && tc->report) {
            tc_report(
                tc, node->line,
                "raw_slice element type must be a concrete numeric type");
          }
          *out = tc_raw_type(tc, ST_RAW_SLICE, elem, ek);
          return true;
        }
        *out = tc->t_unknown;
        return true;
      }
      if (name_is_literal(node->name, "any")) {
        *out = tc->t_any;
        return true;
      }
      if (name_is_literal(node->name, "number")) {
        *out = tc->t_number;
        return true;
      }
      if (name_is_literal(node->name, "float")) {
        *out = tc->t_float;
        return true;
      }
      if (name_is_literal(node->name, "int")) {
        *out = tc_num_type(tc, NUM_INT29);
        return true;
      }
      static const struct {
        const char *name;
        TjNumKind kind;
      } nums[] = {
          {"i8", NUM_I8},   {"i16", NUM_I16}, {"i32", NUM_I32},
          {"i64", NUM_I64}, {"u8", NUM_U8},   {"u16", NUM_U16},
          {"u32", NUM_U32}, {"u64", NUM_U64}, {"f32", NUM_F32},
          {"f64", NUM_F64},
      };
      for (size_t i = 0; i < sizeof(nums) / sizeof(nums[0]); i++) {
        if (name_eq(node->name.s, node->name.len, nums[i].name,
                    (uint32_t)strlen(nums[i].name))) {
          *out = tc_num_type(tc, nums[i].kind);
          return true;
        }
      }
      if (name_is_literal(node->name, "bool")) {
        *out = tc->t_bool;
        return true;
      }
      if (name_is_literal(node->name, "string") ||
          name_is_literal(node->name, "cstr") ||
          name_is_literal(node->name, "cstring")) {
        *out = tc->t_string;
        return true;
      }
      if (name_is_literal(node->name, "nil") ||
          name_is_literal(node->name, "void")) {
        *out = tc->t_nil;
        return true;
      }
      if (name_is_literal(node->name, "array")) {
        *out = tc->t_array_any;
        return true;
      }
      if (name_is_literal(node->name, "object")) {
        *out = tc->t_object;
        return true;
      }
      if (name_is_literal(node->name, "map")) {
        *out = tc->t_map;
        return true;
      }
      if (name_is_literal(node->name, "function")) {
        *out = tc->t_function_any;
        return true;
      }
      if (name_is_literal(node->name, "task")) {
        *out = tc_wrap_type(tc, ST_TASK, tc->t_unknown);
        return true;
      }
      if (name_is_literal(node->name, "coroutine")) {
        *out = tc_wrap_type(tc, ST_COROUTINE, tc->t_unknown);
        return true;
      }
      if (name_is_literal(node->name, "raw_ptr") ||
          name_is_literal(node->name, "raw_memory_ptr")) {
        *out = tc_raw_type(tc, ST_RAW_PTR, tc->t_unknown, NUM_NONE);
        return true;
      }
      if (name_is_literal(node->name, "raw_slice") ||
          name_is_literal(node->name, "raw_memory_slice")) {
        *out = tc_raw_type(tc, ST_RAW_SLICE, tc->t_unknown, NUM_NONE);
        return true;
      }
      if (name_is_literal(node->name, "ptr") ||
          name_is_literal(node->name, "pointer")) {
        *out = tc->t_any;
        return true;
      }
      TjNumKind tk;
      Name base = tc_name_base(node->name);
      if (tc_typed_array_kind(base, &tk)) {
        *out = tc_typed_type(tc, tk);
        return true;
      }
      TCClass *klass = tc_find_class(tc, node->name, mod);
      if (klass) {
        *out = klass->type;
        return true;
      }
      TCFfiStruct *ffi = tc_find_ffi_struct(tc, base);
      if (ffi) {
        *out = ffi->type;
        return true;
      }
      *out = tc->t_unknown;
      return true;
    }
  }
  *out = tc->t_unknown;
  return true;
}

static ST *tc_resolve_type(TC *tc, TypeNode *node, TCModule *mod) {
  ST *out = tc->t_unknown;
  (void)tc_resolve_type_node(tc, node, mod, 0, &out);
  return out;
}

static void tc_type_string(TC *tc, TypeNode *node, TCModule *mod,
                           char *buf, size_t cap, int depth) {
  if (!buf || !cap) {
    return;
  }
  buf[0] = '\0';
  size_t used = 0;
  if (!node) {
    tc_buf_add(buf, cap, &used, "any");
    return;
  }
  if (depth > 32) {
    tc_buf_add(buf, cap, &used, "unknown");
    return;
  }
  switch (node->kind) {
    case TY_ARRAY: {
      tc_buf_add(buf, cap, &used, "array<");
      char inner[192];
      tc_type_string(tc, node->elem, mod, inner, sizeof(inner), depth + 1);
      tc_buf_add(buf, cap, &used, inner);
      tc_buf_add(buf, cap, &used, ">");
      return;
    }
    case TY_NULLABLE: {
      tc_buf_add(buf, cap, &used, "optional<");
      char inner[192];
      tc_type_string(tc, node->elem, mod, inner, sizeof(inner), depth + 1);
      tc_buf_add(buf, cap, &used, inner);
      tc_buf_add(buf, cap, &used, ">");
      return;
    }
    case TY_NAMED: {
      TCModule *owner = mod;
      TypeDecl *alias = tc_find_alias_owner(tc, node->name, mod, &owner);
      if (alias) {
        tc_type_string(tc, alias->type, owner, buf, cap, depth + 1);
        return;
      }
      if (node->nparams == 1u &&
          (name_is_literal(node->name, "array") ||
           name_is_literal(node->name, "optional") ||
           name_is_literal(node->name, "Option") ||
           name_is_literal(node->name, "task") ||
           name_is_literal(node->name, "Task") ||
           name_is_literal(node->name, "coroutine") ||
           name_is_literal(node->name, "Coroutine") ||
           name_is_literal(node->name, "raw_ptr") ||
           name_is_literal(node->name, "raw_memory_ptr") ||
           name_is_literal(node->name, "raw_slice") ||
           name_is_literal(node->name, "raw_memory_slice"))) {
        const char *prefix = "array<";
        const char *close = ">";
        if (name_is_literal(node->name, "optional") ||
            name_is_literal(node->name, "Option")) {
          prefix = "optional<";
        } else if (name_is_literal(node->name, "task") ||
                   name_is_literal(node->name, "Task")) {
          prefix = "task<";
        } else if (name_is_literal(node->name, "coroutine") ||
                   name_is_literal(node->name, "Coroutine")) {
          prefix = "coroutine<";
        } else if (name_is_literal(node->name, "raw_ptr") ||
                   name_is_literal(node->name, "raw_memory_ptr")) {
          prefix = "raw_ptr<";
        } else if (name_is_literal(node->name, "raw_slice") ||
                   name_is_literal(node->name, "raw_memory_slice")) {
          prefix = "raw_slice<";
        }
        tc_buf_add(buf, cap, &used, prefix);
        char inner[192];
        tc_type_string(tc, node->params[0], mod, inner, sizeof(inner),
                       depth + 1);
        tc_buf_add(buf, cap, &used, inner);
        tc_buf_add(buf, cap, &used, close);
        return;
      }
      tc_buf_add_n(buf, cap, &used, node->name.s, node->name.len);
      return;
    }
  }
}

static ST *tc_ffi_code_type(TC *tc, uint16_t code) {
  switch (code & 0x7FFFu) {
    case TJ_FFI_VOID: return tc->t_nil;
    case TJ_FFI_I8: return tc_num_type(tc, NUM_I8);
    case TJ_FFI_I16: return tc_num_type(tc, NUM_I16);
    case TJ_FFI_I32: return tc_num_type(tc, NUM_I32);
    case TJ_FFI_I64: return tc_num_type(tc, NUM_I64);
    case TJ_FFI_U8: return tc_num_type(tc, NUM_U8);
    case TJ_FFI_U16: return tc_num_type(tc, NUM_U16);
    case TJ_FFI_U32: return tc_num_type(tc, NUM_U32);
    case TJ_FFI_U64: return tc_num_type(tc, NUM_U64);
    case TJ_FFI_F32: return tc_num_type(tc, NUM_F32);
    case TJ_FFI_F64: return tc_num_type(tc, NUM_F64);
    case TJ_FFI_PTR: return tc->t_any;
    case TJ_FFI_CSTRING: return tc->t_string;
    case TJ_FFI_BOOL: return tc->t_bool;
    default: return tc->t_unknown;
  }
}

static ST *tc_resolve_ffi_node(TC *tc, TypeNode *node, TCModule *mod) {
  if (!node || node->kind != TY_NAMED || node->nparams != 0) {
    return tc->t_unknown;
  }
  uint16_t code = 0;
  if (ffi_scalar_type_code(node->name, &code)) {
    return tc_ffi_code_type(tc, code);
  }
  Name base = tc_name_base(node->name);
  TCFfiStruct *fs = tc_find_ffi_struct(tc, base);
  if (fs) {
    return fs->type;
  }
  TCClass *klass = tc_find_class(tc, node->name, mod);
  if (klass) {
    return klass->type;
  }
  return tc->t_unknown;
}

static TCShape *tc_new_shape(TC *tc, uint32_t nfields, bool open) {
  TCShape *s = tc_zalloc(tc, sizeof(*s));
  s->nfields = nfields;
  s->open = open;
  if (nfields) {
    s->fields = tc_zalloc(tc, (size_t)nfields * sizeof(TCShapeField));
  }
  return s;
}

static ST *tc_object_type(TC *tc, TCShape *shape) {
  ST *t = tc_new_type(tc, ST_OBJECT);
  t->shape = shape;
  return t;
}

static ST *tc_join(TC *tc, ST *a, ST *b);

static TCShape *tc_join_shapes(TC *tc, TCShape *a, TCShape *b) {
  if (!a || !b) {
    return NULL;
  }
  uint32_t maxf = a->nfields + b->nfields;
  TCShape *out = tc_new_shape(tc, 0, a->open || b->open);
  if (maxf) {
    out->fields = tc_zalloc(tc, (size_t)maxf * sizeof(TCShapeField));
  }
  uint32_t n = 0;
  for (uint32_t i = 0; i < a->nfields; i++) {
    ST *bt = tc->t_any;
    bool found = false;
    for (uint32_t j = 0; j < b->nfields; j++) {
      if (name_eq(a->fields[i].name.s, a->fields[i].name.len,
                  b->fields[j].name.s, b->fields[j].name.len)) {
        bt = b->fields[j].type;
        found = true;
        break;
      }
    }
    out->fields[n].name = a->fields[i].name;
    out->fields[n].type =
        found ? tc_join(tc, a->fields[i].type, bt) : tc->t_any;
    n++;
  }
  for (uint32_t j = 0; j < b->nfields; j++) {
    bool found = false;
    for (uint32_t i = 0; i < a->nfields; i++) {
      if (name_eq(a->fields[i].name.s, a->fields[i].name.len,
                  b->fields[j].name.s, b->fields[j].name.len)) {
        found = true;
        break;
      }
    }
    if (!found && n < maxf) {
      out->fields[n].name = b->fields[j].name;
      out->fields[n].type = tc->t_any;
      n++;
    }
  }
  out->nfields = n;
  return out;
}

static ST *tc_join(TC *tc, ST *a, ST *b) {
  if (!a) return b;
  if (!b) return a;
  if (a == b || tc_type_same(a, b)) return a;
  if (a->kind == ST_UNKNOWN) return b;
  if (b->kind == ST_UNKNOWN) return a;
  if (a->kind == ST_ANY || b->kind == ST_ANY) return tc->t_any;
  if (tc_is_numeric(a) && tc_is_numeric(b)) {
    if (a->kind == ST_NUM && b->kind == ST_NUM && a->num == b->num) {
      return a;
    }
    return tc->t_number;
  }
  if (a->kind == ST_ARRAY && b->kind == ST_ARRAY) {
    return tc_array_type(tc, tc_join(tc, a->elem, b->elem));
  }
  if (a->kind == ST_OBJECT && b->kind == ST_OBJECT) {
    if (a->shape && b->shape) {
      TCShape *s = tc_join_shapes(tc, a->shape, b->shape);
      return tc_object_type(tc, s);
    }
    return tc->t_object;
  }
  if ((a->kind == ST_OBJECT && b->kind == ST_MAP) ||
      (a->kind == ST_MAP && b->kind == ST_OBJECT)) {
    return tc->t_object;
  }
  if (a->kind == ST_TYPED_ARRAY && b->kind == ST_TYPED_ARRAY &&
      a->num == b->num) {
    return a;
  }
  if (a->kind == ST_FUNCTION && b->kind == ST_FUNCTION &&
      a->func == b->func) {
    return a;
  }
  if (a->kind == ST_COROUTINE && b->kind == ST_COROUTINE) {
    return tc_wrap_type(tc, ST_COROUTINE, tc_join(tc, a->elem, b->elem));
  }
  if (a->kind == ST_TASK && b->kind == ST_TASK) {
    return tc_wrap_type(tc, ST_TASK, tc_join(tc, a->elem, b->elem));
  }
  if ((a->kind == ST_RAW_PTR && b->kind == ST_RAW_PTR) ||
      (a->kind == ST_RAW_SLICE && b->kind == ST_RAW_SLICE)) {
    if (tc_type_same(a->elem, b->elem)) {
      return a;
    }
    return tc->t_any;
  }
  if (a->kind == ST_OPTIONAL || b->kind == ST_OPTIONAL) {
    if (a->kind == ST_OPTIONAL && b->kind == ST_OPTIONAL) {
      return tc_optional_type(tc, tc_join(tc, a->elem, b->elem));
    }
    ST *inner = a->kind == ST_OPTIONAL ? a->elem : b->elem;
    ST *other = a->kind == ST_OPTIONAL ? b : a;
    if (other->kind == ST_NIL) {
      return tc_optional_type(tc, inner);
    }
    return tc_optional_type(tc, tc_join(tc, inner, other));
  }
  if ((a->kind == ST_NIL && b->kind == ST_OPTIONAL) ||
      (b->kind == ST_NIL && a->kind == ST_OPTIONAL)) {
    return a->kind == ST_OPTIONAL ? a : b;
  }
  return tc->t_any;
}

static ST *tc_promote_numeric(TC *tc, ST *a, ST *b, int line) {
  if (a->kind == ST_ANY || b->kind == ST_ANY) {
    return tc->t_any;
  }
  if (a->kind == ST_UNKNOWN || b->kind == ST_UNKNOWN) {
    return tc->t_unknown;
  }
  if (a->kind == ST_NUMBER || b->kind == ST_NUMBER) {
    return tc->t_number;
  }
  if (a->kind == ST_FLOAT || b->kind == ST_FLOAT) {
    if ((a->kind == ST_NUM && a->num == NUM_F64) ||
        (b->kind == ST_NUM && b->num == NUM_F64)) {
      return tc_num_type(tc, NUM_F64);
    }
    return tc->t_float;
  }
  TjNumKind ka = a->num;
  TjNumKind kb = b->num;
  bool fa = tc_num_is_float_kind(ka);
  bool fb = tc_num_is_float_kind(kb);
  if (fa || fb) {
    if (ka == NUM_F64 || kb == NUM_F64) {
      return tc_num_type(tc, NUM_F64);
    }
    return tc_num_type(tc, NUM_F32);
  }
  bool ua = tc_num_is_unsigned_kind(ka);
  bool ub = tc_num_is_unsigned_kind(kb);
  int ra = tc_num_rank_kind(ka);
  int rb = tc_num_rank_kind(kb);
  if (ua == ub) {
    return tc_num_type(tc, ra >= rb ? ka : kb);
  }
  TjNumKind uk = ua ? ka : kb;
  TjNumKind sk = ua ? kb : ka;
  int ru = tc_num_rank_kind(uk);
  int rs = tc_num_rank_kind(sk);
  if (ru < rs) {
    return tc_num_type(tc, sk);
  }
  switch (ru) {
    case 1: return tc_num_type(tc, NUM_I16);
    case 2: return tc_num_type(tc, NUM_INT29);
    case 4: return tc_num_type(tc, NUM_I64);
    default:
      tc_report(tc, line,
                "mixed u64 and signed integer requires an explicit conversion");
      return tc->t_any;
  }
}

static bool tc_assignable(TC *tc, ST *src, ST *dst) {
  if (!src || !dst) {
    return true;
  }
  if (src == dst || tc_type_same(src, dst)) {
    return true;
  }
  if (src->kind == ST_ANY || src->kind == ST_UNKNOWN ||
      dst->kind == ST_ANY || dst->kind == ST_UNKNOWN) {
    return true;
  }
  if (dst->kind == ST_OPTIONAL) {
    if (src->kind == ST_NIL) {
      return true;
    }
    if (src->kind == ST_OPTIONAL) {
      return tc_assignable(tc, src->elem, dst->elem);
    }
    return tc_assignable(tc, src, dst->elem);
  }
  if (src->kind == ST_OPTIONAL) {
    return false;
  }
  if (dst->kind == ST_NUMBER) {
    return tc_is_numeric(src);
  }
  if (dst->kind == ST_FLOAT) {
    return tc_is_float_type(src) || src->kind == ST_NUMBER;
  }
  if (dst->kind == ST_NUM) {
    if (src->kind == ST_NUMBER) {
      return true;
    }
    if (src->kind == ST_FLOAT) {
      return tc_num_is_float_kind(dst->num);
    }
    return src->kind == ST_NUM && src->num == dst->num;
  }
  if (dst->kind == ST_TYPED_ARRAY) {
    return src->kind == ST_TYPED_ARRAY && src->num == dst->num;
  }
  if (dst->kind == ST_ARRAY) {
    if (src->kind == ST_ARRAY) {
      if (src->elem && src->elem->kind == ST_UNKNOWN) {
        return true;
      }
      if (src->elem && src->elem->kind == ST_ANY) {
        return dst->elem &&
               (dst->elem->kind == ST_ANY ||
                dst->elem->kind == ST_UNKNOWN);
      }
      return tc_assignable(tc, src->elem, dst->elem);
    }
    if (src->kind == ST_TYPED_ARRAY) {
      if (!dst->elem) return false;
      if (dst->elem->kind == ST_ANY || dst->elem->kind == ST_UNKNOWN ||
          dst->elem->kind == ST_NUMBER) {
        return true;
      }
      if (dst->elem->kind == ST_FLOAT) {
        return tc_num_is_float_kind(src->num);
      }
      return dst->elem->kind == ST_NUM && dst->elem->num == src->num;
    }
    return false;
  }
  if (dst->kind == ST_OBJECT) {
    return src->kind == ST_OBJECT || src->kind == ST_MAP;
  }
  if (dst->kind == ST_MAP) {
    return src->kind == ST_MAP || src->kind == ST_OBJECT;
  }
  if (dst->kind == ST_FUNCTION) {
    return src->kind == ST_FUNCTION;
  }
  if (dst->kind == ST_CLASS) {
    if (src->kind != ST_CLASS || !src->klass || !dst->klass) {
      return false;
    }
    if (src->klass == dst->klass) {
      return true;
    }
    return name_eq(src->klass->decl->name.s, src->klass->decl->name.len,
                   dst->klass->decl->name.s, dst->klass->decl->name.len);
  }
  if (dst->kind == ST_FFI_STRUCT) {
    return src->kind == ST_FFI_STRUCT &&
           (src->ffi == dst->ffi ||
            (src->ffi && dst->ffi &&
             name_eq(src->ffi->name.s, src->ffi->name.len,
                     dst->ffi->name.s, dst->ffi->name.len)));
  }
  if (dst->kind == ST_MOD) {
    return src->kind == ST_MOD && src->mod == dst->mod;
  }
  if (dst->kind == ST_COROUTINE || dst->kind == ST_TASK) {
    return src->kind == dst->kind;
  }
  if (dst->kind == ST_RAW_PTR || dst->kind == ST_RAW_SLICE) {
    return src->kind == dst->kind &&
           tc_assignable(tc, src->elem, dst->elem);
  }
  if (dst->kind == ST_NIL) {
    return src->kind == ST_NIL;
  }
  return src->kind == dst->kind;
}

static bool tc_ffi_assignable(TC *tc, ST *src, ST *dst) {
  if (!dst || dst->kind == ST_ANY || dst->kind == ST_UNKNOWN) {
    return true;
  }
  if (dst->kind == ST_STRING) {
    return tc_assignable(tc, src, dst);
  }
  if (dst->kind == ST_NUM) {
    return tc_is_numeric(src) || src->kind == ST_OPTIONAL ||
           src->kind == ST_NIL;
  }
  if (dst->kind == ST_FFI_STRUCT || dst->kind == ST_CLASS) {
    return tc_assignable(tc, src, dst);
  }
  return tc_assignable(tc, src, dst);
}

static void tc_mark_shape_open(ST *t) {
  if (t && t->kind == ST_OBJECT && t->shape) {
    t->shape->open = true;
  }
}

static void tc_init_primitives(TC *tc) {
  tc->t_unknown = tc_new_type(tc, ST_UNKNOWN);
  tc->t_any = tc_new_type(tc, ST_ANY);
  tc->t_nil = tc_new_type(tc, ST_NIL);
  tc->t_bool = tc_new_type(tc, ST_BOOL);
  tc->t_string = tc_new_type(tc, ST_STRING);
  tc->t_regex = tc_new_type(tc, ST_REGEX);
  tc->t_number = tc_new_type(tc, ST_NUMBER);
  tc->t_float = tc_new_type(tc, ST_FLOAT);
  tc->t_object = tc_new_type(tc, ST_OBJECT);
  tc->t_map = tc_new_type(tc, ST_MAP);
  tc->t_array_any = tc_array_type(tc, tc->t_any);
  tc->t_function_any = tc_new_type(tc, ST_FUNCTION);
  for (int k = NUM_INT29; k <= NUM_F64; k++) {
    (void)tc_num_type(tc, (TjNumKind)k);
  }
}

static TCFunc *tc_new_func_base(TC *tc) {
  TCFunc *f = tc_zalloc(tc, sizeof(*f));
  f->next_all = tc->all_funcs;
  tc->all_funcs = f;
  return f;
}

static TCFunc *tc_new_func_ast(TC *tc, FnAst *ast, TCModule *mod,
                               TCClass *klass, bool is_method) {
  TCFunc *f = tc_new_func_base(tc);
  f->name = ast->name;
  f->ast = ast;
  f->mod = mod;
  f->klass = klass;
  f->is_method = is_method;
  f->is_async = ast->is_async;
  f->is_coroutine = ast->is_coroutine;
  f->is_thread = ast->is_thread;
  f->is_pthread = ast->is_pthread;
  f->variadic = ast->variadic;
  f->nparams = ast->nparams;
  f->param_names = ast->params;
  f->param_nodes = ast->param_types;
  f->defaults = ast->defaults;
  f->patterns = ast->param_patterns;
  f->ret_node = ast->ret_type;
  return f;
}

static void tc_init_func_sig(TC *tc, TCFunc *f) {
  uint32_t n = f->nparams;
  if (n) {
    f->param_types = tc_zalloc(tc, (size_t)n * sizeof(ST *));
    f->param_explicit = tc_zalloc(tc, (size_t)n * sizeof(bool));
    f->param_acc = tc_zalloc(tc, (size_t)n * sizeof(ST *));
  }
  for (uint32_t i = 0; i < n; i++) {
    TypeNode *pt = f->param_nodes ? f->param_nodes[i] : NULL;
    if (f->is_extern || f->is_ffi_ctor) {
      f->param_types[i] = tc_resolve_ffi_node(tc, pt, f->mod);
      f->param_explicit[i] = true;
    } else if (pt) {
      f->param_types[i] = tc_resolve_type(tc, pt, f->mod);
      f->param_explicit[i] = true;
    } else {
      f->param_types[i] = tc->t_unknown;
      f->param_explicit[i] = false;
    }
  }
  f->fixed_count = f->variadic ? (n ? n - 1u : 0u) : n;
  if (f->variadic && n && !f->param_explicit[n - 1u]) {
    f->param_types[n - 1u] = tc_array_type(tc, tc->t_unknown);
  }
  uint32_t min_arity = 0;
  for (uint32_t i = 0; i < f->fixed_count; i++) {
    if (f->defaults && f->defaults[i]) {
      continue;
    }
    min_arity = i + 1u;
  }
  f->min_arity = min_arity;
  if (f->is_ffi_ctor) {
    f->ret_explicit = true;
  } else if (f->is_extern) {
    f->ret_type = f->ret_node
        ? tc_resolve_ffi_node(tc, f->ret_node, f->mod)
        : tc->t_nil;
    f->ret_explicit = true;
  } else if (f->ret_node) {
    f->ret_type = tc_resolve_type(tc, f->ret_node, f->mod);
    f->ret_explicit = true;
  } else {
    f->ret_type = tc->t_unknown;
    f->ret_explicit = false;
  }
}

static TCFfiStruct *tc_new_ffi_skeleton(TC *tc, FfiStructAst *sa) {
  TCFfiStruct *fs = tc_zalloc(tc, sizeof(*fs));
  fs->decl = sa;
  fs->name = sa->name;
  fs->nfields = sa->nfields;
  fs->type = tc_new_type(tc, ST_FFI_STRUCT);
  fs->type->ffi = fs;
  if (sa->nfields) {
    fs->field_types = tc_zalloc(tc, (size_t)sa->nfields * sizeof(ST *));
  }
  fs->next_all = tc->all_ffis;
  tc->all_ffis = fs;
  return fs;
}

static TCClass *tc_new_class(TC *tc, ClassDecl *decl, TCModule *mod) {
  TCClass *c = tc_zalloc(tc, sizeof(*c));
  c->decl = decl;
  c->mod = mod;
  c->type = tc_new_type(tc, ST_CLASS);
  c->type->klass = c;
  uint32_t nf = decl->nfields;
  if (nf) {
    c->field_types = tc_zalloc(tc, (size_t)nf * sizeof(ST *));
    c->field_explicit = tc_zalloc(tc, (size_t)nf * sizeof(bool));
    c->field_acc = tc_zalloc(tc, (size_t)nf * sizeof(ST *));
    for (uint32_t i = 0; i < nf; i++) {
      c->field_types[i] = tc->t_unknown;
    }
  }
  uint32_t nm = decl->nmethods;
  if (nm) {
    c->methods = tc_zalloc(tc, (size_t)nm * sizeof(TCFunc *));
    c->nmethods = nm;
    for (uint32_t i = 0; i < nm; i++) {
      FnAst *m = decl->methods[i];
      TCFunc *mf = tc_new_func_ast(tc, m, mod, c, true);
      c->methods[i] = mf;
      bool is_init = decl->method_init && decl->method_init[i];
      if (!is_init) {
        is_init = name_is_literal(m->name, "init") ||
                  name_is_literal(m->name, "constructor") ||
                  (m->name.len == decl->name.len &&
                   memcmp(m->name.s, decl->name.s, m->name.len) == 0);
      }
      if (is_init && !c->init_method) {
        c->init_ast = m;
        c->init_method = mf;
      }
    }
  }
  TCFunc *ctor = tc_new_func_base(tc);
  ctor->name = decl->name;
  ctor->mod = mod;
  ctor->klass = c;
  ctor->is_ctor = true;
  ctor->ret_type = c->type;
  ctor->ret_explicit = true;
  c->ctor = ctor;
  c->next_all = tc->all_classes;
  tc->all_classes = c;
  return c;
}

static TCModule *tc_build_module(TC *tc, struct ModuleAst *ast,
                                 TCModule *parent) {
  TCModule *mod = tc_zalloc(tc, sizeof(*mod));
  mod->name = ast->name;
  mod->ast = ast;
  mod->parent = parent;
  mod->type = tc_new_type(tc, ST_MOD);
  mod->type->mod = mod;
  mod->next_all = tc->all_modules;
  tc->all_modules = mod;

  uint32_t nfn = 0, ncls = 0, nsub = 0, nvar = 0, ntype = 0;
  for (uint32_t i = 0; i < ast->count; i++) {
    ModuleItem *it = &ast->items[i];
    switch (it->kind) {
      case MOD_FN: nfn++; break;
      case MOD_CLASS: ncls++; break;
      case MOD_MODULE: nsub++; break;
      case MOD_TYPE: ntype++; break;
      case MOD_STMT:
        if (it->as.stmt && it->as.stmt->kind == ST_LET) nvar++;
        break;
    }
  }
  if (nfn) mod->funcs = tc_zalloc(tc, (size_t)nfn * sizeof(TCFunc *));
  if (ncls) mod->classes = tc_zalloc(tc, (size_t)ncls * sizeof(TCClass *));
  if (nsub) {
    mod->submodules = tc_zalloc(tc, (size_t)nsub * sizeof(TCModule *));
  }
  if (nvar) mod->vars = tc_zalloc(tc, (size_t)nvar * sizeof(TCVar));
  if (ntype) mod->types = tc_zalloc(tc, (size_t)ntype * sizeof(TypeDecl *));

  for (uint32_t i = 0; i < ast->count; i++) {
    ModuleItem *it = &ast->items[i];
    switch (it->kind) {
      case MOD_FN:
        mod->funcs[mod->nfuncs++] =
            tc_new_func_ast(tc, it->as.fn, mod, NULL, false);
        break;
      case MOD_CLASS:
        mod->classes[mod->nclasses++] =
            tc_new_class(tc, it->as.klass, mod);
        break;
      case MOD_MODULE:
        mod->submodules[mod->nsubmodules++] =
            tc_build_module(tc, it->as.module, mod);
        break;
      case MOD_TYPE:
        mod->types[mod->ntypes++] = it->as.type_decl;
        break;
      case MOD_STMT:
        if (it->as.stmt && it->as.stmt->kind == ST_LET) {
          TCVar *v = &mod->vars[mod->nvars++];
          memset(v, 0, sizeof(*v));
          v->name = it->as.stmt->as.let.name;
          v->is_module = true;
          v->type = tc->t_unknown;
          v->ann_node = it->as.stmt->as.let.type;
        }
        break;
    }
  }
  return mod;
}

static void tc_build(TC *tc) {
  AstProgram *ast = tc->ast;
  tc_init_primitives(tc);

  /* FFI struct skeletons first, then resolve their field types. */
  if (ast->nffi_structs) {
    tc->ffi_structs =
        tc_zalloc(tc, (size_t)ast->nffi_structs * sizeof(TCFfiStruct *));
    tc->nffi_structs = ast->nffi_structs;
    for (uint32_t i = 0; i < ast->nffi_structs; i++) {
      tc->ffi_structs[i] = tc_new_ffi_skeleton(tc, ast->ffi_structs[i]);
    }
    for (uint32_t i = 0; i < ast->nffi_structs; i++) {
      TCFfiStruct *fs = tc->ffi_structs[i];
      for (uint32_t j = 0; j < fs->nfields; j++) {
        fs->field_types[j] =
            tc_resolve_ffi_node(tc, fs->decl->field_types[j], NULL);
      }
    }
  }

  /* Top-level modules. */
  if (ast->ntop) {
    uint32_t nm = 0;
    for (uint32_t i = 0; i < ast->ntop; i++) {
      if (ast->top[i] && ast->top[i]->kind == ST_MODULE) nm++;
    }
    if (nm) {
      tc->top_modules = tc_zalloc(tc, (size_t)nm * sizeof(TCModule *));
      for (uint32_t i = 0; i < ast->ntop; i++) {
        Stmt *s = ast->top[i];
        if (s && s->kind == ST_MODULE) {
          tc->top_modules[tc->ntop_modules++] =
              tc_build_module(tc, s->as.module, NULL);
        }
      }
    }
  }

  /* Top-level classes. */
  if (ast->nclasses) {
    tc->top_classes =
        tc_zalloc(tc, (size_t)ast->nclasses * sizeof(TCClass *));
    tc->ntop_classes = ast->nclasses;
    for (uint32_t i = 0; i < ast->nclasses; i++) {
      tc->top_classes[i] = tc_new_class(tc, ast->classes[i], NULL);
    }
  }

  /* User functions. */
  if (ast->nfns) {
    tc->user_funcs = tc_zalloc(tc, (size_t)ast->nfns * sizeof(TCFunc *));
    tc->nuser = ast->nfns;
    for (uint32_t i = 0; i < ast->nfns; i++) {
      tc->user_funcs[i] =
          tc_new_func_ast(tc, ast->fns[i], NULL, NULL, false);
    }
  }

  /* Extern functions. */
  if (ast->nextern_fns) {
    tc->extern_funcs =
        tc_zalloc(tc, (size_t)ast->nextern_fns * sizeof(TCFunc *));
    tc->nextern = ast->nextern_fns;
    for (uint32_t i = 0; i < ast->nextern_fns; i++) {
      ExternFnAst *ef = ast->extern_fns[i];
      TCFunc *f = tc_new_func_base(tc);
      f->name = ef->name;
      f->is_extern = true;
      f->nparams = ef->nparams;
      f->param_names = ef->params;
      f->param_nodes = ef->param_types;
      f->ret_node = ef->ret_type;
      f->mod = NULL;
      tc->extern_funcs[i] = f;
    }
  }

  /* Synthetic FFI struct constructors. */
  if (tc->nffi_structs) {
    tc->ffi_ctors =
        tc_zalloc(tc, (size_t)tc->nffi_structs * sizeof(TCFunc *));
    tc->nffi_ctors = tc->nffi_structs;
    for (uint32_t i = 0; i < tc->nffi_structs; i++) {
      TCFfiStruct *fs = tc->ffi_structs[i];
      TCFunc *f = tc_new_func_base(tc);
      f->name = fs->name;
      f->is_ffi_ctor = true;
      f->nparams = fs->nfields;
      f->param_names = fs->decl->field_names;
      f->param_nodes = fs->decl->field_types;
      f->ret_type = fs->type;
      f->ret_explicit = true;
      f->mod = NULL;
      tc->ffi_ctors[i] = f;
    }
  }

  /* Resolve all explicit class field annotations. */
  for (TCClass *c = tc->all_classes; c; c = c->next_all) {
    for (uint32_t i = 0; i < c->decl->nfields; i++) {
      FieldDecl *fd = &c->decl->fields[i];
      if (fd->type) {
        c->field_types[i] = tc_resolve_type(tc, fd->type, c->mod);
        c->field_explicit[i] = true;
      } else {
        c->field_types[i] = tc->t_unknown;
        c->field_explicit[i] = false;
      }
    }
  }

  /* Resolve module variable annotations. */
  for (TCModule *m = tc->all_modules; m; m = m->next_all) {
    for (uint32_t i = 0; i < m->nvars; i++) {
      TCVar *v = &m->vars[i];
      if (v->ann_node) {
        v->ann_type = tc_resolve_type(tc, v->ann_node, m);
        v->type = v->ann_type;
        v->explicit_type = true;
      } else {
        v->type = tc->t_unknown;
        v->explicit_type = false;
      }
    }
  }

  /* Resolve signatures of all non-constructor functions. */
  for (TCFunc *f = tc->all_funcs; f; f = f->next_all) {
    if (f->is_ctor) {
      continue;
    }
    tc_init_func_sig(tc, f);
  }

  /* Wire class constructors to init() or struct fields. */
  for (TCClass *c = tc->all_classes; c; c = c->next_all) {
    TCFunc *ctor = c->ctor;
    if (c->init_method) {
      TCFunc *init = c->init_method;
      ctor->nparams = init->nparams;
      ctor->fixed_count = init->fixed_count;
      ctor->min_arity = init->min_arity;
      ctor->variadic = init->variadic;
      ctor->param_names = init->param_names;
      ctor->param_nodes = init->param_nodes;
      ctor->defaults = init->defaults;
      ctor->param_types = init->param_types;
      ctor->param_explicit = init->param_explicit;
      ctor->param_acc = init->param_acc;
      ctor->rest_acc = init->rest_acc;
    } else if (c->decl->is_struct) {
      uint32_t nf = c->decl->nfields;
      ctor->nparams = nf;
      ctor->fixed_count = nf;
      ctor->variadic = false;
      if (nf) {
        ctor->param_names =
            tc_zalloc(tc, (size_t)nf * sizeof(Name));
        ctor->param_nodes =
            tc_zalloc(tc, (size_t)nf * sizeof(TypeNode *));
        ctor->defaults =
            tc_zalloc(tc, (size_t)nf * sizeof(Expr *));
        ctor->param_types =
            tc_zalloc(tc, (size_t)nf * sizeof(ST *));
        ctor->param_explicit =
            tc_zalloc(tc, (size_t)nf * sizeof(bool));
        ctor->param_acc =
            tc_zalloc(tc, (size_t)nf * sizeof(ST *));
        uint32_t min_arity = 0;
        for (uint32_t i = 0; i < nf; i++) {
          FieldDecl *fd = &c->decl->fields[i];
          ctor->param_names[i] = fd->name;
          ctor->param_nodes[i] = fd->type;
          ctor->defaults[i] = fd->init;
          ctor->param_types[i] = c->field_types[i];
          ctor->param_explicit[i] = c->field_explicit[i];
          if (!fd->init) {
            min_arity = i + 1u;
          }
        }
        ctor->min_arity = min_arity;
      } else {
        ctor->min_arity = 0;
      }
    } else {
      ctor->nparams = 0;
      ctor->fixed_count = 0;
      ctor->min_arity = 0;
      ctor->variadic = false;
    }
  }
}

static ST *tc_expr(TC *tc, Expr *e);
static void tc_stmt(TC *tc, Stmt *s);

static void tc_reset_locals(TC *tc) {
  tc->nvars = 0;
  tc->depth = 0;
  tc->local_floor = 0;
  tc->loop_depth = 0;
}

static void tc_push_scope(TC *tc) {
  if (tc->depth >= 255u) {
    tc_report(tc, 0, "blocks are nested too deeply");
  }
  tc->depth++;
}

static void tc_pop_scope(TC *tc) {
  if (tc->depth == 0) {
    return;
  }
  while (tc->nvars > 0 && tc->vars[tc->nvars - 1u].depth == tc->depth) {
    tc->nvars--;
  }
  tc->depth--;
}

static TCVar *tc_find_local(TC *tc, Name name) {
  for (uint32_t i = tc->nvars; i-- > tc->local_floor;) {
    TCVar *v = &tc->vars[i];
    if (name_eq(v->name.s, v->name.len, name.s, name.len)) {
      return v;
    }
  }
  return NULL;
}

static void tc_add_local(TC *tc, Name name, ST *type, bool explicit_type,
                         int line) {
  if (tc->depth == 0) {
    tc_push_scope(tc);
  }
  for (uint32_t i = tc->nvars; i-- > tc->local_floor;) {
    TCVar *v = &tc->vars[i];
    if (v->depth != tc->depth) {
      break;
    }
    if (name_eq(v->name.s, v->name.len, name.s, name.len)) {
      tc_report(tc, line, "'%.*s' is already declared in this scope",
                (int)name.len, name.s);
      return;
    }
  }
  if (tc->nvars == tc->cap_vars) {
    uint32_t nc = tc->cap_vars ? tc->cap_vars * 2u : 32u;
    TCVar *nv = xrealloc(tc->vars, (size_t)nc * sizeof(TCVar));
    tc->vars = nv;
    tc->cap_vars = nc;
  }
  TCVar *v = &tc->vars[tc->nvars++];
  memset(v, 0, sizeof(*v));
  v->name = name;
  v->type = type ? type : tc->t_unknown;
  v->explicit_type = explicit_type;
  v->depth = tc->depth;
}

static TCVar *tc_find_visible_module_var(TC *tc, Name name) {
  for (TCModule *m = tc->cur_module; m; m = m->parent) {
    TCVar *v = tc_find_module_var(m, name);
    if (v) return v;
  }
  return NULL;
}

static TCFunc *tc_find_visible_module_func(TC *tc, Name name) {
  for (TCModule *m = tc->cur_module; m; m = m->parent) {
    TCFunc *f = tc_find_module_func(m, name);
    if (f) return f;
  }
  return NULL;
}

static TCClass *tc_find_visible_module_class(TC *tc, Name name) {
  for (TCModule *m = tc->cur_module; m; m = m->parent) {
    TCClass *c = tc_find_module_class(m, name);
    if (c) return c;
  }
  return NULL;
}

static TCModule *tc_find_visible_module(TC *tc, Name name) {
  for (TCModule *m = tc->cur_module; m; m = m->parent) {
    TCModule *sub = tc_find_submodule(m, name);
    if (sub) return sub;
  }
  return NULL;
}

static ST *tc_module_member_value(TC *tc, TCModule *mod, Name name) {
  if (!mod) {
    return NULL;
  }
  TCVar *v = tc_find_module_var(mod, name);
  if (v) {
    return v->type ? v->type : tc->t_unknown;
  }
  TCFunc *f = tc_find_module_func(mod, name);
  if (f) {
    return tc_func_type(tc, f);
  }
  TCClass *c = tc_find_module_class(mod, name);
  if (c) {
    return tc_func_type(tc, c->ctor);
  }
  TCModule *sub = tc_find_submodule(mod, name);
  if (sub) {
    return sub->type;
  }
  return NULL;
}

static void tc_type_mismatch_node(TC *tc, ST *got, TypeNode *expected,
                                  TCModule *mod, int line) {
  if (!tc->report) {
    return;
  }
  char ebuf[256];
  char gbuf[128];
  tc_type_string(tc, expected, mod, ebuf, sizeof(ebuf), 0);
  tc_st_name(tc, got, gbuf, sizeof(gbuf));
  tc_error(tc, line,
           "type error: value does not match type '%s' (got '%s')", ebuf,
           gbuf);
}

static void tc_expect_node(TC *tc, ST *got, TypeNode *expected,
                           TCModule *mod, int line) {
  if (!expected) {
    return;
  }
  ST *dst = tc_resolve_type(tc, expected, mod);
  if (!tc_assignable(tc, got, dst)) {
    tc_type_mismatch_node(tc, got, expected, mod, line);
  }
}

static void tc_type_mismatch_st(TC *tc, ST *got, ST *expected, int line,
                                const char *where) {
  if (!tc->report) {
    return;
  }
  char ebuf[192];
  char gbuf[128];
  tc_st_name(tc, expected, ebuf, sizeof(ebuf));
  tc_st_name(tc, got, gbuf, sizeof(gbuf));
  if (where && where[0]) {
    tc_error(tc, line,
             "type error: value does not match type '%s' (got '%s', %s)",
             ebuf, gbuf, where);
  }
  tc_error(tc, line,
           "type error: value does not match type '%s' (got '%s')", ebuf,
           gbuf);
}

static void tc_bind_pattern(TC *tc, Pattern *pat, ST *src,
                            bool annotated, int line) {
  if (!pat) {
    return;
  }
  if (!src) {
    src = tc->t_unknown;
  }
  switch (pat->kind) {
    case PAT_IDENT: {
      ST *bind = src;
      if (pat->def) {
        ST *dt = tc_expr(tc, pat->def);
        if (src->kind == ST_NIL || src->kind == ST_UNKNOWN) {
          bind = dt;
        } else if (src->kind == ST_ANY) {
          bind = tc->t_any;
        } else {
          bind = tc_join(tc, src, dt);
        }
      }
      tc_add_local(tc, pat->as.ident, bind, annotated && !pat->def, line);
      return;
    }
    case PAT_ARRAY: {
      ST *elem = tc->t_unknown;
      ST *rest = tc->t_any;
      if (src->kind == ST_ARRAY) {
        elem = src->elem;
        rest = tc_array_type(tc, src->elem);
      } else if (src->kind == ST_TYPED_ARRAY) {
        elem = tc_num_type(tc, src->num);
        rest = src;
      } else if (src->kind == ST_STRING) {
        elem = tc->t_string;
        rest = tc->t_string;
      } else if (src->kind == ST_ANY) {
        elem = tc->t_any;
        rest = tc->t_any;
      } else if (src->kind == ST_UNKNOWN) {
        elem = tc->t_unknown;
        rest = tc->t_unknown;
      } else if (src->kind == ST_MAP) {
        elem = tc->t_any;
        rest = tc->t_array_any;
      } else {
        tc_report(tc, pat->line,
                  "seq_get_opt expects an array or string");
        elem = tc->t_any;
        rest = tc->t_any;
      }
      for (uint32_t i = 0; i < pat->as.arr.count; i++) {
        Pattern *it = pat->as.arr.items[i];
        tc_bind_pattern(tc, it, it->rest ? rest : elem, annotated, line);
      }
      return;
    }
    case PAT_OBJECT: {
      if (src->kind != ST_OBJECT && src->kind != ST_CLASS &&
          src->kind != ST_FFI_STRUCT && src->kind != ST_MAP &&
          src->kind != ST_UNKNOWN && src->kind != ST_ANY) {
        tc_report(tc, pat->line, "object destructuring expects an object");
        src = tc->t_unknown;
      }
      for (uint32_t i = 0; i < pat->as.obj.count; i++) {
        Name key = pat->as.obj.keys[i];
        ST *ft = tc->t_unknown;
        if (src->kind == ST_CLASS && src->klass) {
          for (uint32_t k = 0; k < src->klass->decl->nfields; k++) {
            if (name_eq(src->klass->decl->fields[k].name.s,
                        src->klass->decl->fields[k].name.len,
                        key.s, key.len)) {
              ft = src->klass->field_types[k];
              break;
            }
          }
        } else if (src->kind == ST_FFI_STRUCT && src->ffi) {
          for (uint32_t k = 0; k < src->ffi->nfields; k++) {
            if (name_eq(src->ffi->decl->field_names[k].s,
                        src->ffi->decl->field_names[k].len, key.s,
                        key.len)) {
              ft = src->ffi->field_types[k];
              break;
            }
          }
        } else if (src->kind == ST_OBJECT && src->shape) {
          for (uint32_t k = 0; k < src->shape->nfields; k++) {
            if (name_eq(src->shape->fields[k].name.s,
                        src->shape->fields[k].name.len, key.s, key.len)) {
              ft = src->shape->fields[k].type;
              if (ft && (ft->kind == ST_NIL || ft->kind == ST_UNKNOWN)) {
                ft = tc->t_any;
              }
              break;
            }
          }
        } else if (src->kind == ST_ANY) {
          ft = tc->t_any;
        }
        tc_bind_pattern(tc, pat->as.obj.vals[i], ft, annotated, line);
      }
      if (pat->as.obj.rest) {
        tc_bind_pattern(tc, pat->as.obj.rest, tc->t_object, annotated, line);
      }
      return;
    }
  }
}

static ST *tc_ident_type(TC *tc, Name name, int line) {
  TCVar *loc = tc_find_local(tc, name);
  if (loc) {
    return loc->type ? loc->type : tc->t_unknown;
  }
  TCModule *mod = tc_find_module_name(tc, name);
  if (mod) {
    return mod->type;
  }
  TCFunc *gf = tc_find_global_func(tc, name);
  if (gf) {
    return tc_func_type(tc, gf);
  }
  uint32_t bid = 0;
  if (builtin_info(NULL, name, &bid)) {
    return tc->t_function_any;
  }
  if (tc->cur_module) {
    TCVar *mv = tc_find_visible_module_var(tc, name);
    if (mv) {
      return mv->type ? mv->type : tc->t_unknown;
    }
    TCFunc *mf = tc_find_visible_module_func(tc, name);
    if (mf) {
      return tc_func_type(tc, mf);
    }
    TCClass *mc = tc_find_visible_module_class(tc, name);
    if (mc) {
      return tc_func_type(tc, mc->ctor);
    }
    TCModule *sm = tc_find_visible_module(tc, name);
    if (sm) {
      return sm->type;
    }
  }
  tc_report(tc, line, "undefined variable '%.*s'", (int)name.len, name.s);
  return tc->t_any;
}

static ST *tc_prop_read(TC *tc, ST *base, Name prop, int line) {
  if (!base) {
    return tc->t_unknown;
  }
  if (base->kind == ST_ANY) {
    return tc->t_any;
  }
  if (base->kind == ST_UNKNOWN) {
    return tc->t_unknown;
  }
  if (base->kind == ST_MOD) {
    ST *m = tc_module_member_value(tc, base->mod, prop);
    return m ? m : tc->t_any;
  }
  if (base->kind == ST_CLASS && base->klass) {
    TCClass *c = base->klass;
    for (uint32_t i = 0; i < c->decl->nfields; i++) {
      if (name_eq(c->decl->fields[i].name.s, c->decl->fields[i].name.len,
                  prop.s, prop.len)) {
        return c->field_types[i] ? c->field_types[i] : tc->t_unknown;
      }
    }
    for (uint32_t i = 0; i < c->nmethods; i++) {
      TCFunc *mf = c->methods[i];
      if (name_eq(mf->name.s, mf->name.len, prop.s, prop.len)) {
        return tc_func_type(tc, mf);
      }
    }
    tc_report(tc, line, "object has no property '%.*s'", (int)prop.len,
              prop.s);
    return tc->t_any;
  }
  if (base->kind == ST_FFI_STRUCT && base->ffi) {
    TCFfiStruct *fs = base->ffi;
    for (uint32_t i = 0; i < fs->nfields; i++) {
      if (name_eq(fs->decl->field_names[i].s, fs->decl->field_names[i].len,
                  prop.s, prop.len)) {
        return fs->field_types[i] ? fs->field_types[i] : tc->t_unknown;
      }
    }
    tc_report(tc, line, "C struct has no property '%.*s'", (int)prop.len,
              prop.s);
    return tc->t_any;
  }
  if (base->kind == ST_OBJECT) {
    if (base->shape) {
      for (uint32_t i = 0; i < base->shape->nfields; i++) {
        if (name_eq(base->shape->fields[i].name.s,
                    base->shape->fields[i].name.len, prop.s, prop.len)) {
          ST *ft = base->shape->fields[i].type;
          if (!ft || ft->kind == ST_NIL || ft->kind == ST_UNKNOWN) {
            return tc->t_any;
          }
          return ft;
        }
      }
    }
    return tc->t_any;
  }
  if (base->kind == ST_MAP || base->kind == ST_OPTIONAL ||
      base->kind == ST_COROUTINE || base->kind == ST_TASK ||
      base->kind == ST_ARRAY || base->kind == ST_TYPED_ARRAY) {
    return tc->t_any;
  }
  if (base->kind == ST_FUNCTION) {
    return tc->t_any;
  }
  tc_report(tc, line, "type error: expected object");
  return tc->t_any;
}

static void tc_prop_write(TC *tc, ST *base, Name prop, ST *val, int line) {
  if (!base || base->kind == ST_ANY || base->kind == ST_UNKNOWN) {
    return;
  }
  if (base->kind == ST_CLASS && base->klass) {
    TCClass *c = base->klass;
    for (uint32_t i = 0; i < c->decl->nfields; i++) {
      if (name_eq(c->decl->fields[i].name.s, c->decl->fields[i].name.len,
                  prop.s, prop.len)) {
        ST *expected = c->field_types[i];
        if (!tc_assignable(tc, val, expected)) {
          tc_type_mismatch_st(tc, val, expected, line, "class field");
        }
        return;
      }
    }
    tc_report(tc, line, "object has no property '%.*s'", (int)prop.len,
              prop.s);
    return;
  }
  if (base->kind == ST_FFI_STRUCT && base->ffi) {
    TCFfiStruct *fs = base->ffi;
    for (uint32_t i = 0; i < fs->nfields; i++) {
      if (name_eq(fs->decl->field_names[i].s, fs->decl->field_names[i].len,
                  prop.s, prop.len)) {
        ST *expected = fs->field_types[i];
        if (!tc_ffi_assignable(tc, val, expected)) {
          tc_type_mismatch_st(tc, val, expected, line, "C struct field");
        }
        return;
      }
    }
    tc_report(tc, line, "C struct has no property '%.*s'", (int)prop.len,
              prop.s);
    return;
  }
  if (base->kind == ST_OBJECT) {
    if (base->shape) {
      for (uint32_t i = 0; i < base->shape->nfields; i++) {
        if (name_eq(base->shape->fields[i].name.s,
                    base->shape->fields[i].name.len, prop.s, prop.len)) {
          ST *expected = base->shape->fields[i].type;
          if (val && val->kind == ST_NIL) {
            return;
          }
          if (expected && expected->kind != ST_ANY &&
              expected->kind != ST_UNKNOWN && expected->kind != ST_NIL &&
              !tc_assignable(tc, val, expected)) {
            tc_type_mismatch_st(tc, val, expected, line, "object field");
          }
          return;
        }
      }
      tc_mark_shape_open(base);
    }
    return;
  }
  if (base->kind == ST_MAP || base->kind == ST_MOD ||
      base->kind == ST_ARRAY || base->kind == ST_TYPED_ARRAY) {
    return;
  }
}

static void tc_check_index_value(TC *tc, ST *base, ST *idx, int line) {
  if (!base || tc_is_unknownish(idx)) {
    return;
  }
  if (base->kind == ST_ARRAY || base->kind == ST_TYPED_ARRAY ||
      base->kind == ST_STRING || base->kind == ST_RAW_PTR ||
      base->kind == ST_RAW_SLICE) {
    if (!tc_is_integer(idx)) {
      tc_report(tc, line, "array index must be an integer");
    }
  }
}

static ST *tc_index_read(TC *tc, ST *base, ST *idx, int line) {
  if (!base) {
    return tc->t_unknown;
  }
  if (base->kind == ST_ANY) {
    return tc->t_any;
  }
  if (base->kind == ST_UNKNOWN) {
    return tc->t_unknown;
  }
  tc_check_index_value(tc, base, idx, line);
  if (base->kind == ST_ARRAY) {
    if (!base->elem || base->elem->kind == ST_NIL) {
      return tc->t_any;
    }
    return base->elem;
  }
  if (base->kind == ST_TYPED_ARRAY) {
    return tc_num_type(tc, base->num);
  }
  if (base->kind == ST_RAW_PTR || base->kind == ST_RAW_SLICE) {
    if (base->elem && base->elem->kind == ST_NUM) {
      return base->elem;
    }
    return tc->t_any;
  }
  if (base->kind == ST_STRING) {
    return tc->t_string;
  }
  if (base->kind == ST_OBJECT || base->kind == ST_MAP ||
      base->kind == ST_CLASS || base->kind == ST_FFI_STRUCT) {
    return tc->t_any;
  }
  if (base->kind == ST_OPTIONAL || base->kind == ST_COROUTINE ||
      base->kind == ST_TASK || base->kind == ST_FUNCTION) {
    return tc->t_any;
  }
  tc_report(tc, line, "type error: expected array");
  return tc->t_any;
}

static void tc_index_write(TC *tc, ST *base, ST *idx, ST *val, int line) {
  if (!base || base->kind == ST_ANY || base->kind == ST_UNKNOWN) {
    return;
  }
  tc_check_index_value(tc, base, idx, line);
  if (base->kind == ST_TYPED_ARRAY) {
    if (!tc_is_unknownish(val) && !tc_is_numeric(val)) {
      tc_report(tc, line, "typed array assignment expects a number");
    }
    return;
  }
  if (base->kind == ST_RAW_PTR || base->kind == ST_RAW_SLICE) {
    if (!tc_is_unknownish(val) && !tc_is_numeric(val)) {
      tc_report(tc, line, "raw memory assignment expects a number");
    }
    return;
  }
  if (base->kind == ST_ARRAY) {
    ST *elem = base->elem ? base->elem : tc->t_any;
    if (val && val->kind == ST_NIL) {
      return;
    }
    if (elem->kind == ST_ANY || elem->kind == ST_UNKNOWN ||
        elem->kind == ST_NIL) {
      return;
    }
    if (!tc_assignable(tc, val, elem)) {
      tc_type_mismatch_st(tc, val, elem, line, "array element");
    }
    return;
  }
  if (base->kind == ST_OBJECT) {
    tc_mark_shape_open(base);
    return;
  }
  if (base->kind == ST_STRING) {
    tc_report(tc, line, "cannot assign to a string index");
  }
}

static ST *tc_check_assign_var(TC *tc, TCVar *var, ST *val, int line) {
  if (!var) {
    return tc->t_any;
  }
  if (var->explicit_type) {
    ST *expected = var->ann_type ? var->ann_type : var->type;
    if (!tc_assignable(tc, val, expected)) {
      char ebuf[192];
      char gbuf[128];
      tc_st_name(tc, expected, ebuf, sizeof(ebuf));
      tc_st_name(tc, val, gbuf, sizeof(gbuf));
      tc_report(tc, line,
                "type error: cannot assign value of type '%s' to '%.*s' "
                "of type '%s'",
                gbuf, (int)var->name.len, var->name.s, ebuf);
    }
    return val;
  }
  if (!var->type) {
    var->type = tc->t_unknown;
  }
  if (tc_is_unknownish(val)) {
    if (var->type->kind == ST_NIL) {
      var->type = val->kind == ST_ANY ? tc->t_any : tc->t_unknown;
    }
    return val;
  }
  if (val && val->kind == ST_NIL) {
    /* Dropping a reference with `x = nil;` is a common runtime pattern. */
    return val;
  }
  if (var->type->kind == ST_NIL) {
    var->type = val;
    return val;
  }
  if (tc_is_unknownish(var->type)) {
    if (var->type->kind == ST_UNKNOWN) {
      var->type = val;
    }
    return val;
  }
  if (tc_assignable(tc, val, var->type)) {
    if (var->type->kind == ST_ARRAY && val->kind == ST_ARRAY &&
        var->type->elem && var->type->elem->kind != ST_UNKNOWN) {
      if (val->elem && val->elem->kind == ST_ANY) {
        var->type = tc_array_type(tc, tc->t_any);
      }
    }
    return val;
  }
  if (tc_is_numeric(var->type) && tc_is_numeric(val)) {
    var->type = tc_join(tc, var->type, val);
    return val;
  }
  if (var->type->kind == ST_OBJECT && val->kind == ST_OBJECT) {
    var->type = tc_join(tc, var->type, val);
    return val;
  }
  char ebuf[192];
  char gbuf[128];
  tc_st_name(tc, var->type, ebuf, sizeof(ebuf));
  tc_st_name(tc, val, gbuf, sizeof(gbuf));
  tc_report(tc, line,
            "type error: cannot assign value of type '%s' to '%.*s' "
            "of type '%s'",
            gbuf, (int)var->name.len, var->name.s, ebuf);
  return val;
}

static ST **tc_infer_args(TC *tc, Expr **args, uint32_t argc,
                          bool *has_spread, ST **small,
                          uint32_t small_cap) {
  *has_spread = false;
  if (!args || argc == 0) {
    return NULL;
  }
  ST **out;
  if (argc <= small_cap) {
    out = small;
  } else {
    out = tc_zalloc(tc, (size_t)argc * sizeof(ST *));
  }
  for (uint32_t i = 0; i < argc; i++) {
    if (args[i] && args[i]->kind == EX_SPREAD) {
      *has_spread = true;
    }
    out[i] = tc_expr(tc, args[i]);
  }
  return out;
}

static void tc_check_call_arity(TC *tc, TCFunc *fn, Name name,
                                uint32_t argc, bool spread, int line) {
  if (!tc->report || spread || !fn) {
    return;
  }
  if (fn->variadic) {
    if (argc < fn->min_arity) {
      tc_error(tc, line,
               "function '%.*s' expects %u..255 arguments, got %u",
               (int)name.len, name.s, fn->min_arity, argc);
    }
    return;
  }
  if (fn->min_arity == fn->nparams) {
    if (argc != fn->nparams) {
      tc_error(tc, line,
               "function '%.*s' expects %u argument%s, got %u",
               (int)name.len, name.s, fn->nparams,
               fn->nparams == 1u ? "" : "s", argc);
    }
  } else if (argc < fn->min_arity || argc > fn->nparams) {
    tc_error(tc, line,
             "function '%.*s' expects %u..%u arguments, got %u",
             (int)name.len, name.s, fn->min_arity, fn->nparams, argc);
  }
}

static void tc_call_arg_error(TC *tc, TCFunc *fn, uint32_t pidx,
                              ST *arg, ST *expected, int line) {
  if (!tc->report) {
    return;
  }
  char ebuf[256];
  if (fn->param_nodes && pidx < fn->nparams && fn->param_nodes[pidx]) {
    tc_type_string(tc, fn->param_nodes[pidx], fn->mod, ebuf, sizeof(ebuf), 0);
  } else {
    tc_st_name(tc, expected, ebuf, sizeof(ebuf));
  }
  char gbuf[128];
  tc_st_name(tc, arg, gbuf, sizeof(gbuf));
  tc_error(tc, line,
           "type error: value does not match type '%s' (got '%s', "
           "argument %u of '%.*s')",
           ebuf, gbuf, pidx + 1u, (int)fn->name.len, fn->name.s);
}

static void tc_check_call_args(TC *tc, TCFunc *fn, ST **at, uint32_t argc,
                               bool spread, int line) {
  if (!fn || spread) {
    return;
  }
  if (fn->is_extern || fn->is_ffi_ctor) {
    if (!tc->report) {
      return;
    }
    uint32_t n = argc < fn->nparams ? argc : fn->nparams;
    for (uint32_t j = 0; j < n; j++) {
      if (!tc_ffi_assignable(tc, at[j], fn->param_types[j])) {
        tc_call_arg_error(tc, fn, j, at[j], fn->param_types[j], line);
      }
    }
    return;
  }
  for (uint32_t j = 0; j < argc; j++) {
    uint32_t pidx = j;
    bool rest = false;
    if (fn->variadic) {
      if (j < fn->fixed_count) {
        pidx = j;
      } else {
        if (fn->nparams == 0) {
          continue;
        }
        pidx = fn->nparams - 1u;
        rest = true;
      }
    } else if (j >= fn->nparams) {
      break;
    }
    ST *arg = at[j];
    ST *expected = fn->param_types[pidx];
    if (rest) {
      ST *elem = tc->t_any;
      if (expected && expected->kind == ST_ARRAY) {
        elem = expected->elem ? expected->elem : tc->t_any;
      } else if (expected && expected->kind != ST_UNKNOWN &&
                 expected->kind != ST_ANY) {
        elem = expected;
      }
      if (!fn->param_explicit[pidx]) {
        if (!tc->report && !tc_is_unknownish(arg)) {
          fn->rest_acc = tc_join(tc, fn->rest_acc, arg);
        }
        if (tc->report && expected &&
            expected->kind == ST_ARRAY && !tc_assignable(tc, arg, elem)) {
          tc_call_arg_error(tc, fn, pidx, arg, elem, line);
        }
      } else if (expected && expected->kind == ST_ARRAY) {
        if (!tc_assignable(tc, arg, elem)) {
          tc_call_arg_error(tc, fn, pidx, arg, elem, line);
        }
      } else if (!tc_assignable(tc, arg, expected)) {
        tc_call_arg_error(tc, fn, pidx, arg, expected, line);
      }
      continue;
    }
    if (!fn->param_explicit[pidx]) {
      if (!tc->report && !tc_is_unknownish(arg)) {
        fn->param_acc[pidx] =
            tc_join(tc, fn->param_acc[pidx] ? fn->param_acc[pidx]
                                            : tc->t_unknown,
                    arg);
        if (fn->param_acc[pidx]->kind == ST_UNKNOWN) {
          fn->param_acc[pidx] = NULL;
        }
      }
      if (tc->report && expected && expected->kind != ST_UNKNOWN &&
          !tc_assignable(tc, arg, expected)) {
        tc_call_arg_error(tc, fn, pidx, arg, expected, line);
      }
    } else if (expected && !tc_assignable(tc, arg, expected)) {
      tc_call_arg_error(tc, fn, pidx, arg, expected, line);
    }
  }
}

static ST *tc_call_result_type(TC *tc, TCFunc *fn) {
  ST *ret = fn && fn->ret_type ? fn->ret_type : tc->t_unknown;
  if (!fn || fn->is_ctor || fn->is_ffi_ctor || fn->is_extern) {
    return ret;
  }
  if (fn->is_pthread || fn->is_async) {
    return tc_wrap_type(tc, ST_TASK, ret);
  }
  if (fn->is_coroutine || fn->is_thread) {
    return tc_wrap_type(tc, ST_COROUTINE, ret);
  }
  return ret;
}

static ST *tc_call_func_args(TC *tc, TCFunc *fn, ST **at, uint32_t argc,
                             bool spread, int line) {
  if (fn->name.s && fn->name.len) {
    tc_check_call_arity(tc, fn, fn->name, argc, spread, line);
  }
  tc_check_call_args(tc, fn, at, argc, spread, line);
  return tc_call_result_type(tc, fn);
}

static TCFunc *tc_get_lambda(TC *tc, Expr *e) {
  for (TCLambdaEntry *it = tc->lambdas; it; it = it->next) {
    if (it->expr == e) {
      return it->fn;
    }
  }
  TCFunc *f = tc_new_func_ast(tc, e->as.lambda, tc->cur_module, NULL, false);
  f->is_lambda = true;
  tc_init_func_sig(tc, f);
  TCLambdaEntry *ent = tc_zalloc(tc, sizeof(*ent));
  ent->expr = e;
  ent->fn = f;
  ent->next = tc->lambdas;
  tc->lambdas = ent;
  return f;
}

static ST *tc_float_result_one(TC *tc, ST *arg) {
  if (!arg) return tc->t_unknown;
  if (arg->kind == ST_ANY) return tc->t_any;
  if (arg->kind == ST_UNKNOWN) return tc->t_unknown;
  if (arg->kind == ST_FLOAT) return tc->t_float;
  if (arg->kind == ST_NUMBER) return tc->t_float;
  if (arg->kind == ST_NUM && arg->num == NUM_F32) return arg;
  if (arg->kind == ST_NUM && arg->num == NUM_F64) return arg;
  return tc_num_type(tc, NUM_F64);
}

static ST *tc_float_result_n(TC *tc, ST **at, uint32_t argc) {
  bool seen = false;
  bool any_f64 = false;
  bool any_f32 = false;
  for (uint32_t i = 0; i < argc; i++) {
    ST *t = at[i];
    if (!t) continue;
    if (t->kind == ST_ANY) return tc->t_any;
    if (t->kind == ST_UNKNOWN) return tc->t_unknown;
    if (t->kind == ST_NUMBER) return tc->t_float;
    if (t->kind == ST_FLOAT) {
      seen = true;
      continue;
    }
    if (t->kind == ST_NUM && t->num == NUM_F64) any_f64 = true;
    if (t->kind == ST_NUM && t->num == NUM_F32) any_f32 = true;
    seen = true;
  }
  if (!seen) return tc_num_type(tc, NUM_F64);
  if (any_f64) return tc_num_type(tc, NUM_F64);
  if (any_f32) return tc_num_type(tc, NUM_F32);
  return tc_num_type(tc, NUM_F64);
}

static bool tc_check_numeric_arg(TC *tc, ST *arg, Name callee,
                                 bool integer_only, int line) {
  if (!arg || tc_is_unknownish(arg)) {
    return true;
  }
  if (!tc_is_numeric(arg)) {
    if (integer_only) {
      tc_report(tc, line, "%.*s() expects integer arguments",
                (int)callee.len, callee.s);
    } else {
      tc_report(tc, line, "%.*s() expects a number", (int)callee.len,
                callee.s);
    }
    return false;
  }
  if (integer_only && tc_is_float_type(arg)) {
    tc_report(tc, line, "%.*s() expects integer arguments", (int)callee.len,
              callee.s);
    return false;
  }
  return true;
}

static ST *tc_seq_elem_type(TC *tc, ST *seq) {
  if (!seq) return tc->t_unknown;
  if (seq->kind == ST_ARRAY) return seq->elem ? seq->elem : tc->t_unknown;
  if (seq->kind == ST_TYPED_ARRAY) return tc_num_type(tc, seq->num);
  if (seq->kind == ST_RAW_SLICE || seq->kind == ST_RAW_PTR) {
    return seq->elem ? seq->elem : tc->t_any;
  }
  if (seq->kind == ST_STRING) return tc->t_string;
  return tc->t_any;
}

static ST *tc_builtin_call(TC *tc, uint32_t bid, Name callee, ST **at,
                           uint32_t argc, bool spread, int line) {
  if (spread) {
    switch (bid) {
      case BI_PATH_JOIN:
      case BI_STR_REPLACE:
      case BI_STR_ARG:
        return tc->t_string;
      case BI_MAP_NEW:
        return tc->t_map;
      default:
        return tc->t_any;
    }
  }
  ST *a0 = argc > 0 ? at[0] : NULL;
  ST *a1 = argc > 1 ? at[1] : NULL;
  ST *a2 = argc > 2 ? at[2] : NULL;

  TjNumKind target_kind = NUM_NONE;
  if (numeric_builtin_kind(bid, &target_kind)) {
    if (argc > 0 && !tc_check_numeric_arg(tc, a0, callee, false, line)) {
      return tc_num_type(tc, target_kind);
    }
    return tc_num_type(tc, target_kind);
  }

  switch (bid) {
    case BI_PRINT:
    case BI_ASSERT:
    case BI_SLEEP_MS:
    case BI_SLEEP_ASYNC:
      return tc->t_nil;
    case BI_RUN_EVENT_LOOP:
    case BI_ASYNC_PENDING:
      return tc_num_type(tc, NUM_INT29);
    case BI_TASK_DONE:
    case BI_TASK_CANCEL: {
      if (a0 && !tc_is_unknownish(a0) && a0->kind != ST_TASK &&
          a0->kind != ST_COROUTINE && a0->kind != ST_ANY) {
        tc_report(tc, line, "%.*s() expects a task handle",
                  (int)callee.len, callee.s);
      }
      return tc->t_bool;
    }
    case BI_AWAIT_ALL: {
      ST *elem = tc->t_any;
      if (a0 && a0->kind == ST_ARRAY && a0->elem &&
          (a0->elem->kind == ST_TASK ||
           a0->elem->kind == ST_COROUTINE)) {
        elem = a0->elem->elem ? a0->elem->elem : tc->t_unknown;
      }
      return tc_array_type(tc, elem);
    }
    case BI_AWAIT_ANY: {
      if (a0 && a0->kind == ST_ARRAY && a0->elem &&
          (a0->elem->kind == ST_TASK ||
           a0->elem->kind == ST_COROUTINE)) {
        return a0->elem->elem ? a0->elem->elem : tc->t_unknown;
      }
      return tc->t_any;
    }
    case BI_AWAIT_TIMEOUT: {
      if (a0 && (a0->kind == ST_TASK || a0->kind == ST_COROUTINE)) {
        return a0->elem ? a0->elem : tc->t_unknown;
      }
      return a0 ? a0 : tc->t_any;
    }
    case BI_RAW_PTR_OF: {
      if (!a0 || tc_is_unknownish(a0)) {
        return tc_raw_type(tc, ST_RAW_PTR, tc->t_unknown, NUM_NONE);
      }
      if (a0->kind != ST_RAW_SLICE) {
        tc_report(tc, line, "raw_ptr_of expects a raw_slice value");
        return tc->t_any;
      }
      return tc_raw_type(tc, ST_RAW_PTR, a0->elem, a0->num);
    }
    case BI_RAW_SLICE_OF: {
      if (a1 && !tc_is_unknownish(a1) && !tc_is_integer(a1)) {
        tc_report(tc, line, "raw_slice_of length must be an integer");
      }
      if (!a0 || tc_is_unknownish(a0)) {
        return tc_raw_type(tc, ST_RAW_SLICE, tc->t_unknown, NUM_NONE);
      }
      if (a0->kind != ST_RAW_PTR) {
        tc_report(tc, line, "raw_slice_of expects a raw_ptr value");
        return tc->t_any;
      }
      return tc_raw_type(tc, ST_RAW_SLICE, a0->elem, a0->num);
    }
    case BI_RAW_FREE_MEMORY: {
      if (a0 && !tc_is_unknownish(a0) && a0->kind != ST_RAW_PTR &&
          a0->kind != ST_RAW_SLICE) {
        tc_report(tc, line,
                  "raw_free_memory expects a raw_ptr or raw_slice");
      }
      return tc->t_nil;
    }
    case BI_RAW_ADDRESS: {
      if (a0 && !tc_is_unknownish(a0) && a0->kind != ST_RAW_PTR &&
          a0->kind != ST_RAW_SLICE) {
        tc_report(tc, line,
                  "raw_address expects a raw_ptr or raw_slice");
      }
      return tc_num_type(tc, NUM_U64);
    }
    case BI_RAW_PTR_FROM_ADDRESS:
      if (a0 && !tc_is_unknownish(a0) && !tc_is_integer(a0)) {
        tc_report(tc, line,
                  "raw_ptr_from_address address must be an integer");
      }
      return tc_raw_type(tc, ST_RAW_PTR, tc->t_unknown, NUM_NONE);
    case BI_RAW_SLICE_FROM_ADDRESS:
      if (a0 && !tc_is_unknownish(a0) && !tc_is_integer(a0)) {
        tc_report(tc, line,
                  "raw_slice_from_address address must be an integer");
      }
      if (a1 && !tc_is_unknownish(a1) && !tc_is_integer(a1)) {
        tc_report(tc, line,
                  "raw_slice_from_address length must be an integer");
      }
      return tc_raw_type(tc, ST_RAW_SLICE, tc->t_unknown, NUM_NONE);
    case BI_LEN: {
      if (a0 && !tc_is_unknownish(a0)) {
        bool ok = a0->kind == ST_STRING || a0->kind == ST_ARRAY ||
                  a0->kind == ST_TYPED_ARRAY || a0->kind == ST_OBJECT ||
                  a0->kind == ST_MAP || a0->kind == ST_CLASS ||
                  a0->kind == ST_FFI_STRUCT ||
                  a0->kind == ST_RAW_SLICE;
        if (!ok) {
          tc_report(tc, line,
                    "len() expects a string, array, raw_slice, object, or map");
        }
      }
      return tc_num_type(tc, NUM_INT29);
    }
    case BI_APPEND: {
      if (!a0 || tc_is_unknownish(a0)) {
        return a0 ? a0 : tc->t_unknown;
      }
      if (a0->kind == ST_RAW_PTR || a0->kind == ST_RAW_SLICE) {
        tc_report(tc, line, "append does not support raw memory");
        return a0;
      }
      if (a0->kind == ST_ARRAY) {
        ST *et = a1 ? a1 : tc->t_unknown;
        if (a0->elem && a0->elem->kind == ST_ANY) {
          return a0;
        }
        if (a0->elem && a0->elem->kind == ST_UNKNOWN) {
          return tc_array_type(tc, tc->t_unknown);
        }
        return tc_array_type(tc, tc_join(tc, a0->elem, et));
      }
      if (a0->kind == ST_TYPED_ARRAY) {
        if (a1 && !tc_is_unknownish(a1) && !tc_is_numeric(a1)) {
          tc_report(tc, line, "typed array assignment expects a number");
        }
        return a0;
      }
      if (a0->kind == ST_STRING) {
        return tc->t_string;
      }
      return tc->t_any;
    }
    case BI_TYPEOF:
    case BI_STR:
    case BI_STR_SLICE:
    case BI_MD5_HEX:
    case BI_SHA256_HEX:
    case BI_BASE64_ENCODE:
    case BI_BASE64_DECODE:
    case BI_URL_ENCODE:
    case BI_URL_DECODE:
    case BI_PATH_JOIN:
    case BI_PATH_DIRNAME:
    case BI_PATH_BASENAME:
    case BI_PATH_EXTNAME:
    case BI_PATH_NORMALIZE:
    case BI_GETCWD:
    case BI_PLATFORM:
      return tc->t_string;
    case BI_JSON_STRINGIFY:
      if (a0 && (a0->kind == ST_RAW_PTR || a0->kind == ST_RAW_SLICE)) {
        tc_report(tc, line,
                  "json_stringify does not support raw_ptr or raw_slice");
      }
      return tc->t_string;
    case BI_STR_REPLACE:
      return tc->t_string;
    case BI_STR_COUNT:
    case BI_CHAR_CODE:
    case BI_STR_FIND:
      if (bid == BI_STR_FIND || bid == BI_STR_COUNT) {
        /* Keep the runtime's exact type checks for string operations. */
      }
      return tc_num_type(tc, NUM_INT29);
    case BI_ARRAY:
      if (a1 && a1->kind == ST_NIL) {
        return tc->t_array_any;
      }
      return tc_array_type(tc, a1 ? a1 : tc->t_unknown);
    case BI_RANDOM:
      if (argc == 0) return tc_num_type(tc, NUM_F64);
      return tc_num_type(tc, NUM_INT29);
    case BI_ARG:
    case BI_STR_ARG:
    case BI_READ_FILE:
      return tc->t_any;
    case BI_JSON_PARSE:
      return tc->t_any;
    case BI_SQRT:
      tc_check_numeric_arg(tc, a0, callee, false, line);
      return tc_float_result_one(tc, a0);
    case BI_ABS:
      tc_check_numeric_arg(tc, a0, callee, false, line);
      if (!a0 || tc_is_unknownish(a0)) return a0 ? a0 : tc->t_unknown;
      return tc_is_numeric(a0) ? a0 : tc->t_number;
    case BI_FABS:
      tc_check_numeric_arg(tc, a0, callee, false, line);
      return tc_float_result_one(tc, a0);
    case BI_FLOOR:
    case BI_CEIL:
    case BI_ROUND:
    case BI_TRUNC:
    case BI_SIGN:
      tc_check_numeric_arg(tc, a0, callee, false, line);
      if (!a0 || tc_is_unknownish(a0)) return a0 ? a0 : tc->t_unknown;
      return tc_is_numeric(a0) ? a0 : tc->t_number;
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
    case BI_DEGREES:
    case BI_DEG:
    case BI_RADIANS:
    case BI_RAD:
    case BI_ERF:
    case BI_ERFC:
    case BI_GAMMA:
    case BI_LGAMMA:
    case BI_NEXTAFTER: {
      for (uint32_t i = 0; i < argc; i++) {
        tc_check_numeric_arg(tc, at[i], callee, false, line);
      }
      return tc_float_result_n(tc, at, argc);
    }
    case BI_LDEXP:
    case BI_SCALBN: {
      tc_check_numeric_arg(tc, a0, callee, false, line);
      if (a1 && !tc_is_unknownish(a1) && !tc_is_integer(a1)) {
        tc_report(tc, line, "%.*s() expects integer arguments",
                  (int)callee.len, callee.s);
      }
      return tc_float_result_one(tc, a0);
    }
    case BI_FREXP:
    case BI_MODF:
      tc_check_numeric_arg(tc, a0, callee, false, line);
      return tc_array_type(tc, tc->t_any);
    case BI_ISNAN:
    case BI_ISINF:
    case BI_ISFINITE:
    case BI_SIGNBIT:
    case BI_ISCLOSE:
      for (uint32_t i = 0; i < argc; i++) {
        tc_check_numeric_arg(tc, at[i], callee, false, line);
      }
      return tc->t_bool;
    case BI_FROUND:
      tc_check_numeric_arg(tc, a0, callee, false, line);
      return tc_num_type(tc, NUM_F32);
    case BI_CLZ32:
      tc_check_numeric_arg(tc, a0, callee, false, line);
      return tc_num_type(tc, NUM_INT29);
    case BI_IMUL:
      for (uint32_t i = 0; i < argc; i++) {
        tc_check_numeric_arg(tc, at[i], callee, false, line);
      }
      return tc->t_number;
    case BI_GCD:
    case BI_LCM:
      for (uint32_t i = 0; i < argc; i++) {
        tc_check_numeric_arg(tc, at[i], callee, true, line);
      }
      return tc->t_number;
    case BI_ISQRT:
      if (a0 && !tc_is_unknownish(a0)) {
        if (!tc_is_numeric(a0) || tc_is_float_type(a0)) {
          tc_report(tc, line, "isqrt() expects an integer");
        }
      }
      return tc->t_number;
    case BI_CLAMP: {
      for (uint32_t i = 0; i < argc; i++) {
        tc_check_numeric_arg(tc, at[i], callee, false, line);
      }
      if (!a0 || tc_is_unknownish(a0)) return a0 ? a0 : tc->t_unknown;
      return tc_is_numeric(a0) ? a0 : tc->t_number;
    }
    case BI_MIN:
    case BI_MAX: {
      ST *acc = NULL;
      for (uint32_t i = 0; i < argc; i++) {
        tc_check_numeric_arg(tc, at[i], callee, false, line);
        if (at[i]) {
          acc = tc_join(tc, acc, at[i]);
        }
      }
      if (!acc) {
        return tc_num_type(tc, NUM_F64);
      }
      return acc;
    }
    case BI_PROC_SPAWN:
    case BI_PROC_WAIT:
    case BI_PROC_TRY_WAIT:
    case BI_PROC_KILL:
    case BI_GETPID:
      return tc_num_type(tc, NUM_INT29);
    case BI_NOW_MS:
    case BI_NOW_US:
    case BI_MONOTONIC_MS:
    case BI_PTHREAD_SELF:
      return tc_num_type(tc, NUM_I64);
    case BI_SEQ_GET:
    case BI_SEQ_GET_OPT:
      return tc_seq_elem_type(tc, a0);
    case BI_SEQ_SLICE:
      if (a0 && (a0->kind == ST_RAW_PTR || a0->kind == ST_RAW_SLICE)) {
        tc_report(tc, line, "seq_slice does not support raw memory");
        return a0;
      }
      return a0 ? a0 : tc->t_any;
    case BI_ARRAY_CONCAT:
      if ((a0 && (a0->kind == ST_RAW_PTR || a0->kind == ST_RAW_SLICE)) ||
          (a1 && (a1->kind == ST_RAW_PTR || a1->kind == ST_RAW_SLICE))) {
        tc_report(tc, line, "array_concat does not support raw memory");
        return tc->t_any;
      }
      if (a0 && a1 && a0->kind == ST_STRING && a1->kind == ST_STRING) {
        return tc->t_string;
      }
      if (a0 && a1 && a0->kind == ST_ARRAY && a1->kind == ST_ARRAY) {
        return tc_array_type(tc, tc_join(tc, a0->elem, a1->elem));
      }
      return tc->t_any;
    case BI_OBJ_GET_OPT:
    case BI_OBJ_REST:
    case BI_OBJECT_MERGE:
    case BI_OBJECT_PUT:
    case BI_NESTED_SET:
    case BI_MAP_GET:
    case BI_MAP_SET:
    case BI_MAP_DELETE:
      return bid == BI_OBJ_REST || bid == BI_OBJECT_MERGE ||
                     bid == BI_OBJECT_PUT
                 ? tc->t_object
                 : tc->t_any;
    case BI_MAP_HAS:
      return tc->t_bool;
    case BI_MAP_KEYS:
    case BI_MAP_VALUES:
      return tc_array_type(tc, tc->t_any);
    case BI_MAP_NEW:
      return tc->t_map;
    case BI_TYPE_CHECK:
      return a0 ? a0 : tc->t_any;
    case BI_REGEX_NEW:
      return tc->t_regex;
    case BI_REGEX_MATCH:
    case BI_REGEX_SEARCH:
      return tc->t_bool;
    case BI_REGEX_FIND:
      return tc_optional_type(tc, tc->t_string);
    case BI_REGEX_INDEX:
      return tc_num_type(tc, NUM_INT29);
    case BI_REGEX_REPLACE:
      return tc->t_string;
    case BI_REGEX_SPLIT:
      return tc_array_type(tc, tc->t_string);
    case BI_AWAIT:
    case BI_JOIN: {
      if (!a0) return tc->t_unknown;
      if (a0->kind == ST_COROUTINE || a0->kind == ST_TASK) {
        return a0->elem ? a0->elem : tc->t_unknown;
      }
      return a0;
    }
    case BI_YIELD:
      return tc->t_any;
    case BI_SPAWN: {
      ST *elem = tc->t_unknown;
      if (a0 && a0->kind == ST_FUNCTION && a0->func) {
        elem = a0->func->ret_type ? a0->func->ret_type : tc->t_unknown;
      }
      return tc_wrap_type(tc, ST_TASK, elem);
    }
    case BI_RESUME:
    case BI_SEND:
      return tc->t_any;
    case BI_COROUTINE_DONE:
      return tc->t_bool;
    case BI_PTHREAD_SPAWN: {
      ST *elem = tc->t_unknown;
      if (a0 && a0->kind == ST_FUNCTION && a0->func) {
        elem = a0->func->ret_type ? a0->func->ret_type : tc->t_unknown;
      }
      return tc_wrap_type(tc, ST_TASK, elem);
    }
    case BI_PTHREAD_JOIN: {
      if (!a0) return tc->t_unknown;
      if (a0->kind == ST_TASK || a0->kind == ST_COROUTINE) {
        return a0->elem ? a0->elem : tc->t_unknown;
      }
      return a0;
    }
    case BI_PTHREAD_YIELD:
      return tc->t_nil;
    case BI_PATH_IS_ABS:
    case BI_PATH_EXISTS:
    case BI_RENAME_FILE:
    case BI_REMOVE_FILE:
    case BI_MAKE_DIR:
    case BI_REMOVE_DIR:
    case BI_WRITE_FILE:
    case BI_APPEND_FILE:
    case BI_ENV_SET:
    case BI_CHDIR:
      return tc->t_bool;
    case BI_ENV_GET:
      return tc_optional_type(tc, tc->t_string);
    case BI_FILE_STAT:
    case BI_PROC_RUN:
    case BI_PROC_START:
      return tc->t_object;
    case BI_ENV_ALL:
      return tc->t_object;
    case BI_LIST_DIR:
      return tc_array_type(tc, tc->t_string);
    case BI_RANDOM_BYTES:
      return tc_typed_type(tc, NUM_U8);
    default:
      break;
  }

  if (bid >= BI_INT_ARRAY && bid <= BI_FLOAT64_ARRAY) {
    TjNumKind kind = NUM_NONE;
    switch (bid) {
      case BI_INT_ARRAY: kind = NUM_INT29; break;
      case BI_I8_ARRAY:
      case BI_INT8_ARRAY: kind = NUM_I8; break;
      case BI_I16_ARRAY:
      case BI_INT16_ARRAY: kind = NUM_I16; break;
      case BI_I32_ARRAY:
      case BI_INT32_ARRAY: kind = NUM_I32; break;
      case BI_I64_ARRAY:
      case BI_INT64_ARRAY: kind = NUM_I64; break;
      case BI_U8_ARRAY:
      case BI_BYTE_ARRAY:
      case BI_UINT8_ARRAY: kind = NUM_U8; break;
      case BI_U16_ARRAY:
      case BI_UINT16_ARRAY: kind = NUM_U16; break;
      case BI_U32_ARRAY:
      case BI_UINT_ARRAY:
      case BI_UINT32_ARRAY: kind = NUM_U32; break;
      case BI_U64_ARRAY:
      case BI_UINT64_ARRAY: kind = NUM_U64; break;
      case BI_F32_ARRAY:
      case BI_FLOAT32_ARRAY: kind = NUM_F32; break;
      case BI_F64_ARRAY:
      case BI_FLOAT_ARRAY:
      case BI_DOUBLE_ARRAY:
      case BI_FLOAT64_ARRAY: kind = NUM_F64; break;
      default: break;
    }
    if (kind != NUM_NONE) {
      return tc_typed_type(tc, kind);
    }
  }

  (void)a2;
  return tc->t_any;
}

static ST *tc_call_value_type(TC *tc, ST *callee, ST **at, uint32_t argc,
                              bool spread, int line) {
  if (!callee || callee->kind == ST_UNKNOWN) {
    return tc->t_unknown;
  }
  if (callee->kind == ST_ANY) {
    return tc->t_any;
  }
  if (callee->kind == ST_FUNCTION) {
    if (callee->func) {
      return tc_call_func_args(tc, callee->func, at, argc, spread, line);
    }
    return tc->t_any;
  }
  tc_report(tc, line, "attempt to call a non-function value");
  return tc->t_any;
}

static void tc_bind_params(TC *tc, TCFunc *fn) {
  for (uint32_t i = 0; i < fn->nparams; i++) {
    bool is_rest = fn->variadic && i == fn->nparams - 1u;
    TypeNode *pnode = fn->param_nodes ? fn->param_nodes[i] : NULL;
    ST *pt = fn->param_types ? fn->param_types[i] : tc->t_unknown;
    if (!pt) {
      pt = tc->t_unknown;
    }
    if (!is_rest && fn->defaults && fn->defaults[i]) {
      ST *dt = tc_expr(tc, fn->defaults[i]);
      if (fn->param_explicit[i]) {
        if (!tc_assignable(tc, dt, pt)) {
          tc_type_mismatch_node(tc, dt, pnode, fn->mod,
                                fn->defaults[i]->line);
        }
      } else if (!tc_is_unknownish(dt)) {
        fn->param_acc[i] = tc_join(tc, fn->param_acc[i], dt);
      }
    }
    ST *bind = pt;
    if (!fn->param_explicit[i]) {
      if (is_rest) {
        ST *elem = tc->t_unknown;
        if (fn->rest_acc) {
          elem = fn->rest_acc;
        } else if (pt && pt->kind == ST_ARRAY) {
          elem = pt->elem ? pt->elem : tc->t_unknown;
        }
        bind = tc_array_type(tc, elem);
      } else if (fn->param_acc && fn->param_acc[i]) {
        bind = fn->param_acc[i];
      }
    } else if (is_rest && pt && pt->kind != ST_ARRAY && pnode) {
      bind = pt;
    }
    int pline = fn->ast ? fn->ast->line : 0;
    if (fn->patterns && fn->patterns[i]) {
      tc_bind_pattern(tc, fn->patterns[i], bind, fn->param_explicit[i],
                      pline);
    } else if (fn->param_names && fn->param_names[i].s) {
      tc_add_local(tc, fn->param_names[i], bind, fn->param_explicit[i],
                   pline);
    }
  }
}

static void tc_check_func_body(TC *tc, TCFunc *fn, bool with_this,
                               TCClass *klass);
static void tc_check_class(TC *tc, TCClass *c);
static void tc_check_module(TC *tc, TCModule *mod);

static ST *tc_expr(TC *tc, Expr *e) {
  if (!e) {
    return tc->t_nil;
  }
  int line = e->line;
  switch (e->kind) {
    case EX_INT:
      return tc_num_type(tc, e->as.inum.kind);
    case EX_FLOAT:
      return tc_num_type(tc, e->as.fnum.kind);
    case EX_BOOL:
      return tc->t_bool;
    case EX_NIL:
      return tc->t_nil;
    case EX_STR:
      return tc->t_string;
    case EX_REGEX:
      return tc->t_regex;
    case EX_IDENT:
      return tc_ident_type(tc, e->as.ident, line);
    case EX_UNARY: {
      if (e->as.unary.op == UOP_NOT) {
        (void)tc_expr(tc, e->as.unary.e);
        return tc->t_bool;
      }
      ST *c = tc_expr(tc, e->as.unary.e);
      if (!c) return tc->t_unknown;
      if (c->kind == ST_ANY) return tc->t_any;
      if (c->kind == ST_UNKNOWN) return tc->t_unknown;
      if (c->kind == ST_NUMBER) return tc->t_number;
      if (c->kind == ST_FLOAT) return tc->t_float;
      if (c->kind == ST_NUM) {
        if (tc_num_is_float_kind(c->num)) {
          return c;
        }
        switch (c->num) {
          case NUM_U8: return tc_num_type(tc, NUM_I16);
          case NUM_U16: return tc_num_type(tc, NUM_INT29);
          case NUM_U32: return tc_num_type(tc, NUM_I64);
          case NUM_U64:
            tc_report(tc, line,
                      "cannot negate u64 without an explicit conversion");
            return tc->t_any;
          default:
            return c;
        }
      }
      tc_report(tc, line, "unary '-' expects a number");
      return tc->t_any;
    }
    case EX_BINARY: {
      BOp op = e->as.binary.op;
      ST *l = tc_expr(tc, e->as.binary.l);
      ST *r = tc_expr(tc, e->as.binary.r);
      if (op == BOP_AND || op == BOP_OR || op == BOP_EQ || op == BOP_NE) {
        return tc->t_bool;
      }
      if (op == BOP_LT || op == BOP_LE || op == BOP_GT || op == BOP_GE) {
        if (tc_is_unknownish(l) || tc_is_unknownish(r)) {
          return tc->t_bool;
        }
        if (tc_is_numeric(l) && tc_is_numeric(r)) {
          return tc->t_bool;
        }
        tc_report(tc, line, "operator expects two numbers");
        return tc->t_bool;
      }
      if ((l && l->kind == ST_ANY) || (r && r->kind == ST_ANY)) {
        return tc->t_any;
      }
      if ((l && l->kind == ST_UNKNOWN) || (r && r->kind == ST_UNKNOWN)) {
        return tc->t_unknown;
      }
      if (op == BOP_ADD && l && r && l->kind == ST_STRING &&
          r->kind == ST_STRING) {
        return tc->t_string;
      }
      if ((l && (l->kind == ST_RAW_PTR || l->kind == ST_RAW_SLICE)) ||
          (r && (r->kind == ST_RAW_PTR || r->kind == ST_RAW_SLICE))) {
        if (op == BOP_ADD && l && r) {
          if (l->kind == ST_RAW_PTR && tc_is_integer(r)) {
            return l;
          }
          if (r->kind == ST_RAW_PTR && tc_is_integer(l)) {
            return r;
          }
        }
        if (op == BOP_SUB && l && r && l->kind == ST_RAW_PTR &&
            tc_is_integer(r)) {
          return l;
        }
        tc_report(tc, line,
                  "raw memory supports only raw_ptr +/- integer");
        return tc->t_any;
      }
      if (tc_is_numeric(l) && tc_is_numeric(r)) {
        return tc_promote_numeric(tc, l, r, line);
      }
      if (op == BOP_ADD) {
        tc_report(tc, line,
                  "operator '+' expects two numbers or two strings");
      } else {
        tc_report(tc, line, "operator expects two numbers");
      }
      return tc->t_any;
    }
    case EX_CALL: {
      Name callee = e->as.call.callee;
      TypeNode *type_arg = expr_call_type_arg(e);
      TCVar *loc = tc_find_local(tc, callee);
      if (loc) {
        ST *small[16];
        bool spread = false;
        ST **at = tc_infer_args(tc, e->as.call.args, e->aux,
                                &spread, small, 16u);
        return tc_call_value_type(tc, loc->type, at, e->aux,
                                  spread, line);
      }
      TCFunc *gf = tc_find_global_func(tc, callee);
      if (gf) {
        ST *small[16];
        bool spread = false;
        ST **at = tc_infer_args(tc, e->as.call.args, e->aux,
                                &spread, small, 16u);
        return tc_call_func_args(tc, gf, at, e->aux, spread, line);
      }
      uint32_t bid = 0;
      if (builtin_info(NULL, callee, &bid)) {
        ST *small[16];
        bool spread = false;
        ST **at = tc_infer_args(tc, e->as.call.args, e->aux,
                                &spread, small, 16u);
        if (bid == BI_RAW_ALLOC || bid == BI_RAW_NULL ||
            bid == BI_RAW_PTR_FROM_ADDRESS ||
            bid == BI_RAW_SLICE_FROM_ADDRESS) {
          if (spread) {
            tc_report(tc, line,
                      "%.*s does not support spread arguments",
                      (int)callee.len, callee.s);
          }
          if (!type_arg) {
            tc_report(tc, line, "%.*s requires a type argument",
                      (int)callee.len, callee.s);
          }
          ST *elem =
              tc_resolve_type(tc, type_arg, tc->cur_module);
          TjNumKind ek = tc_raw_elem_kind(elem);
          if (ek == NUM_NONE) {
            tc_report(tc, line,
                      "%.*s element type must be a concrete numeric type",
                      (int)callee.len, callee.s);
          }
          if (bid == BI_RAW_ALLOC) {
            if (e->aux != 1u) {
              tc_report(tc, line, "raw_alloc expects 1 argument");
            }
            if (at[0] && !tc_is_unknownish(at[0]) &&
                !tc_is_integer(at[0])) {
              tc_report(tc, line, "raw_alloc count must be an integer");
            }
            return tc_raw_type(tc, ST_RAW_SLICE, elem, ek);
          }
          if (bid == BI_RAW_NULL) {
            if (e->aux != 0u) {
              tc_report(tc, line, "raw_null expects 0 arguments");
            }
            return tc_raw_type(tc, ST_RAW_PTR, elem, ek);
          }
          if (bid == BI_RAW_PTR_FROM_ADDRESS) {
            if (e->aux != 1u) {
              tc_report(tc, line,
                        "raw_ptr_from_address expects 1 argument");
            }
            if (at[0] && !tc_is_unknownish(at[0]) &&
                !tc_is_integer(at[0])) {
              tc_report(tc, line,
                        "raw_ptr_from_address address must be an integer");
            }
            return tc_raw_type(tc, ST_RAW_PTR, elem, ek);
          }
          if (e->aux != 2u) {
            tc_report(tc, line,
                      "raw_slice_from_address expects 2 arguments");
          }
          if (at[0] && !tc_is_unknownish(at[0]) &&
              !tc_is_integer(at[0])) {
            tc_report(tc, line,
                      "raw_slice_from_address address must be an integer");
          }
          if (at[1] && !tc_is_unknownish(at[1]) &&
              !tc_is_integer(at[1])) {
            tc_report(tc, line,
                      "raw_slice_from_address length must be an integer");
          }
          return tc_raw_type(tc, ST_RAW_SLICE, elem, ek);
        }
        return tc_builtin_call(tc, bid, callee, at, e->aux, spread,
                               line);
      }
      if (tc->cur_module) {
        ST *small[16];
        bool spread = false;
        ST **at = NULL;
        TCVar *mv = tc_find_visible_module_var(tc, callee);
        if (mv) {
          at = tc_infer_args(tc, e->as.call.args, e->aux,
                             &spread, small, 16u);
          return tc_call_value_type(tc, mv->type, at, e->aux,
                                    spread, line);
        }
        TCFunc *mf = tc_find_visible_module_func(tc, callee);
        if (mf) {
          at = tc_infer_args(tc, e->as.call.args, e->aux,
                             &spread, small, 16u);
          return tc_call_func_args(tc, mf, at, e->aux, spread,
                                   line);
        }
        TCClass *mc = tc_find_visible_module_class(tc, callee);
        if (mc) {
          at = tc_infer_args(tc, e->as.call.args, e->aux,
                             &spread, small, 16u);
          return tc_call_func_args(tc, mc->ctor, at, e->aux,
                                   spread, line);
        }
      }
      tc_report(tc, line, "undefined function '%.*s'", (int)callee.len,
                callee.s);
      return tc->t_any;
    }
    case EX_CALLV: {
      ST *callee = tc_expr(tc, e->as.callv.callee);
      ST *small[16];
      bool spread = false;
      ST **at = tc_infer_args(tc, e->as.callv.args, e->as.callv.argc,
                              &spread, small, 16u);
      return tc_call_value_type(tc, callee, at, e->as.callv.argc, spread,
                                line);
    }
    case EX_INDEX: {
      ST *base = tc_expr(tc, e->as.index.base);
      ST *idx = tc_expr(tc, e->as.index.index);
      return tc_index_read(tc, base, idx, line);
    }
    case EX_PROP: {
      ST *base = tc_expr(tc, e->as.prop.base);
      return tc_prop_read(tc, base, e->as.prop.prop, line);
    }
    case EX_ARRAY: {
      ST *acc = NULL;
      for (uint32_t i = 0; i < e->as.array.count; i++) {
        Expr *it = e->as.array.items[i];
        ST *t;
        if (it && it->kind == EX_SPREAD) {
          ST *sp = tc_expr(tc, it->as.spread);
          t = tc_seq_elem_type(tc, sp);
        } else {
          t = tc_expr(tc, it);
        }
        acc = tc_join(tc, acc, t);
      }
      if (acc && acc->kind == ST_NIL) {
        acc = tc->t_any;
      }
      return tc_array_type(tc, acc ? acc : tc->t_unknown);
    }
    case EX_OBJECT: {
      uint32_t maxf = e->aux;
      TCShape *shape = tc_new_shape(tc, 0, false);
      if (maxf) {
        shape->fields =
            tc_zalloc(tc, (size_t)maxf * sizeof(TCShapeField));
      }
      bool open = maxf == 0;
      uint32_t nf = 0;
      for (uint32_t i = 0; i < maxf; i++) {
        Expr *ke = e->as.object.key_exprs ? e->as.object.key_exprs[i] : NULL;
        if (ke) {
          (void)tc_expr(tc, ke);
          open = true;
        }
        Expr *v = e->as.object.vals[i];
        if (v && v->kind == EX_SPREAD) {
          ST *st = tc_expr(tc, v->as.spread);
          if (st && !tc_is_unknownish(st) && st->kind != ST_OBJECT &&
              st->kind != ST_MAP) {
            tc_report(tc, line,
                      "object spread expects object or map values");
          }
          open = true;
          continue;
        }
        ST *vt = tc_expr(tc, v);
        if (!ke) {
          shape->fields[nf].name = e->as.object.keys[i];
          shape->fields[nf].type = vt;
          nf++;
        }
      }
      shape->nfields = nf;
      shape->open = open;
      return tc_object_type(tc, shape);
    }
    case EX_ASSIGN: {
      Expr *t = e->as.assign.target;
      if (!t) {
        return tc->t_any;
      }
      if (t->kind == EX_IDENT) {
        TCVar *var = tc_find_local(tc, t->as.ident);
        if (!var) {
          var = tc_find_visible_module_var(tc, t->as.ident);
        }
        if (!var) {
          tc_report(tc, line, "undefined variable '%.*s'",
                    (int)t->as.ident.len, t->as.ident.s);
          return tc->t_any;
        }
        ST *val = tc_expr(tc, e->as.assign.value);
        return tc_check_assign_var(tc, var, val, line);
      }
      if (t->kind == EX_INDEX) {
        ST *base = tc_expr(tc, t->as.index.base);
        ST *idx = tc_expr(tc, t->as.index.index);
        ST *val = tc_expr(tc, e->as.assign.value);
        tc_index_write(tc, base, idx, val, line);
        return val;
      }
      if (t->kind == EX_PROP) {
        ST *base = tc_expr(tc, t->as.prop.base);
        ST *val = tc_expr(tc, e->as.assign.value);
        tc_prop_write(tc, base, t->as.prop.prop, val, line);
        return val;
      }
      tc_report(tc, line, "invalid assignment target");
      return tc->t_any;
    }
    case EX_ASM: {
      for (uint32_t i = 0; i < e->aux; i++) {
        ST *at = tc_expr(tc, e->as.asm_e.args[i]);
        if (!tc_is_unknownish(at) && !tc_is_numeric(at)) {
          Name n = {"i64", 3};
          tc_check_numeric_arg(tc, at, n, false, line);
        }
      }
      return tc_num_type(tc, NUM_I64);
    }
    case EX_LAMBDA: {
      TCFunc *fn = tc_get_lambda(tc, e);
      tc_check_func_body(tc, fn, false, NULL);
      return tc_func_type(tc, fn);
    }
    case EX_SPREAD:
      return tc_expr(tc, e->as.spread);
    case EX_AWAIT: {
      ST *v = tc_expr(tc, e->as.await_e);
      if (!v) return tc->t_unknown;
      if (v->kind == ST_COROUTINE || v->kind == ST_TASK) {
        return v->elem ? v->elem : tc->t_unknown;
      }
      return v;
    }
    case EX_YIELD:
      (void)tc_expr(tc, e->as.yield_e);
      return tc->t_any;
    case EX_SPAWN: {
      ST *inner = tc_expr(tc, e->as.spawn_e);
      if (inner && (inner->kind == ST_COROUTINE ||
                    inner->kind == ST_TASK)) {
        return inner;
      }
      return tc_wrap_type(tc, ST_TASK, inner ? inner : tc->t_unknown);
    }
  }
  return tc->t_any;
}

static void tc_stmt_scoped(TC *tc, Stmt *s) {
  tc_push_scope(tc);
  tc_stmt(tc, s);
  tc_pop_scope(tc);
}

static TCModule *tc_module_for_ast(TC *tc, struct ModuleAst *ast) {
  for (TCModule *m = tc->all_modules; m; m = m->next_all) {
    if (m->ast == ast) {
      return m;
    }
  }
  return NULL;
}

static void tc_stmt(TC *tc, Stmt *s) {
  if (!s) {
    return;
  }
  int line = s->line;
  switch (s->kind) {
    case ST_EXPR:
      (void)tc_expr(tc, s->as.expr);
      return;
    case ST_LET: {
      ST *init_t;
      if (s->as.let.init) {
        init_t = tc_expr(tc, s->as.let.init);
      } else {
        init_t = tc->t_nil;
      }
      ST *vtype;
      bool explicit_type = false;
      if (s->as.let.type) {
        vtype = tc_resolve_type(tc, s->as.let.type, tc->cur_module);
        explicit_type = true;
        if (!tc_assignable(tc, init_t, vtype)) {
          tc_type_mismatch_node(tc, init_t, s->as.let.type,
                                tc->cur_module, line);
        }
      } else if (s->as.let.init) {
        vtype = init_t;
      } else {
        vtype = tc->t_any;
      }
      tc_add_local(tc, s->as.let.name, vtype, explicit_type, line);
      return;
    }
    case ST_LET_PAT: {
      ST *init_t = tc_expr(tc, s->as.letpat.init);
      ST *src = init_t;
      bool annotated = false;
      if (s->as.letpat.type) {
        ST *ann =
            tc_resolve_type(tc, s->as.letpat.type, tc->cur_module);
        if (!tc_assignable(tc, init_t, ann)) {
          tc_type_mismatch_node(tc, init_t, s->as.letpat.type,
                                tc->cur_module, line);
        }
        src = ann;
        annotated = true;
      }
      tc_bind_pattern(tc, s->as.letpat.pat, src, annotated, line);
      return;
    }
    case ST_IF:
      (void)tc_expr(tc, s->as.ifs.cond);
      tc_stmt_scoped(tc, s->as.ifs.then_s);
      if (s->as.ifs.else_s) {
        tc_stmt_scoped(tc, s->as.ifs.else_s);
      }
      return;
    case ST_WHILE:
      (void)tc_expr(tc, s->as.whiles.cond);
      tc->loop_depth++;
      tc_stmt_scoped(tc, s->as.whiles.body);
      tc->loop_depth--;
      return;
    case ST_FOR: {
      tc_push_scope(tc);
      if (s->as.fors.init) {
        tc_stmt(tc, s->as.fors.init);
      }
      if (s->as.fors.cond) {
        (void)tc_expr(tc, s->as.fors.cond);
      }
      tc->loop_depth++;
      tc_stmt_scoped(tc, s->as.fors.body);
      if (s->as.fors.update) {
        (void)tc_expr(tc, s->as.fors.update);
      }
      tc->loop_depth--;
      tc_pop_scope(tc);
      return;
    }
    case ST_FOREACH: {
      ST *iter = tc_expr(tc, s->as.foreachs.iterable);
      ST *vt = tc->t_any;
      if (iter) {
        if (iter->kind == ST_ARRAY) {
          vt = iter->elem ? iter->elem : tc->t_unknown;
        } else if (iter->kind == ST_TYPED_ARRAY) {
          vt = tc_num_type(tc, iter->num);
        } else if (iter->kind == ST_RAW_SLICE) {
          vt = iter->elem ? iter->elem : tc->t_unknown;
        } else if (iter->kind == ST_STRING) {
          vt = tc->t_string;
        } else if (iter->kind == ST_UNKNOWN) {
          vt = tc->t_unknown;
        } else if (iter->kind == ST_ANY || iter->kind == ST_MAP ||
                   iter->kind == ST_OBJECT || iter->kind == ST_CLASS ||
                   iter->kind == ST_FFI_STRUCT) {
          vt = tc->t_any;
        } else {
          tc_report(tc, line,
                    "foreach expects an array, raw_slice, or string");
          vt = tc->t_any;
        }
      }
      tc_push_scope(tc);
      tc_add_local(tc, s->as.foreachs.var, vt, false, line);
      tc->loop_depth++;
      tc_stmt_scoped(tc, s->as.foreachs.body);
      tc->loop_depth--;
      tc_pop_scope(tc);
      return;
    }
    case ST_BREAK:
      if (tc->loop_depth == 0) {
        tc_report(tc, line, "'break' outside loop");
      }
      return;
    case ST_CONTINUE:
      if (tc->loop_depth == 0) {
        tc_report(tc, line, "'continue' outside loop");
      }
      return;
    case ST_TRY:
      tc_stmt_scoped(tc, s->as.trys.body);
      tc_push_scope(tc);
      if (s->flags & ST_F_HAS_VAR) {
        tc_add_local(tc, s->as.trys.var, tc->t_any, false, line);
      }
      tc_stmt(tc, s->as.trys.catch_body);
      tc_pop_scope(tc);
      return;
    case ST_THROW:
      (void)tc_expr(tc, s->as.throws.value);
      return;
    case ST_RETURN: {
      ST *vt = s->as.ret.value ? tc_expr(tc, s->as.ret.value) : tc->t_nil;
      TCFunc *fn = tc->cur_fn;
      if (fn) {
        if (fn->ret_explicit) {
          if (!tc_assignable(tc, vt, fn->ret_type)) {
            tc_type_mismatch_node(tc, vt, fn->ret_node, fn->mod, line);
          }
        } else if (!tc->report) {
          fn->pass_ret_acc = tc_join(tc, fn->pass_ret_acc, vt);
        }
      }
      return;
    }
    case ST_BLOCK:
      tc_push_scope(tc);
      for (uint32_t i = 0; i < s->as.block.count; i++) {
        tc_stmt(tc, s->as.block.stmts[i]);
      }
      tc_pop_scope(tc);
      return;
    case ST_MODULE: {
      TCModule *m = tc_module_for_ast(tc, s->as.module);
      if (m) {
        tc_check_module(tc, m);
      }
      return;
    }
  }
}

static void tc_check_func_body(TC *tc, TCFunc *fn, bool with_this,
                               TCClass *klass) {
  if (!fn || !fn->ast) {
    return;
  }
  TCFunc *prev_fn = tc->cur_fn;
  TCModule *prev_mod = tc->cur_module;
  int prev_loop = tc->loop_depth;
  tc->cur_fn = fn;
  tc->cur_module = fn->mod;
  tc->loop_depth = 0;
  tc_push_scope(tc);
  if (with_this && klass) {
    Name this_name = {"this", 4};
    tc_add_local(tc, this_name, klass->type, false, fn->ast->line);
  }
  tc_bind_params(tc, fn);
  tc_stmt(tc, fn->ast->body);
  tc_pop_scope(tc);
  tc->cur_fn = prev_fn;
  tc->cur_module = prev_mod;
  tc->loop_depth = prev_loop;
}

static void tc_check_class(TC *tc, TCClass *c) {
  if (!c) {
    return;
  }
  TCFunc *prev_fn = tc->cur_fn;
  TCModule *prev_mod = tc->cur_module;
  int prev_loop = tc->loop_depth;
  uint32_t prev_floor = tc->local_floor;
  tc->cur_fn = NULL;
  tc->cur_module = c->mod;
  tc->loop_depth = 0;
  tc->local_floor = tc->nvars;
  tc_push_scope(tc);
  if (c->init_method && c->init_method->ast) {
    TCFunc *init = c->init_method;
    for (uint32_t i = 0; i < init->nparams; i++) {
      if (init->patterns && init->patterns[i]) {
        continue;
      }
      if (init->param_names && init->param_names[i].s) {
        ST *pt = init->param_types ? init->param_types[i] : tc->t_unknown;
        tc_add_local(tc, init->param_names[i], pt,
                     init->param_explicit ? init->param_explicit[i] : false,
                     c->decl->line);
      }
    }
  } else if (c->decl->is_struct && c->ctor) {
    for (uint32_t i = 0; i < c->ctor->nparams; i++) {
      if (c->ctor->param_names && c->ctor->param_names[i].s) {
        ST *pt = c->ctor->param_types ? c->ctor->param_types[i]
                                      : tc->t_unknown;
        tc_add_local(tc, c->ctor->param_names[i], pt,
                     c->ctor->param_explicit ? c->ctor->param_explicit[i]
                                             : false,
                     c->decl->line);
      }
    }
  }
  for (uint32_t i = 0; i < c->decl->nfields; i++) {
    FieldDecl *fd = &c->decl->fields[i];
    if (!fd->init) {
      continue;
    }
    ST *ft = tc_expr(tc, fd->init);
    if (c->field_explicit[i]) {
      if (!tc_assignable(tc, ft, c->field_types[i])) {
        tc_type_mismatch_node(tc, ft, fd->type, c->mod, fd->line);
      }
    } else {
      c->field_acc[i] = tc_join(tc, c->field_acc[i], ft);
      if (c->field_acc[i] &&
          c->field_acc[i]->kind != ST_UNKNOWN) {
        c->field_types[i] = c->field_acc[i];
      }
    }
    if (c->decl->is_struct && !c->init_method && c->ctor &&
        i < c->ctor->nparams && !c->ctor->param_explicit[i] &&
        !tc_is_unknownish(ft)) {
      c->ctor->param_acc[i] =
          tc_join(tc, c->ctor->param_acc[i], ft);
    }
  }
  tc_pop_scope(tc);
  for (uint32_t i = 0; i < c->nmethods; i++) {
    tc_check_func_body(tc, c->methods[i], true, c);
  }
  tc->local_floor = prev_floor;
  tc->cur_fn = prev_fn;
  tc->cur_module = prev_mod;
  tc->loop_depth = prev_loop;
}

static TCFunc *tc_mod_func_by_ast(TCModule *mod, FnAst *ast) {
  for (uint32_t i = 0; i < mod->nfuncs; i++) {
    if (mod->funcs[i]->ast == ast) {
      return mod->funcs[i];
    }
  }
  return NULL;
}

static TCClass *tc_mod_class_by_ast(TCModule *mod, ClassDecl *decl) {
  for (uint32_t i = 0; i < mod->nclasses; i++) {
    if (mod->classes[i]->decl == decl) {
      return mod->classes[i];
    }
  }
  return NULL;
}

static TCModule *tc_mod_sub_by_ast(TCModule *mod, struct ModuleAst *ast) {
  for (uint32_t i = 0; i < mod->nsubmodules; i++) {
    if (mod->submodules[i]->ast == ast) {
      return mod->submodules[i];
    }
  }
  return NULL;
}

static void tc_check_module(TC *tc, TCModule *mod) {
  if (!mod || !mod->ast) {
    return;
  }
  TCFunc *prev_fn = tc->cur_fn;
  TCModule *prev_mod = tc->cur_module;
  int prev_loop = tc->loop_depth;
  tc->cur_fn = NULL;
  tc->cur_module = mod;
  tc->loop_depth = 0;

  for (uint32_t i = 0; i < mod->ast->count; i++) {
    ModuleItem *it = &mod->ast->items[i];
    switch (it->kind) {
      case MOD_TYPE:
        break;
      case MOD_FN: {
        TCFunc *f = tc_mod_func_by_ast(mod, it->as.fn);
        if (f) {
          uint32_t save_floor = tc->local_floor;
          int save_loop = tc->loop_depth;
          tc->local_floor = tc->nvars;
          tc->loop_depth = 0;
          tc_check_func_body(tc, f, false, NULL);
          tc->local_floor = save_floor;
          tc->loop_depth = save_loop;
        }
        break;
      }
      case MOD_CLASS: {
        TCClass *c = tc_mod_class_by_ast(mod, it->as.klass);
        if (c) {
          uint32_t save_floor = tc->local_floor;
          int save_loop = tc->loop_depth;
          tc->local_floor = tc->nvars;
          tc_check_class(tc, c);
          tc->local_floor = save_floor;
          tc->loop_depth = save_loop;
        }
        break;
      }
      case MOD_MODULE: {
        TCModule *sub = tc_mod_sub_by_ast(mod, it->as.module);
        if (sub) {
          tc_check_module(tc, sub);
        }
        break;
      }
      case MOD_STMT: {
        Stmt *s = it->as.stmt;
        if (s && s->kind == ST_LET) {
          TCVar *v = tc_find_module_var(mod, s->as.let.name);
          ST *init_t = s->as.let.init ? tc_expr(tc, s->as.let.init)
                                      : tc->t_nil;
          if (s->as.let.type) {
            tc_expect_node(tc, init_t, s->as.let.type, mod, s->line);
            if (v && v->ann_type) {
              v->type = v->ann_type;
            }
          } else if (v) {
            ST *vt = s->as.let.init ? init_t : tc->t_any;
            if (vt && vt->kind == ST_UNKNOWN) {
              if (v->infer_acc) {
                v->type = v->infer_acc;
              }
            } else {
              v->infer_acc = tc_join(tc, v->infer_acc, vt);
              if (v->infer_acc && v->infer_acc->kind != ST_UNKNOWN) {
                v->type = v->infer_acc;
              }
            }
          }
        } else {
          tc_stmt(tc, s);
        }
        break;
      }
    }
  }
  tc->cur_fn = prev_fn;
  tc->cur_module = prev_mod;
  tc->loop_depth = prev_loop;
}

static void tc_begin_pass(TC *tc, bool report) {
  tc->report = report;
  for (TCFunc *f = tc->all_funcs; f; f = f->next_all) {
    f->pass_ret_acc = NULL;
    f->rest_acc = NULL;
    if (f->param_acc) {
      for (uint32_t i = 0; i < f->nparams; i++) {
        f->param_acc[i] = NULL;
      }
    }
  }
  for (TCClass *c = tc->all_classes; c; c = c->next_all) {
    if (c->field_acc) {
      for (uint32_t i = 0; i < c->decl->nfields; i++) {
        c->field_acc[i] = NULL;
      }
    }
  }
  for (TCModule *m = tc->all_modules; m; m = m->next_all) {
    for (uint32_t i = 0; i < m->nvars; i++) {
      m->vars[i].infer_acc = NULL;
    }
  }
}

static void tc_finalize_silent(TC *tc) {
  for (TCFunc *f = tc->all_funcs; f; f = f->next_all) {
    for (uint32_t i = 0; i < f->nparams; i++) {
      if (f->param_explicit[i]) {
        continue;
      }
      if (f->variadic && i == f->nparams - 1u) {
        ST *elem = f->rest_acc;
        if (elem) {
          f->param_types[i] = tc_array_type(tc, elem);
        } else if (f->param_types[i] &&
                   f->param_types[i]->kind == ST_ARRAY) {
          f->param_types[i] =
              tc_array_type(tc, tc->t_unknown);
        }
      } else if (f->param_acc && f->param_acc[i]) {
        f->param_types[i] = f->param_acc[i];
      }
    }
    if (!f->ret_explicit) {
      f->ret_type = f->pass_ret_acc ? f->pass_ret_acc : tc->t_nil;
    }
  }
  for (TCClass *c = tc->all_classes; c; c = c->next_all) {
    for (uint32_t i = 0; i < c->decl->nfields; i++) {
      if (!c->field_explicit[i] && c->field_acc[i]) {
        c->field_types[i] = c->field_acc[i];
      }
    }
  }
  for (TCModule *m = tc->all_modules; m; m = m->next_all) {
    for (uint32_t i = 0; i < m->nvars; i++) {
      TCVar *v = &m->vars[i];
      if (!v->explicit_type && v->infer_acc) {
        v->type = v->infer_acc;
      }
    }
  }
  for (TCClass *c = tc->all_classes; c; c = c->next_all) {
    if (!c->decl->is_struct || c->init_method || !c->ctor) {
      continue;
    }
    for (uint32_t i = 0; i < c->decl->nfields && i < c->ctor->nparams;
         i++) {
      if (c->field_explicit[i]) {
        c->ctor->param_types[i] = c->field_types[i];
      } else {
        if (c->field_acc[i]) {
          c->field_types[i] = c->field_acc[i];
        } else if (c->ctor->param_types[i] &&
                   c->ctor->param_types[i]->kind != ST_UNKNOWN) {
          c->field_types[i] = c->ctor->param_types[i];
        }
        c->ctor->param_types[i] = c->field_types[i];
      }
    }
  }
}

static void tc_run_pass(TC *tc, bool report) {
  tc->pass++;
  tc_begin_pass(tc, report);
  for (uint32_t i = 0; i < tc->nuser; i++) {
    tc_reset_locals(tc);
    tc_check_func_body(tc, tc->user_funcs[i], false, NULL);
  }
  for (uint32_t i = 0; i < tc->ntop_classes; i++) {
    tc_reset_locals(tc);
    tc_check_class(tc, tc->top_classes[i]);
  }
  tc_reset_locals(tc);
  tc_push_scope(tc);
  for (uint32_t i = 0; i < tc->ast->ntop; i++) {
    Stmt *s = tc->ast->top[i];
    if (s && s->kind == ST_MODULE) {
      TCModule *m = tc_module_for_ast(tc, s->as.module);
      if (m) {
        tc_check_module(tc, m);
      }
    } else {
      tc_stmt(tc, s);
    }
  }
  tc_pop_scope(tc);
  if (!report) {
    tc_finalize_silent(tc);
  }
}

static bool tc_check_program(AstProgram *ast, char *error,
                             size_t error_cap) {
  TC tc;
  memset(&tc, 0, sizeof(tc));
  tc.err = error;
  tc.errcap = error_cap;
  tc.ast = ast;
  volatile bool ok = false;
  if (setjmp(tc.jb) == 0) {
    tc_build(&tc);
    for (int i = 0; i < 6; i++) {
      tc_run_pass(&tc, false);
    }
    tc_run_pass(&tc, true);
    ok = true;
  }
  free(tc.vars);
  arena_free(&tc.arena);
  return ok;
}



/* ========================================================================= */
/* Public compile entry point                                                */
/* ========================================================================= */

static Program *tj_compile_core(const char *source, size_t length,
                                char *error, size_t error_cap) {
  if (error && error_cap) {
    error[0] = '\0';
  }
  if (length > UINT32_MAX) {
    if (error && error_cap) {
      snprintf(error, error_cap, "source file is too large");
    }
    return NULL;
  }

  Parser parser;
  memset(&parser, 0, sizeof(parser));
  parser.src = source;
  parser.len = length;
  parser.line = 1;

  AstProgram ast;
  memset(&ast, 0, sizeof(ast));
  if (setjmp(parser.jb) != 0) {
    if (error && error_cap) {
      snprintf(error, error_cap, "%s", parser.err);
    }
    arena_free(&parser.arena);
    return NULL;
  }
  ast = parse_program(&parser);
  if (!tc_check_program(&ast, error, error_cap)) {
    arena_free(&parser.arena);
    return NULL;
  }
  volatile bool dynamic_objects = ast_uses_dynamic_object_keys(&ast);

  Program *volatile p = calloc(1, sizeof(*p));
  if (!p) {
    arena_free(&parser.arena);
    if (error && error_cap) {
      snprintf(error, error_cap, "out of memory");
    }
    return NULL;
  }
  CC cc;
  memset(&cc, 0, sizeof(cc));
  cc.p = p;
  cc.err = error;
  cc.errcap = error_cap;
  cc.modules = ast.modules;
  cc.nmodules = ast.nmodules;
  cc.dynamic_objects = dynamic_objects;
  if (ast.ntypes) {
    cc.types = xmalloc((size_t)ast.ntypes * sizeof(TypeDecl *));
    memcpy(cc.types, ast.types, (size_t)ast.ntypes * sizeof(TypeDecl *));
    cc.ntypes = ast.ntypes;
  }

  if (setjmp(cc.jb) != 0) {
    free(cc.types);
    free(cc.classes);
    free(cc.ffi_types);
    arena_free(&parser.arena);
    tj_program_free(p);
    return NULL;
  }

  if (!dynamic_objects) {
    ScalarCtx sc;
    memset(&sc, 0, sizeof(sc));
    sc.arena = &parser.arena;
    sc.prog = p;
    sc_scalarize_ast(&sc, &ast);
  }

  register_ffi_decls(&cc, &ast);

  /* Register every user function before compiling bodies (forward calls). */
  for (uint32_t i = 0; i < ast.nfns; i++) {
    FnAst *f = ast.fns[i];
    if (f->name.len == 0 || f->name.len > 65535u) {
      cerror(&cc, f->line, "function name is too long");
    }
    if (f->nparams > 255u) {
      cerror(&cc, f->line, "function has too many parameters");
    }
    if (find_func(&cc, f->name.s, f->name.len) >= 0) {
      cerror(&cc, f->line, "function '%.*s' is already defined",
             (int)f->name.len, f->name.s);
    }
    p->funcs = prog_grow(&cc, p->funcs, &p->func_cap, p->nfuncs + 1u,
                         sizeof(TjFunc), f->line);
    TjFunc *tf = &p->funcs[p->nfuncs];
    memset(tf, 0, sizeof(*tf));
    tf->name_off = add_name_blob(&cc, f->name.s, f->name.len, f->line);
    tf->name_len = (uint16_t)f->name.len;
    tf->arity = (uint8_t)f->nparams;
    uint32_t fixed = f->variadic ? f->nparams - 1u : f->nparams;
    uint32_t min_arity = 0;
    bool has_defaults = false;
    for (uint32_t j = 0; j < fixed; j++) {
      if (f->defaults && f->defaults[j]) {
        has_defaults = true;
      } else {
        min_arity = j + 1u;
      }
    }
    tf->min_arity = (uint8_t)min_arity;
    tf->variadic = f->variadic ? 1u : 0u;
    if (has_defaults) {
      tf->flags |= F_DEFAULT_ARGS;
    }
    if (f->variadic) {
      tf->flags |= F_VARIADIC;
    }
    tf->reserved = (uint8_t)((f->is_async ? 1u : 0u) |
                             (f->is_coroutine ? 2u : 0u) |
                             (f->is_thread ? 4u : 0u) |
                             (f->is_pthread ? TJ_FUNC_PTHREAD : 0u));
    if (f->is_async || f->is_coroutine || f->is_thread) {
      tf->flags |= F_COROUTINE | F_JIT_DISABLED;
    }
    p->nfuncs++;
  }
  for (uint32_t i = 0; i < ast.nclasses; i++) {
    Name none = {NULL, 0};
    (void)register_class_meta(&cc, ast.classes[i], false, none);
  }
  uint32_t initial_classes = cc.nclasses;
  if (p->nfuncs + 1u >= TJ_BUILTIN_BASE) {
    cerror(&cc, 1, "too many user functions");
  }

  /* Synthetic entry function containing top-level statements. */
  p->funcs = prog_grow(&cc, p->funcs, &p->func_cap, p->nfuncs + 1u,
                       sizeof(TjFunc), 1);
  TjFunc *entry = &p->funcs[p->nfuncs];
  memset(entry, 0, sizeof(*entry));
  const char *entry_name = "<top-level>";
  entry->name_off = add_name_blob(&cc, entry_name, 11, 1);
  entry->name_len = 11;
  p->entry_fn = p->nfuncs++;

  for (uint32_t i = 0; i < ast.nfns; i++) {
    int fid = find_func(&cc, ast.fns[i]->name.s, ast.fns[i]->name.len);
    if (fid < 0) {
      cerror(&cc, ast.fns[i]->line, "internal error: lost function");
    }
    compile_function(&cc, (uint32_t)fid, ast.fns[i]);
  }
  for (uint32_t i = 0; i < cc.nclasses; i++) {
    if (i < initial_classes) {
      compile_class_constructor(&cc, &cc.classes[i]);
    }
  }

  Stmt synthetic;
  memset(&synthetic, 0, sizeof(synthetic));
  synthetic.kind = ST_BLOCK;
  synthetic.line = 1;
  synthetic.as.block.stmts = ast.top;
  synthetic.as.block.count = ast.ntop;
  FnAst top_ast;
  memset(&top_ast, 0, sizeof(top_ast));
  top_ast.body = &synthetic;
  top_ast.line = 1;
  compile_function(&cc, p->entry_fn, &top_ast);

  for (uint32_t i = initial_classes; i < cc.nclasses; i++) {
    compile_class_constructor(&cc, &cc.classes[i]);
  }

  uint32_t next_lambda = 0;
  while (next_lambda < cc.nlambdas) {
    PendingLambda pl = cc.lambdas[next_lambda++];
    compile_function_impl(&cc, pl.fid, pl.ast, true, pl.caps, pl.ncap,
                          pl.in_module, pl.module_name);
    free(pl.caps);
    free(pl.owned_ast);
    free(pl.owned_params);
  }
  free(cc.lambdas);
  cc.lambdas = NULL;
  cc.nlambdas = 0;
  cc.cap_lambdas = 0;
  free(cc.types);
  cc.types = NULL;
  free(cc.classes);
  cc.classes = NULL;
  free(cc.ffi_types);
  cc.ffi_types = NULL;

  /* Trim geometric compile-time buffers so cold programs stay small. */
  {
    void *q;
    if (p->code_len) {
      q = realloc(p->code, p->code_len);
      if (q) p->code = q, p->code_cap = p->code_len;
    } else {
      free(p->code); p->code = NULL; p->code_cap = 0;
    }
    if (p->nconsts) {
      q = realloc(p->consts, (size_t)p->nconsts * 2u * sizeof(uint32_t));
      if (q) p->consts = q, p->const_cap = p->nconsts * 2u;
    } else {
      free(p->consts); p->consts = NULL; p->const_cap = 0;
    }
    if (p->strings_len) {
      q = realloc(p->strings, p->strings_len);
      if (q) p->strings = q, p->strings_cap = p->strings_len;
    } else {
      free(p->strings); p->strings = NULL; p->strings_cap = 0;
    }
    if (p->names_len) {
      q = realloc(p->names, p->names_len);
      if (q) p->names = q, p->names_cap = p->names_len;
    } else {
      free(p->names); p->names = NULL; p->names_cap = 0;
    }
    if (p->nkeys) {
      q = realloc(p->keys, (size_t)p->nkeys * sizeof(TjKey));
      if (q) p->keys = q, p->key_cap = p->nkeys;
    } else {
      free(p->keys); p->keys = NULL; p->key_cap = 0;
    }
    if (p->nfuncs) {
      q = realloc(p->funcs, (size_t)p->nfuncs * sizeof(TjFunc));
      if (q) p->funcs = q, p->func_cap = p->nfuncs;
    } else {
      free(p->funcs); p->funcs = NULL; p->func_cap = 0;
    }
    if (p->nexterns) {
      q = realloc(p->externs, (size_t)p->nexterns * sizeof(TjExtern));
      if (q) p->externs = q, p->extern_cap = p->nexterns;
    } else {
      free(p->externs); p->externs = NULL; p->extern_cap = 0;
    }
    if (p->nffi_structs) {
      q = realloc(p->ffi_structs,
                  (size_t)p->nffi_structs * sizeof(TjFfiStruct));
      if (q) p->ffi_structs = q, p->ffi_struct_cap = p->nffi_structs;
    } else {
      free(p->ffi_structs); p->ffi_structs = NULL; p->ffi_struct_cap = 0;
    }
  }

  arena_free(&parser.arena);
  return p;
}

Program *tj_compile_ex_deps(const char *source, size_t length,
                            const char *path, char *error, size_t error_cap,
                            TjImportDeps *deps_out) {
  if (error && error_cap) {
    error[0] = '\0';
  }
  char ierr[512];
  ierr[0] = '\0';
  size_t exp_len = 0;
  TjImportDeps deps;
  tj_import_deps_init(&deps);
  char *expanded = tj_expand_imports_ex(
      source ? source : "", length, path, &exp_len,
      deps_out ? &deps : NULL, ierr, sizeof(ierr));
  if (!expanded) {
    if (error && error_cap) {
      snprintf(error, error_cap, "%s",
               ierr[0] ? ierr : "failed to expand imports");
    }
    tj_import_deps_free(&deps);
    return NULL;
  }
  Program *p = tj_compile_core(expanded, exp_len, error, error_cap);
  free(expanded);
  if (p && deps_out) {
    *deps_out = deps;
  } else {
    tj_import_deps_free(&deps);
  }
  return p;
}

Program *tj_compile_ex(const char *source, size_t length, const char *path,
                       char *error, size_t error_cap) {
  return tj_compile_ex_deps(source, length, path, error, error_cap, NULL);
}

Program *tj_compile(const char *source, size_t length, char *error,
                    size_t error_cap) {
  return tj_compile_ex(source, length, NULL, error, error_cap);
}

void tj_program_free(Program *p) {
  if (!p) {
    return;
  }
  if (p->artifact_map) {
    free(p->externs);
    if (p->ffi_structs) {
      for (uint32_t i = 0; i < p->nffi_structs; i++) {
        free(p->ffi_structs[i].fields);
      }
      free(p->ffi_structs);
    }
    munmap(p->artifact_map, p->artifact_map_size);
    free(p);
    return;
  }
  free(p->code);
  free(p->consts);
  free(p->strings);
  free(p->names);
  free(p->keys);
  free(p->asm_words);
  free(p->asm_snips);
  free(p->funcs);
  if (p->ffi_structs) {
    for (uint32_t i = 0; i < p->nffi_structs; i++) {
      free(p->ffi_structs[i].fields);
    }
    free(p->ffi_structs);
  }
  free(p->externs);
  free(p);
}

/* ========================================================================= */
/* Bytecode disassembler                                                     */
/* ========================================================================= */

static const char *opcode_names[OP_COUNT] = {
    "CONST",   "KEY",    "MOV",    "ADD",    "SUB",    "MUL",
    "DIV",     "MOD",    "EQ",     "NE",     "LT",     "LE",
    "GT",      "GE",     "NEG",    "NOT",    "JMP",    "JZ",
    "JNZ",     "CALL",   "RET",    "RETNIL", "ARRAY",  "OBJ",
    "GETIDX",  "SETIDX", "GETPROP","SETPROP","ASM",    "CLOSURE",
    "GETCAP",  "SETCAP", "CALLV",  "TRY",    "TRY_END","THROW",
    "GETEXC", "CALLVA", "GETGLOBAL", "SETGLOBAL"};

static uint32_t opcode_len(uint8_t op) {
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
    case OP_CALLVA:
    case OP_GETGLOBAL:
    case OP_SETGLOBAL:
      return 4;
    case OP_MOV:
    case OP_NEG:
    case OP_NOT:
    case OP_JMP:
    case OP_GETCAP:
    case OP_SETCAP:
    case OP_TRY:
      return 3;
    case OP_CALL:
    case OP_ASM:
    case OP_CLOSURE:
      return 6;
    case OP_CALLV:
      return 5;
    case OP_RET:
    case OP_THROW:
    case OP_GETEXC:
      return 2;
    case OP_RETNIL:
    case OP_TRY_END:
      return 1;
    case OP_GETPROP:
    case OP_SETPROP:
      return 5;
    default:
      return 1;
  }
}

static void print_escaped(const uint8_t *bytes, uint32_t len) {
  putchar('"');
  for (uint32_t i = 0; i < len; i++) {
    uint8_t c = bytes[i];
    if (c == '"' || c == '\\') {
      putchar('\\');
      putchar(c);
    } else if (c == '\n') {
      fputs("\\n", stdout);
    } else if (c == '\t') {
      fputs("\\t", stdout);
    } else if (c < 32 || c >= 127) {
      printf("\\x%02x", c);
    } else {
      putchar(c);
    }
  }
  putchar('"');
}

static uint64_t read_le64_prog(const uint8_t *p) {
  return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
         ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32) |
         ((uint64_t)p[5] << 40) | ((uint64_t)p[6] << 48) |
         ((uint64_t)p[7] << 56);
}

void tj_print_bytecode(const Program *p) {
  printf("== bytecode: %u bytes, %u constants, %u keys, %u functions ==\n",
         p->code_len, p->nconsts, p->nkeys, p->nfuncs);
  for (uint32_t fi = 0; fi < p->nfuncs; fi++) {
    const TjFunc *f = &p->funcs[fi];
    printf("\nfn %.*s  [id=%u arity=%u regs=%u code=%u B%s]\n",
           (int)f->name_len, p->names + f->name_off, fi, f->arity, f->nregs,
           f->code_len, (f->flags & F_HAS_LOOP) ? " loop" : "");
    uint32_t pc = f->code_off;
    uint32_t end = f->code_off + f->code_len;
    while (pc < end) {
      uint8_t op = p->code[pc];
      uint32_t len = (op < OP_COUNT) ? opcode_len(op) : 1u;
      printf("  %04u: %-7s", pc - f->code_off,
             op < OP_COUNT ? opcode_names[op] : "???");
      const uint8_t *c = p->code + pc;
      switch ((TjOp)op) {
        case OP_CONST: {
          uint16_t ci = rd_u16(c + 2);
          printf(" r%u, #%u", c[1], ci);
          if (ci < p->nconsts) {
            uint32_t w1 = p->consts[ci * 2u + 1u];
            uint32_t w0 = p->consts[ci * 2u];
            if (w1 == UINT32_MAX) {
              if (w0 == TJ_NIL) printf("  ; nil");
              else if (w0 == TJ_TRUE) printf("  ; true");
              else if (w0 == TJ_FALSE) printf("  ; false");
              else if (tj_is_int(w0)) printf("  ; %d", tj_as_int(w0));
              else if (tj_is_small_int(w0)) {
                const char *name = "?";
                switch (tj_small_subkind(w0)) {
                  case TJ_SMALL_I8: name = "i8"; break;
                  case TJ_SMALL_I16: name = "i16"; break;
                  case TJ_SMALL_U8: name = "u8"; break;
                  case TJ_SMALL_U16: name = "u16"; break;
                  default: break;
                }
                printf("  ; %d%s", tj_small_as_int(w0), name);
              }
            } else if (w1 & TJ_CONST_NUM_FLAG) {
              TjNumKind kind =
                  (TjNumKind)((w1 >> TJ_CONST_NUM_KIND_SHIFT) &
                              TJ_CONST_NUM_KIND_MASK);
              switch (kind) {
                case NUM_I32: {
                  int32_t v = 0;
                  uint32_t bits = w0;
                  memcpy(&v, &bits, sizeof(v));
                  printf("  ; %" PRId32 "i32", v);
                  break;
                }
                case NUM_U32:
                  printf("  ; %" PRIu32 "u32", w0);
                  break;
                case NUM_F32: {
                  float v = 0.0f;
                  uint32_t bits = w0;
                  memcpy(&v, &bits, sizeof(v));
                  printf("  ; %.9gf32", (double)v);
                  break;
                }
                case NUM_I64:
                case NUM_U64:
                case NUM_F64: {
                  uint64_t bits = 0;
                  if (p->strings && w0 <= p->strings_len &&
                      p->strings_len - w0 >= 8u) {
                    bits = read_le64_prog(p->strings + w0);
                  }
                  if (kind == NUM_I64) {
                    int64_t v = 0;
                    memcpy(&v, &bits, sizeof(v));
                    printf("  ; %" PRId64 "i64", v);
                  } else if (kind == NUM_U64) {
                    printf("  ; %" PRIu64 "u64", bits);
                  } else {
                    double v = 0.0;
                    memcpy(&v, &bits, sizeof(v));
                    printf("  ; %.17gf64", v);
                  }
                  break;
                }
                default:
                  printf("  ; <numeric-kind-%u>", (unsigned)kind);
                  break;
              }
            } else {
              printf("  ; ");
              const uint8_t *bytes =
                  p->strings ? p->strings + w0 : (const uint8_t *)"";
              print_escaped(bytes, w1);
            }
          }
          break;
        }
        case OP_KEY: {
          uint16_t ki = rd_u16(c + 2);
          printf(" r%u, #%u", c[1], ki);
          if (ki < p->nkeys) {
            printf("  ; .%.*s", (int)p->keys[ki].len,
                   p->names + p->keys[ki].off);
          }
          break;
        }
        case OP_MOV:
        case OP_NEG:
        case OP_NOT:
          printf(" r%u, r%u", c[1], c[2]);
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
        case OP_GETIDX:
          printf(" r%u, r%u, r%u", c[1], c[2], c[3]);
          break;
        case OP_JMP:
          printf(" -> %04u", pc - f->code_off + len + rd_i16(c + 1));
          break;
        case OP_JZ:
        case OP_JNZ:
          printf(" r%u, -> %04u", c[1],
                 pc - f->code_off + len + rd_i16(c + 2));
          break;
        case OP_CALL: {
          uint16_t fid = rd_u16(c + 4);
          printf(" r%u, base=r%u, argc=%u, ", c[1], c[2], c[3]);
          if (fid & TJ_BUILTIN_BASE) {
            uint32_t bi = fid & 0x7FFFu;
            printf("builtin %s", bi < BI_COUNT ? builtin_names[bi] : "?");
          } else if (fid < p->nfuncs) {
            printf("fn %.*s", (int)p->funcs[fid].name_len,
                   p->names + p->funcs[fid].name_off);
          } else {
            printf("?");
          }
          break;
        }
        case OP_RET:
          printf(" r%u", c[1]);
          break;
        case OP_RETNIL:
          break;
        case OP_ARRAY:
        case OP_OBJ:
          printf(" r%u, base=r%u, count=%u", c[1], c[2], c[3]);
          break;
        case OP_SETIDX:
          printf(" r%u[r%u] = r%u", c[1], c[2], c[3]);
          break;
        case OP_GETPROP:
          printf(" r%u, r%u, #%u", c[1], c[2], rd_u16(c + 3));
          if (rd_u16(c + 3) < p->nkeys) {
            printf("  ; .%.*s", (int)p->keys[rd_u16(c + 3)].len,
                   p->names + p->keys[rd_u16(c + 3)].off);
          }
          break;
        case OP_SETPROP:
          printf(" r%u, r%u, #%u", c[1], c[2], rd_u16(c + 3));
          if (rd_u16(c + 3) < p->nkeys) {
            printf("  ; .%.*s", (int)p->keys[rd_u16(c + 3)].len,
                   p->names + p->keys[rd_u16(c + 3)].off);
          }
          break;
        case OP_ASM:
          printf(" r%u, base=r%u, argc=%u, snippet=#%u", c[1], c[2],
                 c[3], rd_u16(c + 4));
          break;
        case OP_CLOSURE:
          printf(" r%u, env_base=r%u, env_count=%u, fid=#%u", c[1], c[2],
                 c[3], rd_u16(c + 4));
          break;
        case OP_GETCAP:
          printf(" r%u, cap=#%u", c[1], c[2]);
          break;
        case OP_SETCAP:
          printf(" cap=#%u, r%u", c[1], c[2]);
          break;
        case OP_CALLV:
          printf(" r%u, fn=r%u, base=r%u, argc=%u", c[1], c[2], c[3],
                 c[4]);
          break;
        case OP_CALLVA:
          printf(" r%u, fn=r%u, args=r%u", c[1], c[2], c[3]);
          break;
        case OP_GETGLOBAL:
          printf(" r%u, #%u", c[1], rd_u16(c + 2));
          break;
        case OP_SETGLOBAL:
          printf(" #%u, r%u", rd_u16(c + 1), c[3]);
          break;
        case OP_TRY:
          printf(" -> %04u", pc - f->code_off + len + rd_i16(c + 1));
          break;
        case OP_TRY_END:
          break;
        case OP_THROW:
          printf(" r%u", c[1]);
          break;
        case OP_GETEXC:
          printf(" r%u", c[1]);
          break;
        default:
          break;
      }
      putchar('\n');
      pc += len;
    }
  }
}
