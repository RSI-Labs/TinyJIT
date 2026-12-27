#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>

int main(int argc, char** argv) {
  int n = argc > 1 ? std::atoi(argv[1]) : 512;
  size_t size = static_cast<size_t>(n) * n;
  std::vector<int32_t> a(size), b(size), d(size), c(size);
  for (size_t i = 0; i < size; ++i) {
    a[i] = static_cast<int32_t>((i * 7 + 3) % 10);
    b[i] = static_cast<int32_t>((i * 3 + 1) % 10);
  }
  int64_t sum_add = 0;
  for (size_t i = 0; i < size; ++i) {
    int32_t v = a[i] + b[i];
    d[i] = v;
    sum_add = (sum_add + v) % 1000003;
  }
  int64_t sum_mul = 0;
  for (int r = 0; r < n; ++r) {
    for (int col = 0; col < n; ++col) {
      int32_t s = 0;
      for (int k = 0; k < n; ++k) {
        s += a[static_cast<size_t>(r) * n + k] *
             b[static_cast<size_t>(k) * n + col];
      }
      c[static_cast<size_t>(r) * n + col] = s;
      sum_mul = (sum_mul + s) % 1000003;
    }
  }
  std::cout << sum_add << ' ' << sum_mul << '\n';
  return 0;
}
