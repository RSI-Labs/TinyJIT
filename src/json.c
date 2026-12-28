#include "runtime.h"

#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================================= */
/* JSON parser                                                               */
/* ========================================================================= */

typedef struct {
  VM *vm;
  const uint8_t *s;
  uint32_t len;
  uint32_t pos;
  uint32_t depth;
} JParser;

typedef struct {
  uint8_t *data;
  uint32_t len;
  uint32_t cap;
} JBytes;

static void jp_fail(JParser *p, const char *msg) __attribute__((noreturn));

static void jp_fail(JParser *p, const char *msg) {
  vm_fail(p->vm, "json_parse: %s at byte %u", msg, p->pos);
}

static void jp_skip(JParser *p) {
  while (p->pos < p->len) {
    uint8_t c = p->s[p->pos];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      p->pos++;
    } else {
      break;
    }
  }
}

static void jp_push_root(JParser *p, TjValue v) {
  VM *vm = p->vm;
  vm_ensure_stack(vm, vm->sp + 1u);
  vm->stack[vm->sp++] = v;
}

static void jb_need(JParser *p, JBytes *b, uint32_t extra) {
  if (extra <= b->cap - b->len) {
    return;
  }
  uint32_t need = b->len + extra;
  uint32_t nc = b->cap ? b->cap : 64u;
  while (nc < need) {
    if (nc > UINT32_MAX / 2u) {
      jp_fail(p, "string is too long");
    }
    nc *= 2u;
  }
  uint8_t *nd = realloc(b->data, nc);
  if (!nd) {
    jp_fail(p, "out of memory");
  }
  b->data = nd;
  b->cap = nc;
}

static void jb_put(JParser *p, JBytes *b, uint8_t c) {
  jb_need(p, b, 1u);
  b->data[b->len++] = c;
}

static int hex_digit(uint8_t c) {
  if (c >= '0' && c <= '9') return (int)(c - '0');
  if (c >= 'a' && c <= 'f') return (int)(c - 'a') + 10;
  if (c >= 'A' && c <= 'F') return (int)(c - 'A') + 10;
  return -1;
}

static uint32_t jp_hex4(JParser *p) {
  if (p->pos + 4u > p->len) {
    jp_fail(p, "incomplete \\u escape");
  }
  uint32_t v = 0;
  for (uint32_t i = 0; i < 4u; i++) {
    int h = hex_digit(p->s[p->pos + i]);
    if (h < 0) {
      jp_fail(p, "invalid \\u escape");
    }
    v = (v << 4) | (uint32_t)h;
  }
  p->pos += 4u;
  return v;
}

static void jb_put_utf8(JParser *p, JBytes *b, uint32_t cp) {
  if (cp <= 0x7Fu) {
    jb_put(p, b, (uint8_t)cp);
  } else if (cp <= 0x7FFu) {
    jb_put(p, b, (uint8_t)(0xC0u | (cp >> 6)));
    jb_put(p, b, (uint8_t)(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0xFFFFu) {
    jb_put(p, b, (uint8_t)(0xE0u | (cp >> 12)));
    jb_put(p, b, (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu)));
    jb_put(p, b, (uint8_t)(0x80u | (cp & 0x3Fu)));
  } else {
    jb_put(p, b, (uint8_t)(0xF0u | (cp >> 18)));
    jb_put(p, b, (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu)));
    jb_put(p, b, (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu)));
    jb_put(p, b, (uint8_t)(0x80u | (cp & 0x3Fu)));
  }
}

static TjValue jp_parse_string(JParser *p) {
  if (p->pos >= p->len || p->s[p->pos] != '"') {
    jp_fail(p, "expected string");
  }
  uint32_t content_start = p->pos + 1u;
  uint32_t scan = content_start;
  while (scan < p->len) {
    uint8_t c = p->s[scan];
    if (c == '"') {
      uint32_t n = scan - content_start;
      p->pos = scan + 1u;
      return heap_make_string(p->vm, p->s + content_start, n);
    }
    if (c == '\\' || c < 0x20u) {
      break;
    }
    scan++;
  }
  if (scan >= p->len) {
    p->pos = scan;
    jp_fail(p, "unterminated string");
  }
  p->pos = content_start;
  JBytes b;
  memset(&b, 0, sizeof(b));
  for (;;) {
    if (p->pos >= p->len) {
      free(b.data);
      jp_fail(p, "unterminated string");
    }
    uint8_t c = p->s[p->pos++];
    if (c == '"') {
      break;
    }
    if (c < 0x20u) {
      free(b.data);
      jp_fail(p, "control character in string");
    }
    if (c != '\\') {
      jb_put(p, &b, c);
      continue;
    }
    if (p->pos >= p->len) {
      free(b.data);
      jp_fail(p, "unterminated escape");
    }
    uint8_t e = p->s[p->pos++];
    switch (e) {
      case '"': jb_put(p, &b, '"'); break;
      case '\\': jb_put(p, &b, '\\'); break;
      case '/': jb_put(p, &b, '/'); break;
      case 'b': jb_put(p, &b, '\b'); break;
      case 'f': jb_put(p, &b, '\f'); break;
      case 'n': jb_put(p, &b, '\n'); break;
      case 'r': jb_put(p, &b, '\r'); break;
      case 't': jb_put(p, &b, '\t'); break;
      case 'u': {
        uint32_t cp = jp_hex4(p);
        if (cp >= 0xD800u && cp <= 0xDBFFu && p->pos + 2u <= p->len &&
            p->s[p->pos] == '\\' && p->s[p->pos + 1u] == 'u') {
          uint32_t save = p->pos;
          p->pos += 2u;
          uint32_t lo = jp_hex4(p);
          if (lo >= 0xDC00u && lo <= 0xDFFFu) {
            cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
          } else {
            p->pos = save;
            cp = 0xFFFDu;
          }
        } else if (cp >= 0xD800u && cp <= 0xDFFFu) {
          cp = 0xFFFDu;
        }
        jb_put_utf8(p, &b, cp);
        break;
      }
      default:
        free(b.data);
        jp_fail(p, "invalid escape");
    }
  }
  TjValue out = heap_make_string(p->vm, b.data ? b.data : (const uint8_t *)"",
                                 b.len);
  free(b.data);
  return out;
}

