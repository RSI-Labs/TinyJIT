#include <stdint.h>

typedef struct Vec {
  double x;
  double y;
} Vec;

typedef struct Counter {
  int32_t value;
  uint8_t tag;
} Counter;

typedef struct Inner {
  int32_t a;
  int32_t b;
} Inner;

typedef struct Outer {
  int32_t head;
  Inner inner;
  int64_t tail;
} Outer;

int32_t tj_test_add_i32(int32_t a, int32_t b) { return a + b; }

int64_t tj_test_add_i64(int64_t a, int64_t b) { return a + b; }

double tj_test_dot(const Vec *a, const Vec *b) {
  return a->x * b->x + a->y * b->y;
}

void tj_test_set_vec(Vec *v, double x, double y) {
  v->x = x;
  v->y = y;
}

double tj_test_mix(int32_t a, double b, float c, uint64_t d, int64_t e) {
  return (double)a + b + (double)c + (double)d + (double)e;
}

int32_t tj_test_counter_get(const Counter *c) {
  return c->value + (int32_t)c->tag;
}

int64_t tj_test_outer_sum(const Outer *o) {
  return (int64_t)o->head + o->inner.a + o->inner.b + o->tail;
}

const char *tj_test_greeting(void) { return "hello from C"; }

int32_t tj_test_strlen(const char *s) {
  int32_t n = 0;
  while (s && s[n]) n++;
  return n;
}

int32_t tj_test_sum_bytes(const uint8_t *p, int32_t n) {
  int32_t s = 0;
  for (int32_t i = 0; i < n; i++) s += p[i];
  return s;
}

void tj_test_fill_bytes(uint8_t *p, int32_t n, uint8_t v) {
  for (int32_t i = 0; i < n; i++) p[i] = v;
}

double tj_test_sum8d(double a, double b, double c, double d, double e,
                     double f, double g, double h) {
  return a + b + c + d + e + f + g + h;
}

int64_t tj_test_sum8i(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e,
                      int64_t f, int64_t g, int64_t h) {
  return a + b + c + d + e + f + g + h;
}
