#include <stdio.h>
#include <stdlib.h>

static void nsieve(int m) {
  unsigned char *flags = calloc((size_t)m, 1);
  if (!flags) exit(1);
  int count = 0;
  for (int i = 2; i < m; i++) {
    if (!flags[i]) {
      count++;
      for (int j = i + i; j < m; j += i) {
        flags[j] = 1;
      }
    }
  }
  printf("Primes up to %8d %8d\n", m, count);
  free(flags);
}

int main(int argc, char **argv) {
  int n = argc > 1 ? atoi(argv[1]) : 4;
  for (int i = 0; i < 3; i++) {
    nsieve(10000 << (n - i));
  }
  return 0;
}