static TjValue jp_parse_number(JParser *p) {
  uint32_t start = p->pos;
  if (p->pos < p->len && p->s[p->pos] == '-') {
    p->pos++;
  }
  if (p->pos >= p->len) {
    jp_fail(p, "invalid number");
  }
  if (p->s[p->pos] == '0') {
    p->pos++;
  } else if (p->s[p->pos] >= '1' && p->s[p->pos] <= '9') {
    while (p->pos < p->len && p->s[p->pos] >= '0' &&
           p->s[p->pos] <= '9') {
      p->pos++;
    }
  } else {
    jp_fail(p, "invalid number");
  }
  if (p->pos < p->len && p->s[p->pos] == '.') {
    p->pos++;
    uint32_t d0 = p->pos;
    while (p->pos < p->len && p->s[p->pos] >= '0' &&
           p->s[p->pos] <= '9') {
      p->pos++;
    }
    if (p->pos == d0) {
      jp_fail(p, "invalid fraction");
    }
  }
  if (p->pos < p->len &&
      (p->s[p->pos] == 'e' || p->s[p->pos] == 'E')) {
    p->pos++;
    if (p->pos < p->len &&
        (p->s[p->pos] == '+' || p->s[p->pos] == '-')) {
      p->pos++;
    }
    uint32_t d0 = p->pos;
    while (p->pos < p->len && p->s[p->pos] >= '0' &&
           p->s[p->pos] <= '9') {
      p->pos++;
    }
    if (p->pos == d0) {
      jp_fail(p, "invalid exponent");
    }
  }
  uint32_t n = p->pos - start;
  char small[64];
  char *buf = small;
  if (n >= sizeof(small)) {
    buf = malloc((size_t)n + 1u);
    if (!buf) {
      jp_fail(p, "out of memory");
    }
  }
  memcpy(buf, p->s + start, n);
  buf[n] = '\0';
  char *end = NULL;
  double v = strtod(buf, &end);
  if (!end || *end != '\0') {
    if (buf != small) free(buf);
    jp_fail(p, "invalid number");
  }
  if (buf != small) {
    free(buf);
  }
  return heap_make_f64(p->vm, v);
}

static TjValue jp_parse_value(JParser *p);

static TjValue jp_parse_array(JParser *p) {
  if (++p->depth > 256u) {
    jp_fail(p, "nesting is too deep");
  }
  p->pos++;
  jp_skip(p);
  uint32_t base = p->vm->sp;
  uint32_t count = 0;
  if (p->pos < p->len && p->s[p->pos] == ']') {
    p->pos++;
    p->depth--;
    return heap_make_array_from_stack(p->vm, base, 0);
  }
  for (;;) {
    TjValue v = jp_parse_value(p);
    jp_push_root(p, v);
    count++;
    jp_skip(p);
    if (p->pos >= p->len) {
      jp_fail(p, "unterminated array");
    }
    uint8_t c = p->s[p->pos++];
    if (c == ',') {
      jp_skip(p);
      continue;
    }
    if (c == ']') {
      break;
    }
    jp_fail(p, "expected ',' or ']'");
  }
  TjValue out = heap_make_array_from_stack(p->vm, base, count);
  p->vm->sp = base;
  p->depth--;
  return out;
}

static TjValue jp_parse_object(JParser *p) {
  if (++p->depth > 256u) {
    jp_fail(p, "nesting is too deep");
  }
  p->pos++;
  jp_skip(p);
  uint32_t base = p->vm->sp;
  uint32_t count = 0;
  if (p->pos < p->len && p->s[p->pos] == '}') {
    p->pos++;
    p->depth--;
    return heap_make_map_from_stack(p->vm, base, 0);
  }
  for (;;) {
    jp_skip(p);
    if (p->pos >= p->len || p->s[p->pos] != '"') {
      jp_fail(p, "expected object key");
    }
    TjValue key = jp_parse_string(p);
    jp_push_root(p, key);
    jp_skip(p);
    if (p->pos >= p->len || p->s[p->pos] != ':') {
      jp_fail(p, "expected ':'");
    }
    p->pos++;
    TjValue val = jp_parse_value(p);
    jp_push_root(p, val);
    count++;
    jp_skip(p);
    if (p->pos >= p->len) {
      jp_fail(p, "unterminated object");
    }
    uint8_t c = p->s[p->pos++];
    if (c == ',') {
      continue;
    }
    if (c == '}') {
      break;
    }
    jp_fail(p, "expected ',' or '}'");
  }
  TjValue out = heap_make_map_from_stack(p->vm, base, count);
  p->vm->sp = base;
  p->depth--;
  return out;
}

