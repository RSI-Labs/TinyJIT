#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static uint32_t next_byte(uint64_t *state) {
  *state = (*state * 37ULL + 17ULL) % 1000003ULL;
  return 97u + (uint32_t)(*state % 4ULL);
}

static void build_prefix(const uint8_t *pat, int m, int *pi) {
  int j = 0;
  for (int i = 1; i < m; i++) {
    uint8_t c = pat[i];
    while (j > 0 && c != pat[j]) {
      j = pi[j - 1];
    }
    if (c == pat[j]) {
      j++;
    }
    pi[i] = j;
  }
}

static long long count_kmp(const uint8_t *text, int n, const uint8_t *pat,
                           int m, const int *pi) {
  if (m == 0 || m > n) {
    return 0;
  }
  int j = 0;
  long long hits = 0;
  for (int i = 0; i < n; i++) {
    uint8_t c = text[i];
    while (j > 0 && c != pat[j]) {
      j = pi[j - 1];
    }
    if (c == pat[j]) {
      j++;
    }
    if (j == m) {
      hits++;
      j = pi[j - 1];
    }
  }
  return hits;
}

static int search_kmp(const uint8_t *text, int n, const uint8_t *pat, int m,
                      const int *pi) {
  if (m == 0 || m > n) {
    return -1;
  }
  int j = 0;
  for (int i = 0; i < n; i++) {
    uint8_t c = text[i];
    while (j > 0 && c != pat[j]) {
      j = pi[j - 1];
    }
    if (c == pat[j]) {
      j++;
    }
    if (j == m) {
      return i - m + 1;
    }
  }
  return -1;
}

int main(int argc, char **argv) {
  int job = argc > 1 ? atoi(argv[1]) : 0;
  int repeats = argc > 2 ? atoi(argv[2]) : 8;
  int n = argc > 3 ? atoi(argv[3]) : 262144;
  if (job < 0) job = 0;
  if (repeats < 0) repeats = 0;
  if (n < 0) n = 0;

  int m = 16 + (job % 33);
  uint8_t *pat = malloc((size_t)m);
  uint8_t *text = malloc((size_t)(n > 0 ? n : 1));
  int *pi = malloc((size_t)m * sizeof(int));
  if (!pat || !text || !pi) {
    return 2;
  }

  uint64_t pstate =
      1ULL + (uint64_t)(((long long)job * 104729LL + 12345LL) % 1000002LL);
  for (int j = 0; j < m; j++) {
    pat[j] = (uint8_t)next_byte(&pstate);
  }

  uint64_t state =
      1ULL + (uint64_t)(((long long)job * 7919LL + 777LL) % 1000002LL);
  int i = 0;
  while (i < n) {
    int f = 0;
    while (f < 97 && i < n) {
      text[i++] = (uint8_t)next_byte(&state);
      f++;
    }
    int j = 0;
    while (j < m && i < n) {
      text[i++] = pat[j++];
    }
  }

  build_prefix(pat, m, pi);
  long long hits = 0;
  for (int r = 0; r < repeats; r++) {
    hits += count_kmp(text, n, pat, m, pi);
  }
  int first = search_kmp(text, n, pat, m, pi);
  printf("%d %lld %d\n", job, hits, first);

  free(pi);
  free(text);
  free(pat);
  return 0;
}
