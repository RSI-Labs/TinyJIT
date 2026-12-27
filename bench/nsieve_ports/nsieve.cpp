#include <cstdio>
#include <cstdlib>
#include <vector>

static void nsieve(int m) {
  std::vector<bool> flags(static_cast<size_t>(m), false);
  int count = 0;
  for (int i = 2; i < m; i++) {
    if (!flags[static_cast<size_t>(i)]) {
      count++;
      for (int j = i + i; j < m; j += i) {
        flags[static_cast<size_t>(j)] = true;
      }
    }
  }
  std::printf("Primes up to %8d %8d\n", m, count);
}

int main(int argc, char **argv) {
  int n = argc > 1 ? std::atoi(argv[1]) : 4;
  for (int i = 0; i < 3; i++) {
    nsieve(10000 << (n - i));
  }
  return 0;
}