static TjValue jp_parse_value(JParser *p) {
  jp_skip(p);
  if (p->pos >= p->len) {
    jp_fail(p, "unexpected end of input");
  }
  uint8_t c = p->s[p->pos];
  if (c == '{') {
    return jp_parse_object(p);
  }
  if (c == '[') {
    return jp_parse_array(p);
  }
  if (c == '"') {
    return jp_parse_string(p);
  }
  if (c == 't') {
    if (p->pos + 4u <= p->len &&
        memcmp(p->s + p->pos, "true", 4) == 0) {
      p->pos += 4u;
      return TJ_TRUE;
    }
    jp_fail(p, "invalid literal");
  }
  if (c == 'f') {
    if (p->pos + 5u <= p->len &&
        memcmp(p->s + p->pos, "false", 5) == 0) {
      p->pos += 5u;
      return TJ_FALSE;
    }
    jp_fail(p, "invalid literal");
  }
  if (c == 'n') {
    if (p->pos + 4u <= p->len &&
        memcmp(p->s + p->pos, "null", 4) == 0) {
      p->pos += 4u;
      return TJ_NIL;
    }
    jp_fail(p, "invalid literal");
  }
  if (c == '-' || (c >= '0' && c <= '9')) {
    return jp_parse_number(p);
  }
  jp_fail(p, "unexpected character");
}

TjValue json_parse_value(VM *vm, TjValue source) {
  const uint8_t *bytes = NULL;
  uint32_t len = 0;
  if (!heap_string_view(vm, source, &bytes, &len)) {
    vm_fail(vm, "json_parse() expects a string");
  }
  uint8_t *copy = malloc(len ? (size_t)len : 1u);
  if (!copy) {
    vm_fail(vm, "out of memory in json_parse");
  }
  if (len) {
    memcpy(copy, bytes, len);
  }
  uint32_t root_base = vm->sp;
  JParser p;
  p.vm = vm;
  p.s = copy;
  p.len = len;
  p.pos = 0;
  p.depth = 0;
  jp_skip(&p);
  if (p.pos >= p.len) {
    free(copy);
    vm_fail(vm, "json_parse: empty input");
  }
  TjValue out = jp_parse_value(&p);
  jp_skip(&p);
  if (p.pos != p.len) {
    free(copy);
    vm_fail(vm, "json_parse: trailing characters at byte %u", p.pos);
  }
  vm->sp = root_base;
  free(copy);
  return out;
}

/* ========================================================================= */
/* JSON serializer                                                           */
/* ========================================================================= */

typedef struct {
  uint8_t *buf;
  uint64_t len;
  uint64_t cap;
  bool write;
} JOut;

static void jo_putc(VM *vm, JOut *o, uint8_t c) {
  if (o->write) {
    if (o->len >= o->cap) {
      vm_fail(vm, "json_stringify: output overflow");
    }
    o->buf[o->len] = c;
  }
  o->len++;
}

static void jo_write(VM *vm, JOut *o, const uint8_t *p, uint32_t n) {
  if (o->write) {
    if (o->len > o->cap || (uint64_t)n > o->cap - o->len) {
      vm_fail(vm, "json_stringify: output overflow");
    }
    if (n) {
      memcpy(o->buf + o->len, p, n);
    }
  }
  o->len += n;
}

static void jo_puts(VM *vm, JOut *o, const char *s) {
  jo_write(vm, o, (const uint8_t *)s, (uint32_t)strlen(s));
}

#define JCACHE_INIT_CAP 1024u
#define JCACHE_MAX_CAP 131072u

typedef struct {
  uint64_t *keys;
  uint32_t *offsets;
  uint8_t *lens;
  uint8_t *arena;
  uint32_t cap;
  uint32_t count;
  uint32_t arena_len;
  uint32_t arena_cap;
} JsonFmtCache;

static uint32_t json_hash64(uint64_t x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return (uint32_t)(x ^ (x >> 32));
}

