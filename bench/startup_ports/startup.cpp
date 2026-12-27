#include <cstdio>
#include <cstdlib>
#include <unistd.h>

int main() {
#if defined(__APPLE__)
  const char *os = "macos";
#elif defined(__linux__)
  const char *os = "linux";
#else
  const char *os = "unknown";
#endif
  char cwd[4096];
  if (!getcwd(cwd, sizeof(cwd))) return 1;
  (void)getpid();
  FILE *f = std::fopen("/etc/hosts", "rb");
  if (!f) return 1;
  unsigned char buf[8192];
  size_t n = std::fread(buf, 1, sizeof(buf), f);
  std::fclose(f);
  if (n == 0) return 1;
  std::printf("%s\n%s\n%zu %u %u %u\n", os, cwd, n,
              (unsigned)buf[0], (unsigned)buf[n / 2],
              (unsigned)buf[n - 1]);
  return 0;
}
