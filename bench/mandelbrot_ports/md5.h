#ifndef BENCH_MD5_H
#define BENCH_MD5_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

typedef struct {
  uint32_t h[4];
  uint64_t bytes;
  uint8_t block[64];
  uint32_t used;
} BenchMd5;

static inline uint32_t bench_md5_rol(uint32_t x, uint32_t n) {
  return (x << n) | (x >> (32u - n));
}

static const uint32_t bench_md5_k[64] = {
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

static const uint8_t bench_md5_s[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};

static inline void bench_md5_block(BenchMd5 *c, const uint8_t *p) {
  uint32_t m[16];
  for (uint32_t i = 0; i < 16u; i++) {
    m[i] = (uint32_t)p[i * 4u] | ((uint32_t)p[i * 4u + 1u] << 8) |
           ((uint32_t)p[i * 4u + 2u] << 16) |
           ((uint32_t)p[i * 4u + 3u] << 24);
  }
  uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
  for (uint32_t i = 0; i < 64u; i++) {
    uint32_t f, g;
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
    b = b + bench_md5_rol(a + f + bench_md5_k[i] + m[g], bench_md5_s[i]);
    a = tmp;
  }
  c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
}

static inline void bench_md5_update(BenchMd5 *c, const uint8_t *p,
                                    size_t len) {
  c->bytes += (uint64_t)len;
  while (len) {
    uint32_t take = 64u - c->used;
    if ((size_t)take > len) take = (uint32_t)len;
    memcpy(c->block + c->used, p, take);
    c->used += take;
    p += take;
    len -= take;
    if (c->used == 64u) {
      bench_md5_block(c, c->block);
      c->used = 0;
    }
  }
}

static inline void bench_md5_hex(const uint8_t *data, size_t len,
                                 char out[33]) {
  BenchMd5 c;
  c.h[0] = 0x67452301u;
  c.h[1] = 0xefcdab89u;
  c.h[2] = 0x98badcfeu;
  c.h[3] = 0x10325476u;
  c.bytes = 0;
  c.used = 0;
  bench_md5_update(&c, data, len);
  uint64_t bits = c.bytes * 8u;
  uint8_t one = 0x80u, zero = 0;
  bench_md5_update(&c, &one, 1u);
  while (c.used != 56u) bench_md5_update(&c, &zero, 1u);
  uint8_t lb[8];
  for (uint32_t i = 0; i < 8u; i++) lb[i] = (uint8_t)(bits >> (i * 8u));
  bench_md5_update(&c, lb, 8u);
  static const char hex[] = "0123456789abcdef";
  for (uint32_t i = 0; i < 4u; i++) {
    for (uint32_t j = 0; j < 4u; j++) {
      uint8_t b = (uint8_t)(c.h[i] >> (j * 8u));
      out[i * 8u + j * 2u] = hex[b >> 4];
      out[i * 8u + j * 2u + 1u] = hex[b & 15u];
    }
  }
  out[32] = '\0';
}

#endif