static bool json_cache_alloc(JsonFmtCache *c, uint32_t cap) {
  uint64_t *keys = calloc(cap, sizeof(uint64_t));
  uint32_t *offsets = calloc(cap, sizeof(uint32_t));
  uint8_t *lens = calloc(cap, sizeof(uint8_t));
  if (!keys || !offsets || !lens) {
    free(keys);
    free(offsets);
    free(lens);
    return false;
  }
  if (c->keys) {
    uint32_t mask = cap - 1u;
    for (uint32_t i = 0; i < c->cap; i++) {
      uint64_t k = c->keys[i];
      if (!k) continue;
      uint32_t idx = json_hash64(k) & mask;
      while (keys[idx]) {
        idx = (idx + 1u) & mask;
      }
      keys[idx] = k;
      offsets[idx] = c->offsets[i];
      lens[idx] = c->lens[i];
    }
    free(c->keys);
    free(c->offsets);
    free(c->lens);
  }
  c->keys = keys;
  c->offsets = offsets;
  c->lens = lens;
  c->cap = cap;
  return true;
}

static bool json_cache_get(VM *vm, uint64_t bits, const char **out,
                           uint32_t *len) {
  JsonFmtCache *c = vm->json_cache;
  if (!c || c->count == 0) {
    return false;
  }
  uint32_t mask = c->cap - 1u;
  uint32_t idx = json_hash64(bits) & mask;
  for (;;) {
    uint64_t k = c->keys[idx];
    if (!k) {
      return false;
    }
    if (k == bits) {
      *out = (const char *)(c->arena + c->offsets[idx]);
      *len = c->lens[idx];
      return true;
    }
    idx = (idx + 1u) & mask;
  }
}

static void json_cache_put(VM *vm, uint64_t bits, const char *s,
                           uint32_t len) {
  if (len == 0 || len > 255u) {
    return;
  }
  JsonFmtCache *c = vm->json_cache;
  if (!c) {
    c = calloc(1, sizeof(*c));
    if (!c) return;
    if (!json_cache_alloc(c, JCACHE_INIT_CAP)) {
      free(c);
      return;
    }
    vm->json_cache = c;
  }
  if ((uint64_t)(c->count + 1u) * 10u > (uint64_t)c->cap * 8u) {
    if (c->cap >= JCACHE_MAX_CAP) {
      return;
    }
    uint32_t nc = c->cap * 2u;
    if (nc > JCACHE_MAX_CAP) nc = JCACHE_MAX_CAP;
    if (!json_cache_alloc(c, nc)) {
      return;
    }
  }
  uint32_t mask = c->cap - 1u;
  uint32_t idx = json_hash64(bits) & mask;
  while (c->keys[idx]) {
    if (c->keys[idx] == bits) {
      return;
    }
    idx = (idx + 1u) & mask;
  }
  if (c->arena_len + len > c->arena_cap) {
    uint32_t nc = c->arena_cap ? c->arena_cap : 4096u;
    while (nc < c->arena_len + len) {
      if (nc > UINT32_MAX / 2u) {
        return;
      }
      nc *= 2u;
    }
    uint8_t *na = realloc(c->arena, nc);
    if (!na) {
      return;
    }
    c->arena = na;
    c->arena_cap = nc;
  }
  c->keys[idx] = bits;
  c->offsets[idx] = c->arena_len;
  c->lens[idx] = (uint8_t)len;
  memcpy(c->arena + c->arena_len, s, len);
  c->arena_len += len;
  c->count++;
}

void json_cache_destroy(VM *vm) {
  JsonFmtCache *c = vm->json_cache;
  if (!c) {
    return;
  }
  free(c->keys);
  free(c->offsets);
  free(c->lens);
  free(c->arena);
  free(c);
  vm->json_cache = NULL;
}

/*
 * Format a finite binary float using the ECMAScript Number::toString rules
 * used by JSON.stringify(): shortest decimal that round-trips, fixed notation
 * for decimal exponents in (-6, 21), and otherwise a minimal exponent form.
 * snprintf("%g") is not sufficient here: e.g. it renders 90.0 as "9e+01",
 * while JSON.stringify emits "90".
 */
