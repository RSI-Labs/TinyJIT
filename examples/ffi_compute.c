#include <stdint.h>

/* Build:
 *   cc -shared -fPIC -O3 -o examples/libffi_compute.so examples/ffi_compute.c
 */

int64_t tj_ffi_sum_squares(int32_t n) {
  int64_t sum = 0;
  for (int32_t i = 1; i <= n; i++) {
    int64_t v = (int64_t)i;
    sum += v * v;
  }
  return sum;
}

int64_t tj_ffi_fib(int32_t n) {
  if (n < 0) {
    return -1;
  }
  int64_t a = 0;
  int64_t b = 1;
  for (int32_t i = 0; i < n; i++) {
    int64_t next = a + b;
    a = b;
    b = next;
  }
  return a;
}

double tj_ffi_pi_approx(int32_t terms) {
  double sum = 0.0;
  for (int32_t i = 0; i < terms; i++) {
    double term = 1.0 / (double)(2 * i + 1);
    sum += (i & 1) ? -term : term;
  }
  return sum * 4.0;
}
