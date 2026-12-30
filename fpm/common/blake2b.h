/*
 * fpm/common/blake2b.h - Header-only RFC 7693 BLAKE2b (1..64 byte digest)
 *
 * Zero external dependencies, zero heap allocations, zero mutable globals.
 * Used by fpm-sign for Minisign prehash (BLAKE2b-512) and key checksum (BLAKE2b-256).
 */
#ifndef FPM_COMMON_BLAKE2B_H
#define FPM_COMMON_BLAKE2B_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace fpm_blake2b {

static inline uint64_t ror64(uint64_t x, unsigned n) {
  return (x >> n) | (x << (64u - n));
}

static inline uint64_t load64le(const uint8_t *p) {
  return (uint64_t)p[0] | ((uint64_t)p[1] << 8) |
         ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24) |
         ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) |
         ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
}

static inline void store64le(uint8_t *p, uint64_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
  p[4] = (uint8_t)(v >> 32);
  p[5] = (uint8_t)(v >> 40);
  p[6] = (uint8_t)(v >> 48);
  p[7] = (uint8_t)(v >> 56);
}

static inline void g_mix(uint64_t &a, uint64_t &b, uint64_t &c, uint64_t &d,
                         uint64_t x, uint64_t y) {
  a = a + b + x;
  d = ror64(d ^ a, 32);
  c = c + d;
  b = ror64(b ^ c, 24);
  a = a + b + y;
  d = ror64(d ^ a, 16);
  c = c + d;
  b = ror64(b ^ c, 63);
}

struct Blake2b {
  uint64_t h[8];
  uint64_t t[2];
  uint8_t buf[128];
  size_t buf_len;
  size_t out_len;

  explicit Blake2b(size_t digest_len = 64) { reset(digest_len); }

  void reset(size_t digest_len = 64) {
    static const uint64_t IV[8] = {
        0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL,
        0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
        0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL,
        0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL};
    if (digest_len == 0 || digest_len > 64)
      digest_len = 64;
    out_len = digest_len;
    for (int i = 0; i < 8; i++)
      h[i] = IV[i];
    h[0] ^= 0x01010000ULL ^ (uint64_t)out_len;
    t[0] = 0;
    t[1] = 0;
    buf_len = 0;
  }

  void compress(const uint8_t blk[128], bool last) {
    static const uint64_t IV[8] = {
        0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL,
        0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
        0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL,
        0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL};
    static const uint8_t SIGMA[12][16] = {
        {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
        {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
        {11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4},
        {7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
        {9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13},
        {2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
        {12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11},
        {13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
        {6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5},
        {10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0},
        {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
        {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3}};

    uint64_t m[16];
    for (int i = 0; i < 16; i++)
      m[i] = load64le(blk + i * 8);

    uint64_t v[16];
    for (int i = 0; i < 8; i++) {
      v[i] = h[i];
      v[i + 8] = IV[i];
    }
    v[12] ^= t[0];
    v[13] ^= t[1];
    if (last)
      v[14] = ~v[14];

    for (int r = 0; r < 12; r++) {
      const uint8_t *s = SIGMA[r];
      g_mix(v[0], v[4], v[8], v[12], m[s[0]], m[s[1]]);
      g_mix(v[1], v[5], v[9], v[13], m[s[2]], m[s[3]]);
      g_mix(v[2], v[6], v[10], v[14], m[s[4]], m[s[5]]);
      g_mix(v[3], v[7], v[11], v[15], m[s[6]], m[s[7]]);
      g_mix(v[0], v[5], v[10], v[15], m[s[8]], m[s[9]]);
      g_mix(v[1], v[6], v[11], v[12], m[s[10]], m[s[11]]);
      g_mix(v[2], v[7], v[8], v[13], m[s[12]], m[s[13]]);
      g_mix(v[3], v[4], v[9], v[14], m[s[14]], m[s[15]]);
    }

    for (int i = 0; i < 8; i++)
      h[i] ^= v[i] ^ v[i + 8];
  }

  void update(const uint8_t *data, size_t len) {
    while (len > 0) {
      if (buf_len == 128) {
        t[0] += 128;
        if (t[0] < 128)
          t[1]++;
        compress(buf, false);
        buf_len = 0;
      }
      size_t take = 128 - buf_len;
      if (take > len)
        take = len;
      memcpy(buf + buf_len, data, take);
      buf_len += take;
      data += take;
      len -= take;
    }
  }

  void finalize(uint8_t *out) {
    t[0] += (uint64_t)buf_len;
    if (t[0] < (uint64_t)buf_len)
      t[1]++;
    if (buf_len < 128)
      memset(buf + buf_len, 0, 128 - buf_len);
    compress(buf, true);
    uint8_t full[64];
    for (int i = 0; i < 8; i++)
      store64le(full + i * 8, h[i]);
    memcpy(out, full, out_len);
  }
};

static inline void hash(const uint8_t *data, size_t len, uint8_t *out,
                        size_t out_len = 64) {
  Blake2b b(out_len);
  b.update(data, len);
  b.finalize(out);
}

} /* namespace fpm_blake2b */

#endif /* FPM_COMMON_BLAKE2B_H */