static bool json_format_float(char *buf, size_t cap, double d, bool is_f32) {
  if (!isfinite(d)) {
    return false;
  }
  if (d == 0.0) {
    if (cap < 2u) return false;
    buf[0] = '0';
    buf[1] = '\0';
    return true;
  }
  bool neg = d < 0.0;
  double x = neg ? -d : d;
  char tmp[64];
  int max_prec = is_f32 ? 9 : 17;
  bool found = false;
  for (int prec = 1; prec <= max_prec; prec++) {
    snprintf(tmp, sizeof(tmp), "%.*e", prec - 1, x);
    char *end = NULL;
    if (is_f32) {
      float xf = (float)x;
      float parsed = strtof(tmp, &end);
      uint32_t a = 0;
      uint32_t b = 0;
      memcpy(&a, &xf, sizeof(a));
      memcpy(&b, &parsed, sizeof(b));
      if (end && *end == '\0' && a == b) {
        found = true;
        break;
      }
    } else {
      double parsed = strtod(tmp, &end);
      uint64_t a = 0;
      uint64_t b = 0;
      memcpy(&a, &x, sizeof(a));
      memcpy(&b, &parsed, sizeof(b));
      if (end && *end == '\0' && a == b) {
        found = true;
        break;
      }
    }
  }
  if (!found) {
    snprintf(tmp, sizeof(tmp), "%.*e", max_prec - 1, x);
  }
  char *ep = strchr(tmp, 'e');
  if (!ep) {
    return false;
  }
  int exp10 = atoi(ep + 1);
  char digits[32];
  uint32_t k = 0;
  for (char *p = tmp; p < ep; p++) {
    if (*p >= '0' && *p <= '9') {
      if (k >= sizeof(digits)) {
        return false;
      }
      digits[k++] = *p;
    }
  }
  while (k > 1u && digits[k - 1u] == '0') {
    k--;
  }
  int n = exp10 + 1;
  char out[64];
  size_t pos = 0;
  if (neg) {
    out[pos++] = '-';
  }
  if (n >= (int)k && n <= 21) {
    for (uint32_t i = 0; i < k; i++) {
      out[pos++] = digits[i];
    }
    for (int i = n - (int)k; i > 0; i--) {
      out[pos++] = '0';
    }
  } else if (n > 0 && n <= 21) {
    for (int i = 0; i < n; i++) {
      out[pos++] = digits[i];
    }
    out[pos++] = '.';
    for (uint32_t i = (uint32_t)n; i < k; i++) {
      out[pos++] = digits[i];
    }
  } else if (n > -6 && n <= 0) {
    out[pos++] = '0';
    out[pos++] = '.';
    for (int i = -n; i > 0; i--) {
      out[pos++] = '0';
    }
    for (uint32_t i = 0; i < k; i++) {
      out[pos++] = digits[i];
    }
  } else {
    out[pos++] = digits[0];
    if (k > 1u) {
      out[pos++] = '.';
      for (uint32_t i = 1; i < k; i++) {
        out[pos++] = digits[i];
      }
    }
    out[pos++] = 'e';
    int e = n - 1;
    if (e >= 0) {
      out[pos++] = '+';
    } else {
      out[pos++] = '-';
      e = -e;
    }
    char eb[16];
    int elen = snprintf(eb, sizeof(eb), "%d", e);
    if (elen < 0 || (size_t)elen >= sizeof(eb)) {
      return false;
    }
    memcpy(out + pos, eb, (size_t)elen);
    pos += (size_t)elen;
  }
  out[pos] = '\0';
  if (pos + 1u > cap) {
    return false;
  }
  memcpy(buf, out, pos + 1u);
  return true;
}

static bool json_try_number(VM *vm, TjValue value, JOut *o) {
  char num[64];
  if (tj_is_int(value) || tj_is_small_int(value)) {
    int64_t iv = tj_is_int(value) ? (int64_t)tj_as_int(value)
                                  : (int64_t)tj_small_as_int(value);
    uint64_t u = iv < 0 ? (uint64_t)(-(iv + 1)) + 1u : (uint64_t)iv;
    char tmp[24];
    int n = 0;
    do {
      tmp[n++] = (char)('0' + (u % 10u));
      u /= 10u;
    } while (u);
    int pos = 0;
    if (iv < 0) num[pos++] = '-';
    while (n > 0) num[pos++] = tmp[--n];
    jo_write(vm, o, (const uint8_t *)num, (uint32_t)pos);
    return true;
  }
  if (tj_is_heap(value)) {
    int kind = heap_kind_of(vm, value);
    uint32_t cell = tj_heap_cell(value);
    if (kind == HJ_F64) {
      uint64_t bits = (uint64_t)vm->heap[cell + 1u] |
                      ((uint64_t)vm->heap[cell + 2u] << 32);
      double d = 0.0;
      memcpy(&d, &bits, sizeof(d));
      if (!isfinite(d)) {
        jo_puts(vm, o, "null");
        return true;
      }
      if (d == 0.0) {
        jo_putc(vm, o, '0');
        return true;
      }
      const char *cached = NULL;
      uint32_t clen = 0;
      if (json_cache_get(vm, bits, &cached, &clen)) {
        jo_write(vm, o, (const uint8_t *)cached, clen);
        return true;
      }
      if (!json_format_float(num, sizeof(num), d, false)) {
        return false;
      }
      uint32_t nlen = (uint32_t)strlen(num);
      json_cache_put(vm, bits, num, nlen);
      jo_write(vm, o, (const uint8_t *)num, nlen);
      return true;
    }
    if (kind == HJ_F32) {
      uint32_t bits = vm->heap[cell + 1u];
      float f = 0.0f;
      memcpy(&f, &bits, sizeof(f));
      if (!isfinite(f)) {
        jo_puts(vm, o, "null");
        return true;
      }
      if (!json_format_float(num, sizeof(num), (double)f, true)) {
        return false;
      }
      jo_puts(vm, o, num);
      return true;
    }
    if (kind == HJ_I32 || kind == HJ_U32 || kind == HJ_I64 ||
        kind == HJ_U64) {
      uint32_t lo = vm->heap[cell + 1u];
      uint64_t raw = lo;
      if (kind == HJ_I64 || kind == HJ_U64) {
        raw |= (uint64_t)vm->heap[cell + 2u] << 32;
      }
      bool neg = false;
      uint64_t u = raw;
      if (kind == HJ_I32) {
        int32_t x = 0;
        memcpy(&x, &lo, sizeof(x));
        neg = x < 0;
        u = neg ? (uint64_t)(-(int64_t)x) : (uint64_t)x;
      } else if (kind == HJ_I64) {
        int64_t x = 0;
        memcpy(&x, &raw, sizeof(x));
        neg = x < 0;
        u = neg ? (uint64_t)(-(x + 1)) + 1u : (uint64_t)x;
      }
      char tmp[24];
      int n = 0;
      do {
        tmp[n++] = (char)('0' + (u % 10u));
        u /= 10u;
      } while (u);
      int pos = 0;
      if (neg) num[pos++] = '-';
      while (n > 0) num[pos++] = tmp[--n];
      jo_write(vm, o, (const uint8_t *)num, (uint32_t)pos);
      return true;
    }
  }
  if (!vm_numeric_format(vm, value, num, sizeof(num))) {
    return false;
  }
  jo_puts(vm, o, num);
  return true;
}

