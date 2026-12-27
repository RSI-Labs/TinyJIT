#include "md5.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

static int mandel(double cr, double ci) {
  double zr = 0.0, zi = 0.0, tr = 0.0, ti = 0.0;
  for (int iter = 0; iter < 50; iter++) {
    zi = (zr + zr) * zi + ci;
    zr = tr - ti + cr;
    tr = zr * zr;
    ti = zi * zi;
    if (tr + ti > 4.0) return 0;
  }
  return 1;
}

int main(int argc, char **argv) {
  int n = argc > 1 ? std::atoi(argv[1]) : 200;
  int size = (n + 7) / 8 * 8;
  int chunk = size / 8;
  double inv = 2.0 / static_cast<double>(size);
  std::vector<double> xloc(static_cast<size_t>(size));
  std::vector<unsigned char> pixels(static_cast<size_t>(size) * chunk);
  for (int i = 0; i < size; i++) {
    xloc[static_cast<size_t>(i)] = static_cast<double>(i) * inv - 1.5;
  }
  for (int y = 0; y < size; y++) {
    double ci = static_cast<double>(y) * inv - 1.0;
    int offset = y * chunk;
    for (int x = 0; x < chunk; x++) {
      int byte = 0;
      int base = x * 8;
      for (int k = 0; k < 8; k++) {
        byte = byte * 2 + mandel(xloc[static_cast<size_t>(base + k)], ci);
      }
      pixels[static_cast<size_t>(offset + x)] = static_cast<unsigned char>(byte);
    }
  }
  std::printf("P4\n%d %d\n", size, size);
  char hex[33];
  bench_md5_hex(pixels.data(), pixels.size(), hex);
  std::puts(hex);
  return 0;
}