static void json_escape_string(VM *vm, JOut *o, const uint8_t *s,
                               uint32_t len) {
  static const char hex[] = "0123456789abcdef";
  jo_putc(vm, o, '"');
  uint32_t run = 0;
  for (uint32_t i = 0; i < len; i++) {
    uint8_t c = s[i];
    bool esc = c == '"' || c == '\\' || c < 0x20u;
    if (!esc) {
      continue;
    }
    if (i > run) {
      jo_write(vm, o, s + run, i - run);
    }
    switch (c) {
      case '"': jo_puts(vm, o, "\\\""); break;
      case '\\': jo_puts(vm, o, "\\\\"); break;
      case '\b': jo_puts(vm, o, "\\b"); break;
      case '\f': jo_puts(vm, o, "\\f"); break;
      case '\n': jo_puts(vm, o, "\\n"); break;
      case '\r': jo_puts(vm, o, "\\r"); break;
      case '\t': jo_puts(vm, o, "\\t"); break;
      default:
        if (c < 0x20u) {
          jo_puts(vm, o, "\\u00");
          jo_putc(vm, o, (uint8_t)hex[c >> 4]);
          jo_putc(vm, o, (uint8_t)hex[c & 15u]);
        }
    }
    run = i + 1u;
  }
  if (len > run) {
    jo_write(vm, o, s + run, len - run);
  }
  jo_putc(vm, o, '"');
}

static uint64_t json_typed_load_le(const uint8_t *p, uint32_t nbytes) {
  uint64_t v = 0;
  for (uint32_t i = 0; i < nbytes; i++) {
    v |= (uint64_t)p[i] << (8u * i);
  }
  return v;
}

static void json_stringify_walk(VM *vm, TjValue value, JOut *o,
                                uint32_t depth) {
  if (depth > 256u) {
    vm_fail(vm, "json_stringify: nesting is too deep");
  }
  if (value == TJ_NIL) {
    jo_puts(vm, o, "null");
    return;
  }
  if (value == TJ_TRUE) {
    jo_puts(vm, o, "true");
    return;
  }
  if (value == TJ_FALSE) {
    jo_puts(vm, o, "false");
    return;
  }
  if (json_try_number(vm, value, o)) {
    return;
  }
  if (!tj_is_heap(value)) {
    vm_fail(vm, "json_stringify: unsupported value");
  }
  int kind = heap_kind_of(vm, value);
  if (kind == HJ_STRING) {
    const uint8_t *bytes = NULL;
    uint32_t len = 0;
    heap_string_view(vm, value, &bytes, &len);
    json_escape_string(vm, o, bytes, len);
    return;
  }
  if (kind == HJ_ARRAY) {
    uint32_t len = heap_array_len(vm, value);
    TjValue *items = heap_array_data(vm, value);
    jo_putc(vm, o, '[');
    for (uint32_t i = 0; i < len; i++) {
      if (i) jo_putc(vm, o, ',');
      json_stringify_walk(vm, items[i], o, depth + 1u);
    }
    jo_putc(vm, o, ']');
    return;
  }
  if (kind == HJ_TYPED_ARRAY) {
    if (heap_is_raw_value(vm, value)) {
      vm_fail(vm,
              "json_stringify does not support raw_ptr or raw_slice");
    }
    TjNumKind ek;
    uint32_t len = 0;
    uint8_t *data = NULL;
    if (!heap_typed_array_view(vm, value, &ek, &len, &data)) {
      vm_fail(vm, "json_stringify: invalid typed array");
    }
    uint32_t es = hj_typed_elem_size((uint32_t)ek);
    jo_putc(vm, o, '[');
    for (uint32_t i = 0; i < len; i++) {
      if (i) jo_putc(vm, o, ',');
      const uint8_t *p = data + (size_t)i * es;
      uint64_t bits = json_typed_load_le(p, es);
      char num[64];
      if (ek == NUM_F32) {
        uint32_t b32 = (uint32_t)bits;
        float f = 0.0f;
        memcpy(&f, &b32, sizeof(f));
        if (!isfinite(f) || !json_format_float(num, sizeof(num), (double)f, true)) {
          jo_puts(vm, o, "null");
        } else {
          jo_puts(vm, o, num);
        }
      } else if (ek == NUM_F64) {
        double d = 0.0;
        memcpy(&d, &bits, sizeof(d));
        if (!isfinite(d) || !json_format_float(num, sizeof(num), d, false)) {
          jo_puts(vm, o, "null");
        } else {
          jo_puts(vm, o, num);
        }
      } else if (ek == NUM_INT29 || ek == NUM_I32) {
        snprintf(num, sizeof(num), "%" PRId32, (int32_t)(uint32_t)bits);
        jo_puts(vm, o, num);
      } else if (ek == NUM_I8) {
        snprintf(num, sizeof(num), "%d", (int)(int8_t)(uint8_t)bits);
        jo_puts(vm, o, num);
      } else if (ek == NUM_I16) {
        snprintf(num, sizeof(num), "%d", (int)(int16_t)(uint16_t)bits);
        jo_puts(vm, o, num);
      } else if (ek == NUM_I64) {
        snprintf(num, sizeof(num), "%" PRId64, (int64_t)bits);
        jo_puts(vm, o, num);
      } else {
        snprintf(num, sizeof(num), "%" PRIu64, bits);
        jo_puts(vm, o, num);
      }
    }
    jo_putc(vm, o, ']');
    return;
  }
  if (kind == HJ_MAP) {
    uint32_t pairs = 0;
    TjValue *data = NULL;
    heap_map_view(vm, value, &pairs, &data);
    jo_putc(vm, o, '{');
    for (uint32_t i = 0; i < pairs; i++) {
      if (i) jo_putc(vm, o, ',');
      TjValue key = data[i * 2u];
      const uint8_t *kb = NULL;
      uint32_t klen = 0;
      if (!heap_string_view(vm, key, &kb, &klen)) {
        vm_fail(vm, "json_stringify: object key is not a string");
      }
      json_escape_string(vm, o, kb, klen);
      jo_putc(vm, o, ':');
      json_stringify_walk(vm, data[i * 2u + 1u], o, depth + 1u);
    }
    jo_putc(vm, o, '}');
    return;
  }
  if (kind == HJ_OBJECT) {
    uint32_t count = heap_object_len(vm, value);
    TjValue *vals = heap_object_values(vm, value, NULL);
    jo_putc(vm, o, '{');
    for (uint32_t i = 0; i < count; i++) {
      if (i) jo_putc(vm, o, ',');
      uint32_t kid = heap_object_key_at(vm, value, i);
      if (kid >= vm->prog->nkeys) {
        vm_fail(vm, "json_stringify: object has invalid key");
      }
      TjKey *tk = &vm->prog->keys[kid];
      const uint8_t *kb = vm->prog->names + tk->off;
      json_escape_string(vm, o, kb, tk->len);
      jo_putc(vm, o, ':');
      json_stringify_walk(vm, vals[i], o, depth + 1u);
    }
    jo_putc(vm, o, '}');
    return;
  }
  vm_fail(vm, "json_stringify: unsupported value kind %d", kind);
}

TjValue json_stringify_value(VM *vm, TjValue value) {
  uint32_t root_slot = vm->sp;
  vm_ensure_stack(vm, root_slot + 1u);
  vm->stack[root_slot] = value;
  vm->sp = root_slot + 1u;

  JOut count;
  memset(&count, 0, sizeof(count));
  json_stringify_walk(vm, vm->stack[root_slot], &count, 0);
  if (count.len > HJ_DATA_MASK - 4u) {
    vm->sp = root_slot;
    vm_fail(vm, "json_stringify: output is too large");
  }
  TjValue out = heap_make_string_uninit(vm, (uint32_t)count.len);
  uint32_t cell = tj_heap_cell(out);
  uint8_t *dst = (uint8_t *)(vm->heap + cell + 1u);

  JOut write;
  memset(&write, 0, sizeof(write));
  write.buf = dst;
  write.cap = count.len;
  write.write = true;
  json_stringify_walk(vm, vm->stack[root_slot], &write, 0);
  vm->sp = root_slot;
  return out;
}

/* ========================================================================= */
/* MD5                                                                       */
/* ========================================================================= */

typedef struct {
  uint32_t h[4];
  uint64_t bytes;
  uint8_t block[64];
  uint32_t used;
} Md5Ctx;

static uint32_t rol32(uint32_t x, uint32_t n) {
  return (x << n) | (x >> (32u - n));
}

static const uint32_t md5_k[64] = {
    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
    0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
    0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
    0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
    0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
    0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
    0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
    0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
    0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
    0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
    0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
    0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
    0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
    0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
    0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
    0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};

static const uint8_t md5_s[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};

static void md5_block(Md5Ctx *c, const uint8_t *p) {
  uint32_t m[16];
  for (uint32_t i = 0; i < 16u; i++) {
    m[i] = (uint32_t)p[i * 4u] | ((uint32_t)p[i * 4u + 1u] << 8) |
           ((uint32_t)p[i * 4u + 2u] << 16) |
           ((uint32_t)p[i * 4u + 3u] << 24);
  }
  uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
  for (uint32_t i = 0; i < 64u; i++) {
    uint32_t f;
    uint32_t g;
    if (i < 16u) {
      f = (b & cc) | (~b & d);
      g = i;
    } else if (i < 32u) {
      f = (d & b) | (~d & cc);
      g = (5u * i + 1u) & 15u;
    } else if (i < 48u) {
      f = b ^ cc ^ d;
      g = (3u * i + 5u) & 15u;
    } else {
      f = cc ^ (b | ~d);
      g = (7u * i) & 15u;
    }
    uint32_t tmp = d;
    d = cc;
    cc = b;
    b = b + rol32(a + f + md5_k[i] + m[g], md5_s[i]);
    a = tmp;
  }
  c->h[0] += a;
  c->h[1] += b;
  c->h[2] += cc;
  c->h[3] += d;
}

static void md5_init(Md5Ctx *c) {
  c->h[0] = 0x67452301u;
  c->h[1] = 0xefcdab89u;
  c->h[2] = 0x98badcfeu;
  c->h[3] = 0x10325476u;
  c->bytes = 0;
  c->used = 0;
}

static void md5_update(Md5Ctx *c, const uint8_t *p, uint32_t len) {
  c->bytes += len;
  while (len) {
    uint32_t take = 64u - c->used;
    if (take > len) take = len;
    memcpy(c->block + c->used, p, take);
    c->used += take;
    p += take;
    len -= take;
    if (c->used == 64u) {
      md5_block(c, c->block);
      c->used = 0;
    }
  }
}

static void md5_final(Md5Ctx *c, uint8_t out[16]) {
  uint64_t bits = c->bytes * 8u;
  uint8_t pad = 0x80u;
  md5_update(c, &pad, 1u);
  uint8_t zero = 0;
  while (c->used != 56u) {
    md5_update(c, &zero, 1u);
  }
  uint8_t lenb[8];
  for (uint32_t i = 0; i < 8u; i++) {
    lenb[i] = (uint8_t)(bits >> (i * 8u));
  }
  md5_update(c, lenb, 8u);
  for (uint32_t i = 0; i < 4u; i++) {
    out[i * 4u] = (uint8_t)c->h[i];
    out[i * 4u + 1u] = (uint8_t)(c->h[i] >> 8);
    out[i * 4u + 2u] = (uint8_t)(c->h[i] >> 16);
    out[i * 4u + 3u] = (uint8_t)(c->h[i] >> 24);
  }
}

TjValue json_md5_hex(VM *vm, TjValue value) {
  const uint8_t *bytes = NULL;
  uint32_t len = 0;
  if (!heap_string_view(vm, value, &bytes, &len)) {
    TjNumKind ek = NUM_NONE;
    uint32_t count = 0;
    uint8_t *data = NULL;
    if (!heap_typed_array_view(vm, value, &ek, &count, &data)) {
      vm_fail(vm, "md5_hex() expects a string or byte array");
    }
    uint64_t total = (uint64_t)count * hj_typed_elem_size((uint32_t)ek);
    if (total > UINT32_MAX) {
      vm_fail(vm, "md5_hex() input is too large");
    }
    bytes = data;
    len = (uint32_t)total;
  }
  Md5Ctx ctx;
  md5_init(&ctx);
  md5_update(&ctx, bytes, len);
  uint8_t digest[16];
  md5_final(&ctx, digest);
  static const char hex[] = "0123456789abcdef";
  uint8_t out[32];
  for (uint32_t i = 0; i < 16u; i++) {
    out[i * 2u] = (uint8_t)hex[digest[i] >> 4];
    out[i * 2u + 1u] = (uint8_t)hex[digest[i] & 15u];
  }
  return heap_make_string(vm, out, 32u);
}

/* ========================================================================= */
/* File input                                                                */
/* ========================================================================= */

TjValue json_read_file(VM *vm, TjValue path_value) {
  const uint8_t *p = NULL;
  uint32_t plen = 0;
  if (!heap_string_view(vm, path_value, &p, &plen)) {
    vm_fail(vm, "read_file() expects a string path");
  }
  char *path = malloc((size_t)plen + 1u);
  if (!path) {
    vm_fail(vm, "out of memory in read_file");
  }
  memcpy(path, p, plen);
  path[plen] = '\0';
  FILE *f = fopen(path, "rb");
  if (!f) {
    char err[192];
    snprintf(err, sizeof(err), "read_file: cannot open '%s'", path);
    free(path);
    vm_fail(vm, "%s", err);
  }
  free(path);
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    vm_fail(vm, "read_file: cannot seek");
  }
  long sz = ftell(f);
  if (sz < 0) {
    fclose(f);
    vm_fail(vm, "read_file: cannot determine size");
  }
  if ((uint64_t)sz > HJ_DATA_MASK - 4u) {
    fclose(f);
    vm_fail(vm, "read_file: file is too large");
  }
  rewind(f);
  TjValue out = heap_make_string_uninit(vm, (uint32_t)sz);
  uint8_t *dst = (uint8_t *)(vm->heap + tj_heap_cell(out) + 1u);
  if (sz > 0 && fread(dst, 1, (size_t)sz, f) != (size_t)sz) {
    fclose(f);
    vm_fail(vm, "read_file: short read");
  }
  fclose(f);
  return out;
}
