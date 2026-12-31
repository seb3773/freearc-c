/* Clean built-in SREP 3.93a encoder (formats v1..v4), compress-only.
   Implements -m0..-m5, -m*o / -m*f / default Index-LZ, -l, -c, -a, -ia-, -b,
   -d, -m, -t, -hash=md5/sha1/-hash-, strict RAM limits, and safe Temp spill. */
#ifndef FREEARC_DECOMPRESS_ONLY

#ifndef _WIN32
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#define _LARGEFILE_SOURCE 1
#endif

#include <ctype.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <new>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <fcntl.h>
#include <io.h>
#include <wchar.h>
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

#include "srep_enc.h"

namespace {

enum {
  ENC_OK = 0,
  ENC_ERR = -1,
  ENC_METHOD = -2,
  ENC_MEM = -5,
  ENC_IO = -6,
  ENC_DATA = -7,
  ENC_WRITE = -11
};

static const uint32_t kBulatSig = 0x26351817u;
static const uint32_t kSrepSig = 0x50455253u;
static const uint32_t kFormatV1 = 1;
static const uint32_t kFormatV2 = 2;
static const uint32_t kFormatV3 = 3;
static const uint32_t kFormatV4 = 4;
static const uint32_t kFooterV1 = 1;
static const uint32_t kFooterSize = 24;

static const uint64_t kDefaultAutoSpoolCap = 256ull << 20;
static const uint32_t kDefaultBufSize = 8u << 20;
static const uint64_t kDefaultDictSize = 512ull << 20;
static const uint32_t kMinMatchFloor = 16;
static const uint32_t kDefaultCdcMinMatch = 32;
static const uint32_t kPrime1 = 153191u;

#if defined(__GNUC__) || defined(__clang__)
#define SREP_LIKELY(x) __builtin_expect(!!(x), 1)
#define SREP_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define SREP_PREFETCH(p) __builtin_prefetch((const void *)(p))
#else
#define SREP_LIKELY(x) (x)
#define SREP_UNLIKELY(x) (x)
#define SREP_PREFETCH(p) ((void)(p))
#endif

static inline void st32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t ld32(const uint8_t *p) {
#if defined(FREEARC_INTEL_BYTE_ORDER) || \
    (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
  uint32_t v;
  memcpy(&v, p, sizeof(v));
  return v;
#else
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
#endif
}

static inline uint32_t rotl32(uint32_t x, unsigned n) {
  return (x << n) | (x >> (32u - n));
}

static inline uint64_t rotl64(uint64_t x, unsigned n) {
  return (x << n) | (x >> (64u - n));
}

static uint64_t clamp_ram(uint64_t limit) {
  uint64_t hard = (uint64_t)SIZE_MAX / 2;
  return limit > hard ? hard : limit;
}

static unsigned log2_pow2(uint64_t v) {
  unsigned r = 0;
  while (v > 1) {
    v >>= 1;
    r++;
  }
  return r;
}

static uint64_t roundup_pow2(uint64_t n) {
  if (n == 0)
    return 0;
  if (n == 1)
    return 1;
  uint64_t r = 1;
  while (r < n) {
    if (r > (UINT64_MAX >> 1))
      return 0;
    r <<= 1;
  }
  return r;
}

static uint32_t rounddown_pow2_u32(uint32_t n) {
  if (n <= 1)
    return 1;
  uint32_t r = 1;
  while ((r << 1) != 0 && (r << 1) <= n)
    r <<= 1;
  return r;
}

static uint64_t roundup_mult(uint64_t n, uint64_t m) {
  if (m == 0)
    return n;
  uint64_t rem = n % m;
  if (rem == 0)
    return n;
  uint64_t add = m - rem;
  return (n > UINT64_MAX - add) ? UINT64_MAX : (n + add);
}

static int parse_size_tok(const char *s, char default_unit, uint64_t *out) {
  if (!s || !isdigit((unsigned char)s[0]))
    return -1;
  uint64_t val = 0;
  const char *p = s;
  while (*p && isdigit((unsigned char)*p)) {
    uint64_t d = (uint64_t)(*p - '0');
    if (val > (UINT64_MAX - d) / 10)
      return -1;
    val = val * 10 + d;
    p++;
  }
  char unit = *p ? (char)tolower((unsigned char)*p) : (char)tolower((unsigned char)default_unit);
  if (*p) {
    p++;
    if (*p && tolower((unsigned char)*p) == 'b')
      p++;
    if (*p != '\0')
      return -1;
  }
  uint64_t mul = 1;
  if (unit == 'k')
    mul = 1ull << 10;
  else if (unit == 'm')
    mul = 1ull << 20;
  else if (unit == 'g')
    mul = 1ull << 30;
  else if (unit != 'b')
    return -1;
  if (val > UINT64_MAX / mul)
    return -1;
  *out = val * mul;
  return 0;
}

static int parse_mem_opt(const char *s, char default_unit, uint64_t *out) {
  if (!s || !s[0])
    return -1;
  if (parse_size_tok(s, default_unit, out) == 0)
    return 0;
  /* Accept percentage forms (e.g. mem75%, mem75%-600mb) as non-fatal hints. */
  const char *p = s;
  if (!isdigit((unsigned char)*p))
    return -1;
  uint64_t pct = 0;
  while (isdigit((unsigned char)*p)) {
    pct = pct * 10 + (uint64_t)(*p - '0');
    p++;
  }
  if (*p != '%' && *p != 'p' && *p != 'P')
    return -1;
  p++;
  uint64_t minus = 0;
  if (*p == '-') {
    p++;
    if (parse_size_tok(p, default_unit, &minus) != 0)
      return -1;
  } else if (*p != '\0') {
    return -1;
  }
  (void)pct;
  (void)minus;
  *out = kDefaultAutoSpoolCap;
  return 0;
}

static bool eq_nocase(const char *a, const char *b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
      return false;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

/* =========================== Compact Crypto / Checksums =========================== */

static void md5_compute(const void *data, size_t len, uint8_t out[16]) {
  uint32_t h0 = 0x67452301u, h1 = 0xefcdab89u, h2 = 0x98badcfeu, h3 = 0x10325476u;
  const uint8_t *msg = (const uint8_t *)data;
  uint64_t bitlen = (uint64_t)len * 8ull;
  uint8_t blk[64];
  size_t full_blocks = len / 64;
  size_t tail = len % 64;
  size_t total_blocks = full_blocks + ((tail + 9 <= 64) ? 1 : 2);

#define MD5_STEP(F, a, b, c, d, x, s, ac) \
  do {                                    \
    (a) += F((b), (c), (d)) + (x) + (ac); \
    (a) = rotl32((a), (s));               \
    (a) += (b);                           \
  } while (0)
#define MD5_F(x, y, z) (((x) & (y)) | ((~(x)) & (z)))
#define MD5_G(x, y, z) (((x) & (z)) | ((y) & (~(z))))
#define MD5_H(x, y, z) ((x) ^ (y) ^ (z))
#define MD5_I(x, y, z) ((y) ^ ((x) | (~(z))))

  for (size_t b = 0; b < total_blocks; b++) {
    const uint8_t *src = NULL;
    if (SREP_LIKELY(b < full_blocks)) {
      src = msg + b * 64;
    } else {
      memset(blk, 0, sizeof(blk));
      if (b == full_blocks) {
        if (tail)
          memcpy(blk, msg + full_blocks * 64, tail);
        blk[tail] = 0x80u;
      }
      if (b + 1 == total_blocks) {
        st32(blk + 56, (uint32_t)bitlen);
        st32(blk + 60, (uint32_t)(bitlen >> 32));
      }
      src = blk;
    }
    const uint32_t m0 = ld32(src + 0), m1 = ld32(src + 4), m2 = ld32(src + 8), m3 = ld32(src + 12);
    const uint32_t m4 = ld32(src + 16), m5 = ld32(src + 20), m6 = ld32(src + 24), m7 = ld32(src + 28);
    const uint32_t m8 = ld32(src + 32), m9 = ld32(src + 36), m10 = ld32(src + 40), m11 = ld32(src + 44);
    const uint32_t m12 = ld32(src + 48), m13 = ld32(src + 52), m14 = ld32(src + 56), m15 = ld32(src + 60);

    uint32_t A = h0, B = h1, C = h2, D = h3;
    MD5_STEP(MD5_F, A, B, C, D, m0, 7, 0xd76aa478u);
    MD5_STEP(MD5_F, D, A, B, C, m1, 12, 0xe8c7b756u);
    MD5_STEP(MD5_F, C, D, A, B, m2, 17, 0x242070dbu);
    MD5_STEP(MD5_F, B, C, D, A, m3, 22, 0xc1bdceeeu);
    MD5_STEP(MD5_F, A, B, C, D, m4, 7, 0xf57c0fafu);
    MD5_STEP(MD5_F, D, A, B, C, m5, 12, 0x4787c62au);
    MD5_STEP(MD5_F, C, D, A, B, m6, 17, 0xa8304613u);
    MD5_STEP(MD5_F, B, C, D, A, m7, 22, 0xfd469501u);
    MD5_STEP(MD5_F, A, B, C, D, m8, 7, 0x698098d8u);
    MD5_STEP(MD5_F, D, A, B, C, m9, 12, 0x8b44f7afu);
    MD5_STEP(MD5_F, C, D, A, B, m10, 17, 0xffff5bb1u);
    MD5_STEP(MD5_F, B, C, D, A, m11, 22, 0x895cd7beu);
    MD5_STEP(MD5_F, A, B, C, D, m12, 7, 0x6b901122u);
    MD5_STEP(MD5_F, D, A, B, C, m13, 12, 0xfd987193u);
    MD5_STEP(MD5_F, C, D, A, B, m14, 17, 0xa679438eu);
    MD5_STEP(MD5_F, B, C, D, A, m15, 22, 0x49b40821u);

    MD5_STEP(MD5_G, A, B, C, D, m1, 5, 0xf61e2562u);
    MD5_STEP(MD5_G, D, A, B, C, m6, 9, 0xc040b340u);
    MD5_STEP(MD5_G, C, D, A, B, m11, 14, 0x265e5a51u);
    MD5_STEP(MD5_G, B, C, D, A, m0, 20, 0xe9b6c7aau);
    MD5_STEP(MD5_G, A, B, C, D, m5, 5, 0xd62f105du);
    MD5_STEP(MD5_G, D, A, B, C, m10, 9, 0x02441453u);
    MD5_STEP(MD5_G, C, D, A, B, m15, 14, 0xd8a1e681u);
    MD5_STEP(MD5_G, B, C, D, A, m4, 20, 0xe7d3fbc8u);
    MD5_STEP(MD5_G, A, B, C, D, m9, 5, 0x21e1cde6u);
    MD5_STEP(MD5_G, D, A, B, C, m14, 9, 0xc33707d6u);
    MD5_STEP(MD5_G, C, D, A, B, m3, 14, 0xf4d50d87u);
    MD5_STEP(MD5_G, B, C, D, A, m8, 20, 0x455a14edu);
    MD5_STEP(MD5_G, A, B, C, D, m13, 5, 0xa9e3e905u);
    MD5_STEP(MD5_G, D, A, B, C, m2, 9, 0xfcefa3f8u);
    MD5_STEP(MD5_G, C, D, A, B, m7, 14, 0x676f02d9u);
    MD5_STEP(MD5_G, B, C, D, A, m12, 20, 0x8d2a4c8au);

    MD5_STEP(MD5_H, A, B, C, D, m5, 4, 0xfffa3942u);
    MD5_STEP(MD5_H, D, A, B, C, m8, 11, 0x8771f681u);
    MD5_STEP(MD5_H, C, D, A, B, m11, 16, 0x6d9d6122u);
    MD5_STEP(MD5_H, B, C, D, A, m14, 23, 0xfde5380cu);
    MD5_STEP(MD5_H, A, B, C, D, m1, 4, 0xa4beea44u);
    MD5_STEP(MD5_H, D, A, B, C, m4, 11, 0x4bdecfa9u);
    MD5_STEP(MD5_H, C, D, A, B, m7, 16, 0xf6bb4b60u);
    MD5_STEP(MD5_H, B, C, D, A, m10, 23, 0xbebfbc70u);
    MD5_STEP(MD5_H, A, B, C, D, m13, 4, 0x289b7ec6u);
    MD5_STEP(MD5_H, D, A, B, C, m0, 11, 0xeaa127fau);
    MD5_STEP(MD5_H, C, D, A, B, m3, 16, 0xd4ef3085u);
    MD5_STEP(MD5_H, B, C, D, A, m6, 23, 0x04881d05u);
    MD5_STEP(MD5_H, A, B, C, D, m9, 4, 0xd9d4d039u);
    MD5_STEP(MD5_H, D, A, B, C, m12, 11, 0xe6db99e5u);
    MD5_STEP(MD5_H, C, D, A, B, m15, 16, 0x1fa27cf8u);
    MD5_STEP(MD5_H, B, C, D, A, m2, 23, 0xc4ac5665u);

    MD5_STEP(MD5_I, A, B, C, D, m0, 6, 0xf4292244u);
    MD5_STEP(MD5_I, D, A, B, C, m7, 10, 0x432aff97u);
    MD5_STEP(MD5_I, C, D, A, B, m14, 15, 0xab9423a7u);
    MD5_STEP(MD5_I, B, C, D, A, m5, 21, 0xfc93a039u);
    MD5_STEP(MD5_I, A, B, C, D, m12, 6, 0x655b59c3u);
    MD5_STEP(MD5_I, D, A, B, C, m3, 10, 0x8f0ccc92u);
    MD5_STEP(MD5_I, C, D, A, B, m10, 15, 0xffeff47du);
    MD5_STEP(MD5_I, B, C, D, A, m1, 21, 0x85845dd1u);
    MD5_STEP(MD5_I, A, B, C, D, m8, 6, 0x6fa87e4fu);
    MD5_STEP(MD5_I, D, A, B, C, m15, 10, 0xfe2ce6e0u);
    MD5_STEP(MD5_I, C, D, A, B, m6, 15, 0xa3014314u);
    MD5_STEP(MD5_I, B, C, D, A, m13, 21, 0x4e0811a1u);
    MD5_STEP(MD5_I, A, B, C, D, m4, 6, 0xf7537e82u);
    MD5_STEP(MD5_I, D, A, B, C, m11, 10, 0xbd3af235u);
    MD5_STEP(MD5_I, C, D, A, B, m2, 15, 0x2ad7d2bbu);
    MD5_STEP(MD5_I, B, C, D, A, m9, 21, 0xeb86d391u);

    h0 += A;
    h1 += B;
    h2 += C;
    h3 += D;
  }

#undef MD5_STEP
#undef MD5_F
#undef MD5_G
#undef MD5_H
#undef MD5_I

  st32(out + 0, h0);
  st32(out + 4, h1);
  st32(out + 8, h2);
  st32(out + 12, h3);
}

static void sha1_compute_20(const void *data, size_t len, uint8_t out[20]) {
  uint32_t h0 = 0x67452301u, h1 = 0xefcdab89u, h2 = 0x98badcfeu, h3 = 0x10325476u, h4 = 0xc3d2e1f0u;
  const uint8_t *msg = (const uint8_t *)data;
  uint64_t bitlen = (uint64_t)len * 8ull;
  uint8_t blk[64];
  size_t full = len / 64;
  size_t tail = len % 64;
  size_t total = full + ((tail + 9 <= 64) ? 1 : 2);
  for (size_t b = 0; b < total; b++) {
    const uint8_t *src = NULL;
    if (b < full) {
      src = msg + b * 64;
    } else {
      memset(blk, 0, sizeof(blk));
      if (b == full) {
        if (tail)
          memcpy(blk, msg + full * 64, tail);
        blk[tail] = 0x80u;
      }
      if (b + 1 == total) {
        for (int k = 0; k < 8; k++)
          blk[56 + k] = (uint8_t)(bitlen >> ((7 - k) * 8));
      }
      src = blk;
    }
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
      const uint8_t *q = src + i * 4;
      w[i] = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) | q[3];
    }
    for (int i = 16; i < 80; i++)
      w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h0, b0 = h1, c = h2, d = h3, e = h4;
    for (int i = 0; i < 80; i++) {
      uint32_t f, k;
      if (i < 20) {
        f = (b0 & c) | ((~b0) & d);
        k = 0x5a827999u;
      } else if (i < 40) {
        f = b0 ^ c ^ d;
        k = 0x6ed9eba1u;
      } else if (i < 60) {
        f = (b0 & c) | (b0 & d) | (c & d);
        k = 0x8f1bbcdcu;
      } else {
        f = b0 ^ c ^ d;
        k = 0xca62c1d6u;
      }
      uint32_t tmp = rotl32(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rotl32(b0, 30);
      b0 = a;
      a = tmp;
    }
    h0 += a;
    h1 += b0;
    h2 += c;
    h3 += d;
    h4 += e;
  }
  uint32_t hs[5] = {h0, h1, h2, h3, h4};
  for (int i = 0; i < 5; i++) {
    out[i * 4 + 0] = (uint8_t)(hs[i] >> 24);
    out[i * 4 + 1] = (uint8_t)(hs[i] >> 16);
    out[i * 4 + 2] = (uint8_t)(hs[i] >> 8);
    out[i * 4 + 3] = (uint8_t)(hs[i]);
  }
}

/* SipHash-2-4 (64-bit) used for keyed internal chunk collision protection in -m1..-m3 */
static inline uint64_t ld64(const uint8_t *p) {
#if defined(FREEARC_INTEL_BYTE_ORDER) || \
    (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
  uint64_t v;
  memcpy(&v, p, sizeof(v));
  return v;
#else
  return (uint64_t)ld32(p) | ((uint64_t)ld32(p + 4) << 32);
#endif
}

#define SIPROUND            \
  do {                      \
    v0 += v1;               \
    v1 = rotl64(v1, 13);    \
    v1 ^= v0;               \
    v0 = rotl64(v0, 32);    \
    v2 += v3;               \
    v3 = rotl64(v3, 16);    \
    v3 ^= v2;               \
    v0 += v3;               \
    v3 = rotl64(v3, 21);    \
    v3 ^= v0;               \
    v2 += v1;               \
    v1 = rotl64(v1, 17);    \
    v1 ^= v2;               \
    v2 = rotl64(v2, 32);    \
  } while (0)

static uint64_t siphash24(uint64_t k0, uint64_t k1, const void *data, size_t len) {
  const uint8_t *in = (const uint8_t *)data;
  uint64_t v0 = 0x736f6d6570736575ULL ^ k0;
  uint64_t v1 = 0x646f72616e646f6dULL ^ k1;
  uint64_t v2 = 0x6c7967656e657261ULL ^ k0;
  uint64_t v3 = 0x7465646279746573ULL ^ k1;
  uint64_t b = ((uint64_t)len) << 56;
  const uint8_t *end = in + (len & ~((size_t)7));
  for (; in != end; in += 8) {
    uint64_t m = ld64(in);
    v3 ^= m;
    SIPROUND;
    SIPROUND;
    v0 ^= m;
  }
  switch (len & 7) {
  case 7: b |= ((uint64_t)in[6]) << 48; /* fallthrough */
  case 6: b |= ((uint64_t)in[5]) << 40; /* fallthrough */
  case 5: b |= ((uint64_t)in[4]) << 32; /* fallthrough */
  case 4: b |= ((uint64_t)in[3]) << 24; /* fallthrough */
  case 3: b |= ((uint64_t)in[2]) << 16; /* fallthrough */
  case 2: b |= ((uint64_t)in[1]) << 8;  /* fallthrough */
  case 1: b |= ((uint64_t)in[0]);       /* fallthrough */
  case 0: break;
  }
  v3 ^= b;
  SIPROUND;
  SIPROUND;
  v0 ^= b;
  v2 ^= 0xff;
  SIPROUND;
  SIPROUND;
  SIPROUND;
  SIPROUND;
  return v0 ^ v1 ^ v2 ^ v3;
}

static void fill_random_bytes(void *dst, size_t n) {
  uint8_t *out = (uint8_t *)dst;
  size_t filled = 0;
  uint64_t entropy = (uint64_t)time(NULL) ^ ((uint64_t)(uintptr_t)out << 17) ^ 0x9e3779b97f4a7c15ULL;
#if defined(_WIN32)
  typedef LONG (WINAPI *PFN_BCryptGenRandom)(HANDLE, PUCHAR, ULONG, ULONG);
  static PFN_BCryptGenRandom pBCryptGenRandom = NULL;
  static volatile LONG bcrypt_state = 0;
  if (__atomic_load_n(&bcrypt_state, __ATOMIC_ACQUIRE) != 2L) {
    for (;;) {
      LONG expected = 0L;
      if (__atomic_compare_exchange_n(&bcrypt_state, &expected, 1L, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        HMODULE h = LoadLibraryW(L"bcrypt.dll");
        PFN_BCryptGenRandom fn = h ? (PFN_BCryptGenRandom)GetProcAddress(h, "BCryptGenRandom") : NULL;
        __atomic_store_n(&pBCryptGenRandom, fn, __ATOMIC_RELAXED);
        __atomic_store_n(&bcrypt_state, 2L, __ATOMIC_RELEASE);
        break;
      }
      if (__atomic_load_n(&bcrypt_state, __ATOMIC_ACQUIRE) == 2L)
        break;
      Sleep(0);
    }
  }
  PFN_BCryptGenRandom fn = __atomic_load_n(&pBCryptGenRandom, __ATOMIC_RELAXED);
  if (fn && fn(NULL, (PUCHAR)out, (ULONG)n, 0x00000002UL) == 0) {
    filled = n;
  } else {
    LARGE_INTEGER qpc;
    if (QueryPerformanceCounter(&qpc))
      entropy ^= (uint64_t)qpc.QuadPart;
    entropy ^= ((uint64_t)GetCurrentProcessId() << 32) ^ (uint64_t)GetTickCount64();
  }
#else
  FILE *ur = fopen("/dev/urandom", "rb");
  if (ur) {
    filled = fread(out, 1, n, ur);
    fclose(ur);
  }
  entropy ^= (uint64_t)getpid() << 24;
#endif
  for (size_t i = filled; i < n; i++) {
    entropy ^= entropy >> 12;
    entropy ^= entropy << 25;
    entropy ^= entropy >> 27;
    entropy *= 0x2545F4914F6CDD1DULL;
    out[i] = (uint8_t)(entropy >> 56);
  }
}

struct ChunkDigest {
  uint8_t bytes[20];
};

struct KeyedDigest {
  uint64_t k[6];
  void init() { fill_random_bytes(k, sizeof(k)); }

  static inline void mum64(uint64_t a, uint64_t b, uint64_t &lo, uint64_t &hi) {
#if defined(__SIZEOF_INT128__)
    unsigned __int128 r = (unsigned __int128)a * (unsigned __int128)b;
    lo = (uint64_t)r;
    hi = (uint64_t)(r >> 64);
#else
    uint64_t al = (uint32_t)a, ah = a >> 32;
    uint64_t bl = (uint32_t)b, bh = b >> 32;
    uint64_t p00 = al * bl;
    uint64_t p01 = al * bh;
    uint64_t p10 = ah * bl;
    uint64_t p11 = ah * bh;
    uint64_t mid = (p00 >> 32) + (uint32_t)p01 + (uint32_t)p10;
    lo = (p00 & 0xffffffffull) | (mid << 32);
    hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
#endif
  }

  /* Single-pass keyed 160-bit hash (purely RAM-internal for HashTable; never serialized). */
  inline uint64_t hash_core(const void *ptr, size_t len, uint64_t &h0, uint64_t &h1,
                            uint32_t &h2) const {
    const uint8_t *p = (const uint8_t *)ptr;
    uint64_t v0 = 0x736f6d6570736575ULL ^ k[0] ^ (uint64_t)len;
    uint64_t v1 = 0x646f72616e646f6dULL ^ k[1];
    uint64_t v2 = 0x6c7967656e657261ULL ^ k[2];
    uint64_t v3 = 0x7465646279746573ULL ^ k[3];
    size_t rem = len;
    while (rem >= 32) {
      uint64_t a0 = ld64(p + 0) ^ k[0];
      uint64_t a1 = ld64(p + 8) ^ k[1];
      uint64_t b0 = ld64(p + 16) ^ k[2];
      uint64_t b1 = ld64(p + 24) ^ k[3];
      uint64_t lo0, hi0, lo1, hi1;
      mum64(a0 ^ v0, a1 ^ v1, lo0, hi0);
      mum64(b0 ^ v2, b1 ^ v3, lo1, hi1);
      v0 = (v0 ^ lo0 ^ b0) + hi1;
      v1 = rotl64(v1, 29) ^ hi0 ^ a0;
      v2 = (v2 ^ lo1 ^ a1) + hi0;
      v3 = rotl64(v3, 31) ^ hi1 ^ b1;
      p += 32;
      rem -= 32;
    }
    while (rem >= 8) {
      uint64_t m = ld64(p);
      v3 ^= m;
      uint64_t lo, hi;
      mum64(v0 ^ m, v1 ^ k[4], lo, hi);
      v0 = (v0 ^ lo) + hi;
      v1 = rotl64(v1, 23) ^ hi ^ m;
      v2 += lo;
      p += 8;
      rem -= 8;
    }
    uint64_t b = ((uint64_t)len) << 56;
    switch (rem) {
    case 7: b |= ((uint64_t)p[6]) << 48; /* fallthrough */
    case 6: b |= ((uint64_t)p[5]) << 40; /* fallthrough */
    case 5: b |= ((uint64_t)p[4]) << 32; /* fallthrough */
    case 4: b |= ((uint64_t)p[3]) << 24; /* fallthrough */
    case 3: b |= ((uint64_t)p[2]) << 16; /* fallthrough */
    case 2: b |= ((uint64_t)p[1]) << 8;  /* fallthrough */
    case 1: b |= ((uint64_t)p[0]);       /* fallthrough */
    case 0: break;
    }
    v3 ^= b;
    v0 ^= k[4];
    v1 ^= k[5];
    SIPROUND;
    SIPROUND;
    v0 ^= b;
    v2 ^= 0xff;
    SIPROUND;
    SIPROUND;
    h0 = v0 ^ v2;
    v1 ^= 0xdd;
    SIPROUND;
    SIPROUND;
    h1 = v1 ^ v3;
    h2 = (uint32_t)((v0 ^ v1 ^ v2 ^ v3) >> 17);
    return h0 ^ rotl64((uint64_t)h2, 23);
  }

  void compute_digest(const void *ptr, size_t len, ChunkDigest *out) const {
    uint64_t h0, h1;
    uint32_t h2;
    hash_core(ptr, len, h0, h1, h2);
    memcpy(out->bytes, &h0, 8);
    memcpy(out->bytes + 8, &h1, 8);
    memcpy(out->bytes + 16, &h2, 4);
  }
  void compute_cdc(const void *ptr, size_t len, ChunkDigest *dig_out, uint64_t *idx_out) const {
    uint64_t h0, h1;
    uint32_t h2;
    *idx_out = hash_core(ptr, len, h0, h1, h2);
    memcpy(dig_out->bytes, &h0, 8);
    memcpy(dig_out->bytes + 8, &h1, 8);
    memcpy(dig_out->bytes + 16, &h2, 4);
  }
};

/* =========================== Temp File & Input Spool =========================== */

struct EncTmp {
  FILE *fp;
#if defined(_WIN32)
  wchar_t *wpath;
#endif
  EncTmp() : fp(NULL)
#if defined(_WIN32)
    , wpath(NULL)
#endif
  {}
  EncTmp(const EncTmp &) = delete;
  EncTmp &operator=(const EncTmp &) = delete;
  void close() {
    if (fp) {
      fclose(fp);
      fp = NULL;
    }
#if defined(_WIN32)
    if (wpath) {
      DeleteFileW(wpath);
      free(wpath);
      wpath = NULL;
    }
#endif
  }
  ~EncTmp() { close(); }
};

static int seek64(FILE *f, uint64_t off) {
#if defined(_WIN32)
  if (_fseeki64(f, (__int64)off, SEEK_SET) != 0)
    return ENC_IO;
#else
  if (fseeko(f, (off_t)off, SEEK_SET) != 0)
    return ENC_IO;
#endif
  return ENC_OK;
}

static int write_all_fp(FILE *f, const uint8_t *p, uint64_t n) {
  while (n) {
    size_t c = n > (1u << 20) ? (size_t)(1u << 20) : (size_t)n;
    if (fwrite(p, 1, c, f) != c)
      return ENC_IO;
    p += c;
    n -= c;
  }
  return ENC_OK;
}

static int read_all_fp(FILE *f, uint8_t *p, uint64_t n) {
  while (n) {
    size_t c = n > (1u << 20) ? (size_t)(1u << 20) : (size_t)n;
    if (fread(p, 1, c, f) != c)
      return ENC_IO;
    p += c;
    n -= c;
  }
  return ENC_OK;
}

static int tmp_open(EncTmp *t, const char *dir) {
  t->close();
#if defined(_WIN32)
  wchar_t wdir[MAX_PATH];
  wchar_t wpath[MAX_PATH];
  if (dir && dir[0]) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dir, -1, wdir, MAX_PATH);
    if (n <= 0)
      n = MultiByteToWideChar(CP_ACP, 0, dir, -1, wdir, MAX_PATH);
    if (n <= 0)
      return ENC_IO;
  } else {
    DWORD wlen = GetTempPathW(MAX_PATH, wdir);
    if (wlen == 0 || wlen >= MAX_PATH)
      return ENC_IO;
  }
  if (!GetTempFileNameW(wdir, L"sre", 0, wpath))
    return ENC_IO;
  HANDLE h = CreateFileW(wpath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE,
                         NULL, OPEN_EXISTING,
                         FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    DeleteFileW(wpath);
    return ENC_IO;
  }
  int fd = _open_osfhandle((intptr_t)h, _O_RDWR | _O_BINARY);
  if (fd < 0) {
    CloseHandle(h);
    return ENC_IO;
  }
  t->fp = _fdopen(fd, "w+b");
  if (!t->fp) {
    _close(fd);
    return ENC_IO;
  }
  size_t chars = wcslen(wpath) + 1;
  t->wpath = (wchar_t *)malloc(chars * sizeof(wchar_t));
  if (!t->wpath) {
    fclose(t->fp);
    t->fp = NULL;
    return ENC_MEM;
  }
  memcpy(t->wpath, wpath, chars * sizeof(wchar_t));
  return ENC_OK;
#else
  char tmpl[1024];
  const char *env = getenv("TMPDIR");
  const char *d = (dir && dir[0]) ? dir : (env && env[0] ? env : "/tmp");
  if (strlen(d) > 900)
    d = "/tmp";
  snprintf(tmpl, sizeof tmpl, "%s/srepencXXXXXX", d);
  int fd = mkstemp(tmpl);
  if (fd < 0 && !(dir && dir[0]) && env && env[0]) {
    snprintf(tmpl, sizeof tmpl, "/tmp/srepencXXXXXX");
    fd = mkstemp(tmpl);
  }
  if (fd < 0)
    return ENC_IO;
  unlink(tmpl);
  t->fp = fdopen(fd, "w+b");
  if (!t->fp) {
    close(fd);
    return ENC_IO;
  }
  return ENC_OK;
#endif
}

struct InputSpool {
  uint8_t *mem;
  size_t len;
  size_t cap;
  uint64_t size;
  EncTmp file;
  bool on_file;
  const char *temp_dir;
#if defined(_WIN32)
  CRITICAL_SECTION fp_mu;
#else
  pthread_mutex_t fp_mu;
#endif

  InputSpool() : mem(NULL), len(0), cap(0), size(0), on_file(false), temp_dir(NULL) {
#if defined(_WIN32)
    InitializeCriticalSection(&fp_mu);
#else
    pthread_mutex_init(&fp_mu, NULL);
#endif
  }
  ~InputSpool() {
    if (mem) {
      free(mem);
      mem = NULL;
    }
#if defined(_WIN32)
    DeleteCriticalSection(&fp_mu);
#else
    pthread_mutex_destroy(&fp_mu);
#endif
  }

  int spill_to_file() {
    if (on_file)
      return ENC_OK;
    int rc = tmp_open(&file, temp_dir);
    if (rc)
      return rc;
    if (len) {
      rc = write_all_fp(file.fp, mem, (uint64_t)len);
      if (rc)
        return rc;
    }
    free(mem);
    mem = NULL;
    len = 0;
    cap = 0;
    on_file = true;
    return ENC_OK;
  }

  int append(const uint8_t *data, size_t n, uint64_t ram_cap) {
    if (size > UINT64_MAX - n)
      return ENC_MEM;
    if (!on_file && (size + n > ram_cap)) {
      int rc = spill_to_file();
      if (rc)
        return rc;
    }
    if (on_file) {
      int rc = write_all_fp(file.fp, data, (uint64_t)n);
      if (rc)
        return rc;
    } else {
      size_t need = len + n;
      if (need > cap) {
        size_t ncap = cap ? cap : 65536;
        while (ncap < need) {
          if (ncap > (SIZE_MAX / 2))
            ncap = need;
          else
            ncap *= 2;
        }
        if ((uint64_t)ncap > ram_cap)
          ncap = (size_t)std::max<uint64_t>(need, ram_cap);
        uint8_t *np = (uint8_t *)realloc(mem, ncap ? ncap : 1);
        if (!np) {
          int rc = spill_to_file();
          if (rc)
            return rc;
          rc = write_all_fp(file.fp, data, (uint64_t)n);
          if (rc)
            return rc;
          size += n;
          return ENC_OK;
        }
        mem = np;
        cap = ncap;
      }
      if (n)
        memcpy(mem + len, data, n);
      len += n;
    }
    size += n;
    return ENC_OK;
  }

  int finish_write() {
    if (on_file) {
      if (fflush(file.fp) != 0)
        return ENC_IO;
      return seek64(file.fp, 0);
    }
    return ENC_OK;
  }

  int read_at(uint64_t off, void *dst, size_t n) {
    if (n == 0)
      return ENC_OK;
    if (off > size || (uint64_t)n > size - off)
      return ENC_IO;
    if (!on_file) {
      memcpy(dst, mem + off, n);
      return ENC_OK;
    }
#if defined(_WIN32)
    EnterCriticalSection(&fp_mu);
#else
    pthread_mutex_lock(&fp_mu);
#endif
    int rc = seek64(file.fp, off);
    if (rc == ENC_OK)
      rc = read_all_fp(file.fp, (uint8_t *)dst, (uint64_t)n);
#if defined(_WIN32)
    LeaveCriticalSection(&fp_mu);
#else
    pthread_mutex_unlock(&fp_mu);
#endif
    return rc;
  }
};

static int emit_cb(SrepEncCallback *cb, void *aux, const void *buf, size_t len) {
  const uint8_t *p = (const uint8_t *)buf;
  while (len) {
    int c = len > (1u << 20) ? (int)(1u << 20) : (int)len;
    int w = cb("write", (void *)p, c, aux);
    if (w != c)
      return w < 0 ? w : ENC_WRITE;
    p += c;
    len -= (size_t)c;
  }
  return ENC_OK;
}

/* =========================== Method Parser & Options =========================== */

enum HashKind {
  HASH_NONE = 0,
  HASH_MD5 = 1,
  HASH_SHA1 = 2,
  HASH_SIPHASH = 3
};

struct SrepParams {
  int method;           /* 0..5 */
  bool index_lz;        /* v4 */
  bool future_lz;       /* v3 */
  bool io_lz;           /* v1 / v2 */
  uint32_t L;
  uint32_t min_match;
  uint32_t dict_min_match;
  uint32_t dict_chunk;
  uint64_t dictsize;
  bool dict_explicit;
  uint64_t dict_hashsize;
  uint32_t bufsize;
  uint32_t accel;
  uint32_t accelerator;
  int io_accelerator;
  uint32_t maximum_save;
  uint64_t vm_mem_hint;
  HashKind hash_kind;
  int threads;
};

static uint32_t clamp_accelerator(uint32_t a) {
  static const uint32_t table[] = {0, 1, 2, 4, 8, 16, 32, 64};
  uint32_t best = 0;
  for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
    if (table[i] <= a)
      best = table[i];
  }
  return best;
}

static bool has_prefix_nc(const char *s, const char *p) {
  while (*p) {
    if (tolower((unsigned char)*s) != tolower((unsigned char)*p))
      return false;
    s++;
    p++;
  }
  return true;
}

static int parse_params(const char *method_str, SrepParams *p) {
  p->method = 3;
  p->index_lz = true;
  p->future_lz = false;
  p->io_lz = false;
  p->L = 0;
  p->min_match = 0;
  p->dict_min_match = 0;
  p->dict_chunk = 0;
  p->dictsize = 0;
  p->dict_explicit = false;
  p->dict_hashsize = 0;
  p->bufsize = kDefaultBufSize;
  p->accel = 9000;
  p->accelerator = 9000;
  p->io_accelerator = 1;
  p->maximum_save = (uint32_t)-1;
  p->vm_mem_hint = 0;
  p->hash_kind = HASH_MD5;
  p->threads = 0;

  const char *cur = "";
  if (method_str && method_str[0]) {
    if (!has_prefix_nc(method_str, "srep"))
      return ENC_METHOD;
    cur = method_str + 4;
    if (*cur != '\0' && *cur != ':')
      return ENC_METHOD;
    if (*cur == ':')
      cur++;
  }

  while (*cur) {
    const char *colon = strchr(cur, ':');
    size_t len = colon ? (size_t)(colon - cur) : strlen(cur);
    if (len >= 127)
      return ENC_METHOD;
    if (len > 0) {
      char tok[128];
      memcpy(tok, cur, len);
      tok[len] = '\0';

      if (eq_nocase(tok, "f")) {
        p->index_lz = false;
        p->future_lz = true;
        p->io_lz = false;
      } else if (has_prefix_nc(tok, "mem")) {
        uint64_t mv = 0;
        if (parse_mem_opt(tok + 3, 'm', &mv) != 0)
          return ENC_METHOD;
        p->vm_mem_hint = mv;
      } else if (eq_nocase(tok, "hash-") || eq_nocase(tok, "nomd5")) {
        p->hash_kind = HASH_NONE;
      } else if (has_prefix_nc(tok, "hash=")) {
        const char *hn = tok + 5;
        if (eq_nocase(hn, "md5"))
          p->hash_kind = HASH_MD5;
        else if (eq_nocase(hn, "sha1"))
          p->hash_kind = HASH_SHA1;
        else if (eq_nocase(hn, "siphash"))
          p->hash_kind = HASH_SIPHASH;
        else if (eq_nocase(hn, ""))
          p->hash_kind = HASH_NONE;
        else
          return ENC_METHOD;
      } else if (tolower((unsigned char)tok[0]) == 'm' &&
                 (isdigit((unsigned char)tok[1]) || tolower((unsigned char)tok[1]) == 'x')) {
        if (isdigit((unsigned char)tok[1]) && tok[1] <= '5' &&
            (tok[2] == '\0' || eq_nocase(tok + 2, "f") || eq_nocase(tok + 2, "o"))) {
          p->method = tok[1] - '0';
          if (tok[2] == '\0') {
            p->index_lz = true;
            p->future_lz = false;
            p->io_lz = false;
          } else if (tolower((unsigned char)tok[2]) == 'f') {
            p->index_lz = false;
            p->future_lz = true;
            p->io_lz = false;
          } else {
            p->index_lz = false;
            p->future_lz = false;
            p->io_lz = true;
          }
        } else if (tolower((unsigned char)tok[1]) == 'x' &&
                   (tok[2] == '\0' || eq_nocase(tok + 2, "f") || eq_nocase(tok + 2, "o"))) {
          p->method = 5;
          if (tok[2] == '\0') {
            p->index_lz = true;
            p->future_lz = false;
            p->io_lz = false;
          } else if (tolower((unsigned char)tok[2]) == 'f') {
            p->index_lz = false;
            p->future_lz = true;
            p->io_lz = false;
          } else {
            p->index_lz = false;
            p->future_lz = false;
            p->io_lz = true;
          }
        } else {
          uint64_t ms = 0;
          if (parse_size_tok(tok + 1, 'b', &ms) != 0)
            return ENC_METHOD;
          p->maximum_save = ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms;
        }
      } else if (eq_nocase(tok, "a-")) {
        p->accel = 0;
      } else if (tolower((unsigned char)tok[0]) == 'a' && isdigit((unsigned char)tok[1])) {
        char *endp = NULL;
        unsigned long a = strtoul(tok + 1, &endp, 10);
        unsigned long A = 9000;
        if (*endp == '/') {
          if (!isdigit((unsigned char)endp[1]))
            return ENC_METHOD;
          A = strtoul(endp + 1, &endp, 10);
        }
        if (*endp != '\0')
          return ENC_METHOD;
        p->accel = (uint32_t)a;
        p->accelerator = (uint32_t)A;
      } else if (eq_nocase(tok, "ia-")) {
        p->io_accelerator = -1;
      } else if (eq_nocase(tok, "ia+")) {
        p->io_accelerator = 1;
      } else if (tolower((unsigned char)tok[0]) == 'l' && isdigit((unsigned char)tok[1])) {
        uint64_t v = 0;
        if (parse_size_tok(tok + 1, 'b', &v) != 0 || v == 0 || v > (64ull << 20))
          return ENC_METHOD;
        p->min_match = (uint32_t)v;
      } else if (tolower((unsigned char)tok[0]) == 'c' && isdigit((unsigned char)tok[1])) {
        uint64_t v = 0;
        if (parse_size_tok(tok + 1, 'b', &v) != 0 || v == 0 || v > (64ull << 20))
          return ENC_METHOD;
        p->L = (uint32_t)v;
      } else if (tolower((unsigned char)tok[0]) == 'b' && isdigit((unsigned char)tok[1])) {
        uint64_t v = 0;
        if (parse_size_tok(tok + 1, 'm', &v) != 0 || v < 65536 || v > (512ull << 20))
          return ENC_METHOD;
        p->bufsize = (uint32_t)v;
      } else if (eq_nocase(tok, "d-")) {
        p->dictsize = 0;
        p->dict_explicit = true;
      } else if (eq_nocase(tok, "d+")) {
        p->dictsize = kDefaultDictSize;
        p->dict_explicit = true;
      } else if (tolower((unsigned char)tok[0]) == 'd' && tok[1] != '\0') {
        /* Support -dBYTES and -dl/-dc/-dh/-dd combinations */
        const char *sub = tok + 1;
        char c0 = (char)tolower((unsigned char)sub[0]);
        if (c0 == 'c' && isdigit((unsigned char)sub[1])) {
          uint64_t v = 0;
          if (parse_size_tok(sub + 1, 'b', &v) != 0 || v == 0 || v > UINT32_MAX)
            return ENC_METHOD;
          p->dict_chunk = (uint32_t)v;
        } else if (c0 == 'l' && isdigit((unsigned char)sub[1])) {
          uint64_t v = 0;
          if (parse_size_tok(sub + 1, 'b', &v) != 0 || v == 0 || v > UINT32_MAX)
            return ENC_METHOD;
          p->dict_min_match = (uint32_t)v;
        } else if (c0 == 'h' && isdigit((unsigned char)sub[1])) {
          uint64_t v = 0;
          if (parse_mem_opt(sub + 1, 'm', &v) != 0)
            return ENC_METHOD;
          p->dict_hashsize = v;
        } else if (c0 == 'd') {
          uint64_t v = 0;
          if (parse_mem_opt(sub + 1, 'm', &v) != 0)
            return ENC_METHOD;
          p->dictsize = v;
          p->dict_explicit = true;
        } else if (c0 == 'a' && isdigit((unsigned char)sub[1])) {
          /* -daX ignored cleanly like upstream */
        } else if (isdigit((unsigned char)sub[0])) {
          uint64_t v = 0;
          if (parse_mem_opt(sub, 'm', &v) != 0)
            return ENC_METHOD;
          p->dictsize = v;
          p->dict_explicit = true;
        } else {
          return ENC_METHOD;
        }
      } else if (tolower((unsigned char)tok[0]) == 't' && isdigit((unsigned char)tok[1])) {
        char *endp = NULL;
        unsigned long t = strtoul(tok + 1, &endp, 10);
        if (*endp != '\0' || t == 0)
          return ENC_METHOD;
        p->threads = (int)t;
      } else if (tolower((unsigned char)tok[0]) == 's' && !has_prefix_nc(tok, "slp")) {
        /* Benign -s / -sBYTES filesize hints or stats flags */
      } else if (eq_nocase(tok, "mmap") || eq_nocase(tok, "nommap") ||
                 eq_nocase(tok, "delete") ||
                 has_prefix_nc(tok, "slp") || has_prefix_nc(tok, "v") ||
                 has_prefix_nc(tok, "pc") || has_prefix_nc(tok, "rem") ||
                 has_prefix_nc(tok, "index=") || has_prefix_nc(tok, "temp=") ||
                 has_prefix_nc(tok, "vmfile=") || has_prefix_nc(tok, "vmblock=")) {
        /* Benign SREP CLI modifiers accepted silently */
      } else {
        return ENC_METHOD;
      }
    }
    if (!colon)
      break;
    cur = colon + 1;
  }

  const bool cdc = (p->method == 1 || p->method == 2);
  if (p->method == 0 && !p->dict_explicit && p->dictsize == 0)
    p->dictsize = kDefaultDictSize;
  if (cdc && p->dictsize > 0)
    return ENC_METHOD;

  if (!p->L && !p->min_match)
    p->min_match = cdc ? 4096u : 512u;
  if (!p->L) {
    if (cdc) {
      p->L = p->min_match;
      p->min_match = 0;
    } else if (p->method == 5) {
      uint32_t mm = p->min_match + 1u;
      p->L = rounddown_pow2_u32(mm) / 2u;
    } else {
      p->L = p->min_match;
    }
  }
  if (!p->min_match)
    p->min_match = cdc ? kDefaultCdcMinMatch : p->L;
  if (p->L < 16)
    p->L = 16;
  if (!cdc) {
    p->L = rounddown_pow2_u32(p->L);
    if (p->L < 16)
      p->L = 16;
  } else if (p->min_match < kMinMatchFloor) {
    p->min_match = kMinMatchFloor;
  }
  if (p->min_match < p->L && !cdc && p->method != 5)
    p->min_match = p->L;

  if (!p->dict_min_match)
    p->dict_min_match = 512;
  if (!p->dict_chunk)
    p->dict_chunk = std::max<uint32_t>(16u, p->dict_min_match / 8u);

  if (p->accel == 9000) {
    uint32_t tmp = p->L / 32u;
    if (tmp < 1u)
      tmp = 1u;
    if (tmp > 4u)
      tmp = 4u;
    p->accel = tmp;
  }
  if (p->accelerator == 9000) {
    p->accelerator = std::min<uint32_t>(p->accel, 16u);
  }
  p->accelerator = clamp_accelerator(std::min(p->accelerator, p->L / 2u));
  return ENC_OK;
}

/* =========================== Rolling Hashes =========================== */

static uint64_t pow_u64(uint64_t base, uint32_t n) {
  uint64_t res = 1;
  while (n) {
    if (n & 1u)
      res *= base;
    n >>= 1;
    base *= base;
  }
  return res;
}

template <class ValueT>
struct PolyRollHash {
  ValueT value;
  ValueT prime;
  ValueT prime2, prime3, prime4;
  ValueT primeL, primeL1, primeL2, primeL3;
  uint32_t L;

  void init(uint32_t _L, ValueT seed) {
    L = _L;
    prime = seed;
    prime2 = prime * prime;
    prime3 = prime2 * prime;
    prime4 = prime3 * prime;
    uint64_t pl = pow_u64((uint64_t)prime, L);
    primeL = (ValueT)pl;
    primeL1 = primeL * prime;
    primeL2 = primeL1 * prime;
    primeL3 = primeL2 * prime;
    value = 0;
  }

  void moveto(const uint8_t *buf) {
    ValueT v = 0;
    uint32_t i = 0;
    uint32_t lim = L & ~15u;
    for (; i < lim; i += 16) {
#define SREP_PSTEP(k) \
  v = v * prime4 + prime3 * buf[i + (k) * 4] + prime2 * buf[i + 1 + (k) * 4] + \
      prime * buf[i + 2 + (k) * 4] + buf[i + 3 + (k) * 4]
      SREP_PSTEP(0);
      SREP_PSTEP(1);
      SREP_PSTEP(2);
      SREP_PSTEP(3);
#undef SREP_PSTEP
    }
    for (; i < L; i++)
      v = v * prime + buf[i];
    value = v;
  }

  inline void update(uint8_t sub, uint8_t add) {
    value = value * prime + add - primeL * sub;
  }

  template <int N>
  inline void update_n(const uint8_t *ptr) {
    switch (N % 4) {
    case 0:
      break;
    case 1:
      value = value * prime + ptr[L] - primeL * ptr[0];
      break;
    case 2:
      value = value * prime2 + prime * ptr[L] + ptr[L + 1] - primeL1 * ptr[0] - primeL * ptr[1];
      break;
    case 3:
      value = value * prime3 + prime2 * ptr[L] + prime * ptr[L + 1] + ptr[L + 2] -
              primeL2 * ptr[0] - primeL1 * ptr[1] - primeL * ptr[2];
      break;
    }
    for (int i = 0; i < N / 4; i++, ptr += 4) {
      const uint8_t *p = ptr + (N % 4);
      value = value * prime4 + prime3 * p[L] + prime2 * p[L + 1] + prime * p[L + 2] + p[L + 3] -
              primeL3 * p[0] - primeL2 * p[1] - primeL1 * p[2] - primeL * p[3];
    }
  }
};

/* =========================== Match Structs & Encoding =========================== */

struct LzMatch {
  uint64_t src;
  uint64_t dest;
  uint32_t len;
};

static inline void emit_stat(std::vector<uint32_t> &stat, bool round_matches, uint32_t L,
                             uint32_t lit_len, uint64_t offset, uint32_t match_len) {
  uint32_t L1 = round_matches ? L : 1u;
  stat.push_back(lit_len);
  stat.push_back((uint32_t)(offset / L1));
  if (!round_matches)
    stat.push_back((uint32_t)((offset / L1) >> 32));
  stat.push_back((match_len - L) / L1);
}

static inline void dec_stat(const uint32_t *&s, bool round_matches, uint32_t L, uint64_t basic_pos,
                            uint32_t *lit_len, LzMatch *m) {
  uint32_t L1 = round_matches ? L : 1u;
  uint32_t lit = *s++;
  uint64_t disp;
  if (round_matches) {
    disp = (uint64_t)(*s++) * L1;
  } else {
    uint64_t lo = *s++;
    uint64_t hi = *s++;
    disp = lo | (hi << 32);
  }
  uint32_t len = (*s++) * L1 + L;
  *lit_len = lit;
  m->dest = basic_pos + lit;
  m->src = (m->dest / L1) * L1 - disp;
  m->len = len;
}

/* =========================== Dictionary Compressor (-m0 / -d) =========================== */

static inline const uint8_t *find_match_start(const uint8_t *p, const uint8_t *q,
                                              const uint8_t *start) {
#if (defined(__GNUC__) || defined(__clang__)) && \
    (defined(FREEARC_INTEL_BYTE_ORDER) || \
     (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__))
  while (q >= start + 8) {
    uint64_t x = ld64(p - 8) ^ ld64(q - 8);
    if (x)
      return q - ((unsigned)__builtin_clzll(x) >> 3);
    p -= 8;
    q -= 8;
  }
#endif
  while (q > start) {
    if (*--p != *--q)
      return q + 1;
  }
  return q;
}

static inline const uint8_t *find_match_end(const uint8_t *p, const uint8_t *q,
                                            const uint8_t *end) {
#if (defined(__GNUC__) || defined(__clang__)) && \
    (defined(FREEARC_INTEL_BYTE_ORDER) || \
     (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__))
  while (q + 8 <= end) {
    uint64_t x = ld64(p) ^ ld64(q);
    if (x)
      return q + ((unsigned)__builtin_ctzll(x) >> 3);
    p += 8;
    q += 8;
  }
#endif
  while (q < end && *p == *q) {
    p++;
    q++;
  }
  return q;
}

struct DictCompressor {
  uint64_t max_dist;
  uint32_t min_match;
  uint32_t L;
  uint32_t base_len;
  uint64_t hashsize_bytes;
  size_t *hasharr;
  size_t hashmask;

  DictCompressor()
      : max_dist(0), min_match(512), L(64), base_len(512), hashsize_bytes(0),
        hasharr(NULL), hashmask(0) {}
  ~DictCompressor() { release(); }

  void release() {
    free(hasharr);
    hasharr = NULL;
    hashmask = 0;
    hashsize_bytes = 0;
  }

  static uint64_t estimate_mem(uint64_t _max_dist, uint64_t _hashsize, uint32_t _L) {
    if (!_max_dist || _L == 0)
      return 0;
    uint64_t q = _max_dist / _L;
    if (q > (UINT64_MAX / 8u) / sizeof(size_t))
      return UINT64_MAX;
    uint64_t min_h = ((sizeof(size_t) * q) / 4 + 1) * 5;
    uint64_t hs = roundup_pow2(_hashsize ? _hashsize : std::max<uint64_t>(min_h, 4096));
    return hs ? hs : UINT64_MAX;
  }

  int init(uint64_t _max_dist, uint64_t _hashsize, uint32_t _min_match, uint32_t _L,
           uint32_t _base_len) {
    max_dist = _max_dist;
    min_match = _min_match;
    L = _L;
    base_len = _base_len;
    if (!max_dist)
      return ENC_OK;
    hashsize_bytes = estimate_mem(max_dist, _hashsize, L);
    if (hashsize_bytes == 0 || hashsize_bytes > (uint64_t)SIZE_MAX / 2)
      return ENC_MEM;
    size_t slots = (size_t)(hashsize_bytes / sizeof(size_t));
    hasharr = (size_t *)calloc(slots, sizeof(size_t));
    if (!hasharr)
      return ENC_MEM;
    hashmask = slots - 1;
    return ENC_OK;
  }

  void prepare(size_t *hashptr, const uint8_t *buf, size_t bufsize, uint32_t prefetch_cnt) const {
    if (!max_dist)
      return;
    size_t num_blocks = bufsize / L;
    if (num_blocks > 1) {
      PolyRollHash<size_t> hash;
      hash.init(L, (size_t)kPrime1);
      hash.moveto(buf);
      const uint8_t *ptr = buf;
      for (size_t block = 1; block < num_blocks; block++) {
        size_t maxh = hash.value;
        size_t maxi = 0;
        for (size_t i = 0; i < L; i++, ptr++) {
          if (SREP_UNLIKELY(hash.value > maxh)) {
            maxh = hash.value;
            maxi = i;
          }
          hash.update(ptr[0], ptr[L]);
        }
        *hashptr++ = maxh & hashmask;
        *hashptr++ = maxi;
      }
      for (uint32_t i = 0; i < prefetch_cnt * 2; i++)
        *hashptr++ = 0;
    }
  }

  void compress_block(const uint8_t *dict, size_t dictsize, const uint8_t *buf, size_t bufsize,
                      const size_t *hashptr, uint32_t &literal_bytes,
                      std::vector<uint32_t> &stat, uint32_t prefetch_cnt) {
    literal_bytes = (uint32_t)bufsize;
    stat.clear();
    if (!max_dist)
      return;

    size_t bufstart = (size_t)(buf - dict);
    size_t bufend = bufstart + bufsize;
    size_t last_match_end = bufstart;
    size_t data_start = (bufstart + dictsize - (size_t)max_dist) % dictsize;

    for (size_t last_i = bufstart; last_i + 2u * L <= bufend; last_i += L) {
      SREP_PREFETCH(&hasharr[hashptr[prefetch_cnt * 2]]);
      size_t hsh = *hashptr++;
      size_t i = last_i + (*hashptr++);
      if (i >= last_match_end) {
        size_t match = hasharr[hsh];
        if (match) {
          uint64_t match_dist = match < i ? (uint64_t)(i - match)
                                          : (uint64_t)(dictsize - match + i);
          if (match_dist <= max_dist) {
            size_t low = match >= data_start
                             ? (match - data_start > i ? 0 : i - (match - data_start))
                             : i - match;
            size_t high = match < i ? dictsize : dictsize - match + i;
            size_t start =
                (size_t)(find_match_start(dict + match, dict + i,
                                          dict + std::max(last_match_end, low)) -
                         dict);
            size_t end =
                (size_t)(find_match_end(dict + match, dict + i,
                                        dict + std::min(bufend, high)) -
                         dict);
            size_t mlen = end - start;
            if (mlen >= min_match) {
              uint32_t lit_len = (uint32_t)(start - last_match_end);
              emit_stat(stat, false, base_len, lit_len, match_dist, (uint32_t)mlen);
              literal_bytes -= (uint32_t)mlen;
              last_match_end = end;
            }
          }
        }
      }
      hasharr[hsh] = i;
    }
  }
};

/* =========================== HashTable (-m1..-m5) =========================== */

struct SliceHash {
  uint32_t *h;
  uint64_t memreq;
  int check_slices;
  uint32_t L;
  uint32_t slices_in_block;
  uint32_t slice_size;
  static const unsigned kBits = 4;
  static const uint32_t kOnes = (1u << kBits) - 1u;

  SliceHash() : h(NULL), memreq(0), check_slices(0), L(0), slices_in_block(0), slice_size(0) {}
  ~SliceHash() { release(); }

  void release() {
    free(h);
    h = NULL;
    memreq = 0;
  }

  void plan(uint64_t filesize, uint32_t _L, uint32_t min_match, int io_accel) {
    L = _L;
    slices_in_block = (uint32_t)(sizeof(uint32_t) * 8u / kBits);
    slice_size = L / slices_in_block;
    if (slice_size == 0 || io_accel < 0) {
      memreq = 0;
      check_slices = 0;
      return;
    }
    check_slices = (int)((min_match > L ? min_match - L : 0) / slice_size) - io_accel;
    if (check_slices <= 0)
      memreq = 0;
    else
      memreq = (filesize / L) * sizeof(uint32_t);
  }

  int alloc() {
    if (memreq == 0)
      return ENC_OK;
    if (memreq > (uint64_t)SIZE_MAX / 2)
      return ENC_MEM;
    h = (uint32_t *)malloc((size_t)memreq);
    return h ? ENC_OK : ENC_MEM;
  }

  static inline uint32_t slice_hash(const uint8_t *ptr, uint32_t size) {
    uint64_t v = 0x9e3779b185ebca87ULL;
    uint32_t k = 0;
    for (; k + 8 <= size; k += 8)
      v = (v ^ ld64(ptr + k)) * 0xc2b2ae3d27d4eb4fULL;
    for (; k < size; k++)
      v = v * 0x9e3779b185ebca87ULL + ptr[k];
    v ^= v >> 32;
    return (uint32_t)((v * 0x9e3779b185ebca87ULL) >> (64u - kBits));
  }

  void prepare_buffer(uint64_t offset, const uint8_t *buf, size_t size) {
    if (!h)
      return;
    uint32_t cur = (uint32_t)(offset / L);
    const uint8_t *end = buf + (size / L) * L;
    for (const uint8_t *p = buf; p < end;) {
      uint32_t checksum = 0;
      for (uint32_t i = 0; i < slices_in_block; i++, p += slice_size)
        checksum += slice_hash(p, slice_size) << (i * kBits);
      h[cur++] = checksum;
    }
  }

  bool check(uint32_t chunk, const uint8_t *p, int i, int block_size) const {
    if (!h)
      return true;
    if (i < (int)L || block_size - i < 2 * (int)L)
      return true;
    uint32_t checksum = h[chunk + 1];
    int j = 0;
    for (;; j++) {
      if (j == check_slices)
        return true;
      if (((checksum >> (j * kBits)) & kOnes) !=
          slice_hash(p + L + (size_t)j * slice_size, slice_size))
        break;
    }
    checksum = h[chunk - 1];
    for (int k = 0;; k++) {
      if (k + j == check_slices)
        return true;
      if (((checksum >> ((slices_in_block - (k + 1)) * kBits)) & kOnes) !=
          slice_hash(p - (size_t)(k + 1) * slice_size, slice_size))
        break;
    }
    return false;
  }
};

struct HashTable {
  static const int kMaxHashChain = 12;
  bool round_matches;
  bool compare_digests;
  bool precompute_digests;
  bool cdc;
  uint32_t L;
  InputSpool *spool;
  uint64_t filesize;
  uint64_t total_chunks;
  uint32_t curchunk;
  uint32_t chunknum_mask;
  uint32_t hash_mask;
  uint64_t hs;
  size_t hashsize;
  size_t hashsize1;
  uint32_t *chunkarr;
  uint32_t *hasharr;
  uint64_t *startarr;
  ChunkDigest *digestarr;
  uint8_t *bitarr;
  size_t bitarrsize;
  unsigned bitshift;
  SliceHash slicehash;
  KeyedDigest kdigest;
  std::vector<uint8_t> scratch_old;

  HashTable()
      : round_matches(false), compare_digests(false), precompute_digests(false), cdc(false),
        L(512), spool(NULL), filesize(0), total_chunks(0), curchunk(0), chunknum_mask(0),
        hash_mask(0), hs(0), hashsize(0), hashsize1(0), chunkarr(NULL), hasharr(NULL),
        startarr(NULL), digestarr(NULL), bitarr(NULL), bitarrsize(0), bitshift(0) {}

  ~HashTable() { release(); }

  void release() {
    free(digestarr);
    free(startarr);
    free(hasharr);
    free(chunkarr);
    free(bitarr);
    digestarr = NULL;
    startarr = NULL;
    hasharr = NULL;
    chunkarr = NULL;
    bitarr = NULL;
    slicehash.release();
    std::vector<uint8_t>().swap(scratch_old);
  }

  static uint64_t plan_mem(bool _compare_digests, bool _inmem, bool _cdc, uint64_t _filesize,
                           uint32_t _L, uint32_t _min_match, int _io_accel,
                           uint32_t _bitarr_accel) {
    uint64_t fs = std::max<uint64_t>(_filesize, _L);
    if (_inmem)
      return 0;
    uint64_t tc = fs / _L;
    if (_cdc)
      tc += tc / (tc > 1024 ? 10 : 1);
    if (tc < 4)
      tc = 4;
    if (tc >= 0xFFFFFFFEULL)
      return UINT64_MAX;
    uint64_t min_hs = ((tc / 4) + 1) * 5;
    uint64_t hs_plan = roundup_pow2(min_hs);
    if (hs_plan == 0 || hs_plan > ((uint64_t)SIZE_MAX / 2) / sizeof(uint32_t))
      return UINT64_MAX;
    uint64_t chunk_elem_sz = _cdc ? sizeof(uint64_t) : sizeof(uint32_t);
    if (tc > ((uint64_t)SIZE_MAX / 2) / chunk_elem_sz)
      return UINT64_MAX;
    if (_compare_digests && tc > ((uint64_t)SIZE_MAX / 2) / sizeof(ChunkDigest))
      return UINT64_MAX;
    uint64_t ba = (_bitarr_accel == 0 || _cdc)
                      ? 0
                      : roundup_pow2(std::max<uint64_t>((tc / 8) * _bitarr_accel, 2));
    if (_bitarr_accel != 0 && !_cdc && (ba == 0 || ba > (uint64_t)SIZE_MAX / 2))
      return UINT64_MAX;
    SliceHash sh;
    sh.plan(fs, _L, _min_match, _io_accel);
    uint64_t ht_bytes = hs_plan * sizeof(uint32_t);
    uint64_t tc_bytes = tc * chunk_elem_sz;
    uint64_t dg_bytes = _compare_digests ? (tc * sizeof(ChunkDigest)) : 0;
    uint64_t mem = ht_bytes + tc_bytes + dg_bytes + ba + sh.memreq;
    if (mem < ht_bytes || mem > (uint64_t)SIZE_MAX / 2)
      return UINT64_MAX;
    return mem;
  }

  int init(bool _round, bool _cmp_dig, bool _prep_dig, bool _inmem, bool _cdc, uint32_t _L,
           uint32_t _min_match, int _io_accel, uint32_t _bitarr_accel, InputSpool *_spool,
           uint64_t _filesize) {
    round_matches = _round;
    compare_digests = _cmp_dig;
    precompute_digests = _prep_dig;
    cdc = _cdc;
    L = _L;
    spool = _spool;
    filesize = std::max<uint64_t>(_filesize, _L);
    curchunk = 0;

    if (_inmem)
      return ENC_OK;

    kdigest.init();
    total_chunks = filesize / L;
    if (cdc)
      total_chunks += total_chunks / (total_chunks > 1024 ? 10 : 1);
    if (total_chunks < 4)
      total_chunks = 4;
    if (total_chunks >= 0xFFFFFFFEULL)
      return ENC_MEM;

    uint64_t chunk_elem_sz = cdc ? sizeof(uint64_t) : sizeof(uint32_t);
    if (total_chunks > ((uint64_t)SIZE_MAX / 2) / chunk_elem_sz)
      return ENC_MEM;
    if (compare_digests && total_chunks > ((uint64_t)SIZE_MAX / 2) / sizeof(ChunkDigest))
      return ENC_MEM;

    chunknum_mask = (uint32_t)(roundup_pow2(total_chunks + 2) - 1);
    hash_mask = ~chunknum_mask;
    hs = roundup_pow2(((total_chunks / 4) + 1) * 5);
    if (hs == 0 || hs > ((uint64_t)SIZE_MAX / 2) / sizeof(uint32_t))
      return ENC_MEM;
    hashsize = (size_t)hs;
    hashsize1 = hashsize - 1;

    uint64_t ba = (_bitarr_accel == 0 || cdc)
                      ? 0
                      : roundup_pow2(std::max<uint64_t>((total_chunks / 8) * _bitarr_accel, 2));
    if ((_bitarr_accel != 0 && !cdc && ba == 0) || ba > (uint64_t)SIZE_MAX / 2)
      return ENC_MEM;
    bitarrsize = (size_t)ba;
    bitshift = bitarrsize ? (64u - log2_pow2(bitarrsize)) : 0;

    if (bitarrsize) {
      bitarr = (uint8_t *)calloc(bitarrsize, 1);
      if (!bitarr)
        return ENC_MEM;
    }
    chunkarr = (uint32_t *)calloc(hashsize, sizeof(uint32_t));
    if (!chunkarr)
      return ENC_MEM;
    if (!cdc) {
      hasharr = (uint32_t *)malloc((size_t)total_chunks * sizeof(uint32_t));
      if (!hasharr)
        return ENC_MEM;
    } else {
      startarr = (uint64_t *)malloc((size_t)total_chunks * sizeof(uint64_t));
      if (!startarr)
        return ENC_MEM;
    }
    slicehash.plan(filesize, L, _min_match, _io_accel);
    if (slicehash.alloc() != ENC_OK)
      return ENC_MEM;
    if (compare_digests) {
      digestarr = (ChunkDigest *)malloc((size_t)total_chunks * sizeof(ChunkDigest));
      if (!digestarr)
        return ENC_MEM;
    }
    if (!compare_digests && !round_matches)
      scratch_old.resize(L);
    return ENC_OK;
  }

  void prepare_buffer(uint64_t offset, const uint8_t *buf, size_t size) {
    if (precompute_digests) {
      uint32_t c = (uint32_t)(offset / L);
      const uint8_t *end = buf + (size / L) * L;
      for (const uint8_t *p = buf; p < end; p += L)
        kdigest.compute_digest(p, L, &digestarr[c++]);
    }
    slicehash.prepare_buffer(offset, buf, (int)size);
  }

  template <unsigned ACCEL>
  inline void prefetch_bitarr(uint64_t hash) const {
    if (ACCEL != 0)
      SREP_PREFETCH(&bitarr[hash >> bitshift]);
  }

  template <unsigned ACCEL>
  inline bool check_bitarr(uint64_t hash) const {
    return ACCEL != 0 ? ((bitarr[hash >> bitshift] & (1u << (hash & 7u))) != 0) : true;
  }

  template <unsigned ACCEL>
  inline void mark_bitarr(uint64_t hash) {
    if (ACCEL != 0)
      bitarr[hash >> bitshift] |= (uint8_t)(1u << (hash & 7u));
  }

  static inline uint32_t stored_hash(uint64_t hash2) { return (uint32_t)(hash2 >> 32); }
  static inline size_t next_slot(uint64_t idx, size_t h) {
    return h * 123456791u + (h >> 16) + 462782923u + (size_t)(idx & 0u);
  }

  inline uint32_t add_hash(const uint8_t *p, int i, int block_size, uint32_t chunk,
                           uint64_t hash2, uint64_t new_off) {
    return add_hash0<false>(p, i, block_size, chunk, hash2, stored_hash(hash2), new_off);
  }

  inline void prefetch_match(uint64_t hash2) const {
    SREP_PREFETCH(&chunkarr[(size_t)hash2 & hashsize1]);
  }

  template <bool CDC>
  uint32_t add_hash0(const uint8_t *p, int i, int block_size, uint32_t chunk, uint64_t idx,
                     uint32_t sval, uint64_t new_off) {
    if (!CDC && hasharr && chunk < total_chunks)
      hasharr[chunk] = sval;
    if (chunk == 0 || chunk >= total_chunks)
      return 0;

    size_t h = (size_t)idx;
    int limit = kMaxHashChain;
    uint32_t found = 0;
    uint32_t saved_h = ((uint32_t)idx) & hash_mask;
    uint32_t value;
    while ((value = chunkarr[h & hashsize1]) != 0 && --limit) {
      if ((value & hash_mask) == saved_h) {
        uint32_t c = value & chunknum_mask;
        if (CDC || hasharr[c] == sval) {
          bool ok = !compare_digests
                        ? (true || slicehash.check(c, p, i, block_size))
                        : (memcmp(&digestarr[c], &digestarr[chunk], sizeof(ChunkDigest)) == 0);
          if (ok) {
            found = c;
            break;
          }
        }
      }
      h++;
      if ((limit & 3) == 0)
        h = next_slot(idx, h);
    }
    (void)new_off;
    chunkarr[h & hashsize1] = (saved_h | chunk);
    return found;
  }

  uint32_t find_match(const uint8_t *p, int i, int block_size, uint64_t hash2) const {
    size_t h = (size_t)hash2;
    int limit = kMaxHashChain;
    uint32_t sval = stored_hash(hash2);
    uint32_t saved_h = ((uint32_t)hash2) & hash_mask;
    uint32_t value;
    while ((value = chunkarr[h & hashsize1]) != 0 && --limit) {
      if ((value & hash_mask) == saved_h) {
        uint32_t c = value & chunknum_mask;
        if (hasharr[c] == sval) {
          if (!compare_digests) {
            if (slicehash.check(c, p, i, block_size))
              return c;
            return 0;
          } else {
            ChunkDigest dig;
            kdigest.compute_digest(p, L, &dig);
            if (memcmp(&dig, &digestarr[c], sizeof(dig)) == 0)
              return c;
          }
        }
      }
      h++;
      if ((limit & 3) == 0)
        h = next_slot(hash2, h);
    }
    return 0;
  }

  uint32_t compute_match_len(uint32_t start_chunk, const uint8_t *min_p, const uint8_t *start_p,
                             const uint8_t *last_p, uint64_t offset, const uint8_t *buf,
                             uint32_t *add_len) {
    uint64_t old_offset = (uint64_t)start_chunk * L;
    const uint8_t *p = start_p;
    *add_len = 0;

    if (compare_digests) {
      while ((p += L), (old_offset += L) < offset) {
        if (last_p - p < (ptrdiff_t)L)
          return (uint32_t)(p - start_p + *add_len);
        ChunkDigest dig;
        kdigest.compute_digest(p, L, &dig);
        if (memcmp(&dig, &digestarr[old_offset / L], sizeof(dig)) != 0)
          return (uint32_t)(p - start_p + *add_len);
      }
    } else if (old_offset < offset) {
      uint64_t avail_back = std::min<uint64_t>(old_offset, std::min<uint64_t>(L, (uint64_t)(start_p - min_p)));
      if (avail_back > 0 && !round_matches) {
        uint32_t n = (uint32_t)avail_back;
        uint8_t *old = scratch_old.data();
        if (spool->read_at(old_offset - n, old, n) == ENC_OK) {
          uint32_t k = 1;
          while (k <= n && start_p[-((ptrdiff_t)k)] == old[n - k])
            k++;
          *add_len = k - 1;
        } else {
          return 0;
        }
      }

      const uint32_t kBufSz = 4096;
      uint8_t oldbuf[kBufSz];
      while (old_offset < offset) {
        uint32_t want = (uint32_t)std::min<uint64_t>(kBufSz, offset - old_offset);
        if (spool->read_at(old_offset, oldbuf, want) != ENC_OK)
          return (uint32_t)(p - start_p + *add_len);
        for (uint32_t k = 0; k < want; k++, p++) {
          if (p == last_p || *p != oldbuf[k])
            return (uint32_t)(p - start_p + *add_len);
        }
        old_offset += want;
      }
    } else if (!round_matches) {
      uint32_t n = (uint32_t)std::min<uint64_t>(old_offset - offset,
                                                std::min<uint64_t>(L, (uint64_t)(start_p - min_p)));
      uint32_t k = 1;
      while (k <= n && start_p[-((ptrdiff_t)k)] == (buf + (old_offset - offset))[-((ptrdiff_t)k)])
        k++;
      *add_len = k - 1;
    }

    const uint8_t *q = buf + (old_offset - offset);
    p = find_match_end(q, p, last_p);
    return (uint32_t)(p - start_p + *add_len);
  }

  uint64_t find_match_cdc(uint64_t offset, const uint8_t *p, int size) {
    if (++curchunk >= total_chunks)
      return 0;
    startarr[curchunk] = offset;
    uint64_t idx = 0;
    kdigest.compute_cdc(p, (size_t)size, &digestarr[curchunk], &idx);
    uint32_t c = add_hash0<true>(p, 0, 0, curchunk, idx, 0, offset);
    if (c != 0 && (startarr[c + 1] - startarr[c]) == (uint64_t)size)
      return offset - startarr[c];
    return 0;
  }
};

/* =========================== Block Compressors =========================== */

static bool record_match(bool round_matches, uint32_t L, uint32_t min_match, uint32_t base_len,
                         uint64_t block_start, HashTable &h, const uint8_t *buf, int block_size,
                         std::vector<uint32_t> &stat, uint32_t last_match_end,
                         uint32_t &match_end, uint32_t &literal_bytes, uint32_t i, uint32_t k) {
  uint32_t add_len = 0;
  uint32_t mlen = h.compute_match_len(k, &buf[last_match_end], &buf[i], buf + block_size,
                                      block_start, buf, &add_len);
  if (mlen >= min_match) {
    uint32_t match_start = i - add_len;
    if (round_matches)
      mlen = (mlen / L) * L;
    uint64_t match_offset = block_start + i - (uint64_t)k * L;
    emit_stat(stat, round_matches, base_len, match_start - last_match_end, match_offset, mlen);
    match_end = match_start + mlen;
    literal_bytes -= mlen;
    return true;
  }
  return false;
}

template <unsigned ACCEL>
static void compress_fixed(bool round_matches, uint32_t L, uint32_t min_match, uint32_t base_len,
                           uint64_t block_start, HashTable &h, const uint8_t *buf, int block_size,
                           uint32_t &literal_bytes, const std::vector<uint32_t> &in_stat,
                           std::vector<uint32_t> &stat) {
  stat.clear();
  uint32_t last_match_end = 0;
  literal_bytes = (uint32_t)block_size;
  const int cycles = (ACCEL ? (int)ACCEL : 1);
  const int offset = cycles - 1;

  size_t instat_pos = 0;
  uint32_t match_start = (uint32_t)block_size + 1;
  uint32_t match_len = base_len;
  uint64_t match_offset = base_len;

  auto pull_inmatch = [&]() {
    if (instat_pos < in_stat.size()) {
      const uint32_t *ptr = in_stat.data() + instat_pos;
      uint32_t lit = 0;
      LzMatch m;
      dec_stat(ptr, round_matches, base_len, block_start + match_start + match_len, &lit, &m);
      instat_pos = (size_t)(ptr - in_stat.data());
      match_start = (uint32_t)(m.dest - block_start);
      match_len = m.len;
      match_offset = m.dest - m.src;
    } else {
      match_start = (uint32_t)block_size + 1;
      match_len = base_len;
      match_offset = base_len;
    }
  };
  if (!in_stat.empty()) {
    match_start = 0;
    match_len = 0;
    pull_inmatch();
  }

  if (block_size > 0 && (uint64_t)block_size >= 2ull * (uint64_t)L) {
    PolyRollHash<uint64_t> hash1;
    PolyRollHash<uint64_t> hash2;
    hash1.init(L - (uint32_t)offset, kPrime1);
    hash2.init(L, kPrime1);

    uint64_t prime1_pow[64];
    prime1_pow[cycles - 1] = pow_u64(kPrime1, L - (uint32_t)cycles);
    for (int j = cycles - 1; j > 0; j--)
      prime1_pow[j - 1] = prime1_pow[j] * kPrime1;

    /* Handle chunk at i = 0 */
    {
      int i = 0;
      hash1.moveto(buf);
      hash2.value = hash1.value;
      for (int j = 0;; j++) {
        h.mark_bitarr<ACCEL>(hash1.value);
        if (j == offset)
          break;
        hash1.update(buf[j], buf[L - offset + j]);
        hash2.update(0, buf[L - offset + j]);
      }
      uint32_t k = h.find_match(&buf[i], i, block_size, hash2.value);
      if (k != 0) {
        uint32_t mend = 0;
        if (record_match(round_matches, L, min_match, base_len, block_start, h, buf, block_size,
                         stat, last_match_end, mend, literal_bytes, (uint32_t)i, k))
          last_match_end = mend;
      }
      h.add_hash(&buf[i], i, block_size, (uint32_t)((block_start + i) / L), hash2.value,
                 block_start + i);
    }

    const int lookahead = (ACCEL ? 256 : 128);
    uint64_t hashes1_buf[256];
    uint64_t hashes2_buf[512];

    for (int i = 0; i <= block_size - 2 * (int)L;) {
      uint64_t saved_hash1 = 0;
      for (int next_chunk = i + (int)L; SREP_LIKELY(i < next_chunk);) {
        if ((uint32_t)i >= match_start) {
          if (match_start + match_len >= last_match_end + base_len) {
            uint32_t ms = std::max(match_start, last_match_end);
            uint32_t ml = match_len - (ms - match_start);
            emit_stat(stat, round_matches, base_len, ms - last_match_end, match_offset, ml);
            last_match_end = ms + ml;
            literal_bytes -= ml;
          }
          pull_inmatch();
        }

        int X = std::max(cycles, 4);
        int next_i = std::min(next_chunk - cycles, last_match_end > 0 ? (int)last_match_end - 1 : 0);
        if (next_i >= i + (int)L / 2) {
          i = next_i & ~(X - 1);
          hash1.moveto(buf + i + offset);
        } else {
          for (; SREP_LIKELY(i + X <= next_i); i += X) {
            if (ACCEL == 0)
              hash1.update_n<4>(buf + i + offset);
            else if (ACCEL == 1)
              hash1.update_n<4>(buf + i + offset);
            else if (ACCEL == 2)
              hash1.update_n<4>(buf + i + offset);
            else if (ACCEL == 4)
              hash1.update_n<4>(buf + i + offset);
            else if (ACCEL == 8)
              hash1.update_n<8>(buf + i + offset);
            else if (ACCEL == 16)
              hash1.update_n<16>(buf + i + offset);
            else if (ACCEL == 32)
              hash1.update_n<32>(buf + i + offset);
            else
              hash1.update_n<64>(buf + i + offset);
          }
        }

        int last_i = std::min(next_chunk, i + lookahead);
        if (ACCEL) {
          uint64_t *h1p = hashes1_buf;
          for (int i0 = i; SREP_LIKELY(i0 < last_i); i0 += cycles) {
            hash1.update(buf[i0 + offset], buf[i0 + L]);
            h.prefetch_bitarr<ACCEL>(hash1.value);
            *h1p++ = hash1.value;
            if (ACCEL == 4) {
              hash1.update_n<3>(buf + i0 + 1 + offset);
            } else if (cycles > 1) {
              for (int step = 1; step < cycles; step++)
                hash1.update(buf[i0 + step + offset], buf[i0 + step + L]);
            }
          }
          saved_hash1 = (h1p > hashes1_buf) ? h1p[-1] : hash1.value;
        }

        uint64_t *h2_last = hashes2_buf;
        for (uint64_t *h1p = hashes1_buf; SREP_LIKELY(i < last_i);) {
          if (ACCEL) {
            uint64_t hsh1 = *h1p++;
            if (SREP_UNLIKELY(h.check_bitarr<ACCEL>(hsh1))) {
              i++;
              hash2.value = hsh1;
              for (int j = 0; j < cycles - 1; j++)
                hash2.value += (uint64_t)buf[i + j] * prime1_pow[j];
              if ((uint32_t)i >= last_match_end && (uint32_t)i < match_start) {
                h.prefetch_match(hash2.value);
                *h2_last++ = hash2.value;
                *h2_last++ = (uint64_t)i;
              }
              for (int j = 0; j < cycles - 1; i++, j++) {
                hash2.update(buf[i], buf[i + L]);
                if ((uint32_t)(i + 1) >= last_match_end && (uint32_t)(i + 1) < match_start) {
                  h.prefetch_match(hash2.value);
                  *h2_last++ = hash2.value;
                  *h2_last++ = (uint64_t)(i + 1);
                }
              }
            } else {
              i += cycles;
            }
          } else {
            for (int j = 0; j < X; i++, j++) {
              hash1.update(buf[i], buf[i + L]);
              if ((uint32_t)(i + 1) >= last_match_end && (uint32_t)(i + 1) < match_start) {
                h.prefetch_match(hash1.value);
                *h2_last++ = hash1.value;
                *h2_last++ = (uint64_t)(i + 1);
              }
            }
          }
        }

        for (uint64_t *h2p = hashes2_buf; h2p < h2_last;) {
          uint64_t hsh = *h2p++;
          uint32_t pos = (uint32_t)(*h2p++);
          uint32_t k = h.find_match(&buf[pos], (int)pos, block_size, hsh);
          if (k != 0) {
            uint32_t mend = 0;
            if (record_match(round_matches, L, min_match, base_len, block_start, h, buf, block_size,
                             stat, last_match_end, mend, literal_bytes, pos, k)) {
              last_match_end = mend;
              break;
            }
          }
        }
      }

      if (ACCEL) {
        hash2.value = hash1.value = saved_hash1;
        h.mark_bitarr<ACCEL>(hash1.value);
        for (int j = 1; j < cycles; j++) {
          hash1.update(buf[i - cycles + j + offset], buf[i - cycles + j + L]);
          h.mark_bitarr<ACCEL>(hash1.value);
          hash2.update(0, buf[i - cycles + j + L]);
        }
      }
      h.add_hash(&buf[i], i, block_size, (uint32_t)((block_start + i) / L),
                 ACCEL ? hash2.value : hash1.value, block_start + i);
    }
  }
}

static void compress_cdc_block(bool zpaq_cdc, uint32_t L, uint32_t min_match, uint64_t block_start,
                               HashTable &h, const uint8_t *buf, int block_size,
                               uint32_t &literal_bytes, std::vector<uint32_t> &stat) {
  static const uint32_t kWin = 48;
  static const int kStripe = 116 * 1024;
  stat.clear();
  literal_bytes = 0;
  if (min_match < kMinMatchFloor)
    min_match = kMinMatchFloor;

  const uint8_t *bufend = buf + block_size;
  const uint8_t *last_match = buf;
  const uint8_t *last_chunk = buf;
  PolyRollHash<uint64_t> rhash;
  rhash.init(kWin, kPrime1);

  std::vector<const uint8_t *> marks;
  marks.reserve(kStripe / kMinMatchFloor + 4);
  const uint64_t u64max = UINT64_MAX;
  const uint64_t maxhash64 = u64max - u64max / L;
  const uint32_t u32max = UINT32_MAX;
  const uint32_t maxhash32 = u32max - u32max / L;

  const uint8_t *ptr = buf;
  while (ptr < bufend) {
    const uint8_t *pend = (bufend - ptr < kStripe) ? bufend : (ptr + kStripe);
    marks.clear();
    if (zpaq_cdc) {
      uint32_t h32 = 0;
      uint8_t c1 = 0;
      uint8_t o1[256];
      memset(o1, 0, sizeof(o1));
      const uint8_t *start = (ptr - buf > 8000) ? (ptr - 8000) : buf;
      const uint8_t *lastp = start;
      for (const uint8_t *p = start; SREP_LIKELY(p < pend); p++) {
        uint8_t c = *p;
        h32 = (h32 + c + 1u) * (c != o1[c1] ? 271828182u : 314159265u);
        o1[c1] = c;
        c1 = c;
        if (SREP_UNLIKELY(h32 > maxhash32) && (uint32_t)(p - lastp) >= min_match) {
          if (p > ptr)
            marks.push_back(p);
          lastp = p;
          c1 = 0;
          h32 = 0;
          memset(o1, 0, sizeof(o1));
        }
      }
      ptr = pend;
    } else {
      if ((uint32_t)(pend - ptr) >= kWin) {
        const uint8_t *lastp = ptr;
        rhash.moveto(ptr);
        for (const uint8_t *p = ptr + kWin; SREP_LIKELY(p < pend); p++) {
          rhash.update(p[-((ptrdiff_t)kWin)], p[0]);
          if (SREP_UNLIKELY(rhash.value > maxhash64) && (uint32_t)(p - lastp) >= min_match) {
            marks.push_back(p);
            lastp = p;
          }
        }
      }
      ptr = pend;
    }
    if (pend == bufend)
      marks.push_back(bufend);

    for (size_t mi = 0; mi < marks.size(); mi++) {
      const uint8_t *mptr = marks[mi];
      int len = (int)(mptr - last_chunk);
      uint64_t moff = (len > 0) ? h.find_match_cdc(block_start + (uint64_t)(last_chunk - buf), last_chunk, len) : 0;
      if (moff != 0 && (uint32_t)len >= min_match) {
        emit_stat(stat, false, min_match, (uint32_t)(last_chunk - last_match), moff, (uint32_t)len);
        last_match = mptr;
      } else {
        literal_bytes += (uint32_t)len;
      }
      last_chunk = mptr;
    }
  }
}

/* =========================== Compressed Block Record =========================== */

struct CompBlock {
  uint64_t start;
  uint64_t end;
  uint32_t size;
  uint32_t literal_bytes;
  std::vector<uint8_t> header;
  std::vector<uint32_t> stat;
};

static int emit_literals(SrepEncCallback *cb, void *aux, const uint8_t *buf, uint32_t size,
                         const std::vector<uint32_t> &stat, bool round_matches, uint32_t base_len,
                         std::vector<uint8_t> &outbuf) {
  outbuf.resize(size ? size : 1);
  const uint8_t *in = buf;
  uint8_t *out = outbuf.data();
  const uint32_t *sp = stat.data();
  const uint32_t *send = sp + stat.size();
  const unsigned spm = round_matches ? 3u : 4u;
  while ((size_t)(send - sp) >= spm) {
    uint32_t lit_len = 0;
    LzMatch m;
    dec_stat(sp, round_matches, base_len, 0, &lit_len, &m);
    if (lit_len) {
      memcpy(out, in, lit_len);
      out += lit_len;
    }
    in += lit_len + m.len;
  }
  size_t rem = (size_t)((buf + size) - in);
  if (rem) {
    memcpy(out, in, rem);
    out += rem;
  }
  return emit_cb(cb, aux, outbuf.data(), (size_t)(out - outbuf.data()));
}

static void compress_fixed_dyn(unsigned accel, bool round_matches, uint32_t L, uint32_t min_match,
                               uint32_t base_len, uint64_t block_start, HashTable &h,
                               const uint8_t *buf, int block_size, uint32_t &literal_bytes,
                               const std::vector<uint32_t> &in_stat, std::vector<uint32_t> &stat) {
  stat.clear();
  uint32_t last_match_end = 0;
  literal_bytes = (uint32_t)block_size;
  const int cycles = (int)accel;
  const int offset = cycles - 1;

  size_t instat_pos = 0;
  uint32_t match_start = (uint32_t)block_size + 1;
  uint32_t match_len = base_len;
  uint64_t match_offset = base_len;

  auto pull_inmatch = [&]() {
    if (instat_pos < in_stat.size()) {
      const uint32_t *ptr = in_stat.data() + instat_pos;
      uint32_t lit = 0;
      LzMatch m;
      dec_stat(ptr, round_matches, base_len, block_start + match_start + match_len, &lit, &m);
      instat_pos = (size_t)(ptr - in_stat.data());
      match_start = (uint32_t)(m.dest - block_start);
      match_len = m.len;
      match_offset = m.dest - m.src;
    } else {
      match_start = (uint32_t)block_size + 1;
      match_len = base_len;
      match_offset = base_len;
    }
  };
  if (!in_stat.empty()) {
    match_start = 0;
    match_len = 0;
    pull_inmatch();
  }

  if (block_size > 0 && (uint64_t)block_size >= 2ull * (uint64_t)L) {
    PolyRollHash<uint64_t> hash1;
    PolyRollHash<uint64_t> hash2;
    hash1.init(L - (uint32_t)offset, kPrime1);
    hash2.init(L, kPrime1);

    uint64_t prime1_pow[64];
    prime1_pow[cycles - 1] = pow_u64(kPrime1, L - (uint32_t)cycles);
    for (int j = cycles - 1; j > 0; j--)
      prime1_pow[j - 1] = prime1_pow[j] * kPrime1;

    {
      int i = 0;
      hash1.moveto(buf);
      hash2.value = hash1.value;
      for (int j = 0;; j++) {
        h.mark_bitarr<1>(hash1.value);
        if (j == offset)
          break;
        hash1.update(buf[j], buf[L - offset + j]);
        hash2.update(0, buf[L - offset + j]);
      }
      uint32_t k = h.find_match(&buf[i], i, block_size, hash2.value);
      if (k != 0) {
        uint32_t mend = 0;
        if (record_match(round_matches, L, min_match, base_len, block_start, h, buf, block_size,
                         stat, last_match_end, mend, literal_bytes, (uint32_t)i, k))
          last_match_end = mend;
      }
      h.add_hash(&buf[i], i, block_size, (uint32_t)((block_start + i) / L), hash2.value,
                 block_start + i);
    }

    const int lookahead = 256;
    uint64_t hashes1_buf[256];
    uint64_t hashes2_buf[512];

    for (int i = 0; i <= block_size - 2 * (int)L;) {
      uint64_t saved_hash1 = 0;
      for (int next_chunk = i + (int)L; SREP_LIKELY(i < next_chunk);) {
        if ((uint32_t)i >= match_start) {
          if (match_start + match_len >= last_match_end + base_len) {
            uint32_t ms = std::max(match_start, last_match_end);
            uint32_t ml = match_len - (ms - match_start);
            emit_stat(stat, round_matches, base_len, ms - last_match_end, match_offset, ml);
            last_match_end = ms + ml;
            literal_bytes -= ml;
          }
          pull_inmatch();
        }

        int X = std::max(cycles, 4);
        int next_i = std::min(next_chunk - cycles, last_match_end > 0 ? (int)last_match_end - 1 : 0);
        if (next_i >= i + (int)L / 2) {
          i = next_i & ~(X - 1);
          hash1.moveto(buf + i + offset);
        } else {
          for (; SREP_LIKELY(i + X <= next_i); i += X) {
            for (int step = 0; step < X; step++)
              hash1.update(buf[i + offset + step], buf[i + step + L]);
          }
        }

        int last_i = std::min(next_chunk, i + lookahead);
        uint64_t *h1p = hashes1_buf;
        for (int i0 = i; SREP_LIKELY(i0 < last_i); i0 += cycles) {
          hash1.update(buf[i0 + offset], buf[i0 + L]);
          h.prefetch_bitarr<1>(hash1.value);
          *h1p++ = hash1.value;
          for (int step = 1; step < cycles; step++)
            hash1.update(buf[i0 + step + offset], buf[i0 + step + L]);
        }
        saved_hash1 = (h1p > hashes1_buf) ? h1p[-1] : hash1.value;

        uint64_t *h2_last = hashes2_buf;
        for (h1p = hashes1_buf; SREP_LIKELY(i < last_i);) {
          uint64_t hsh1 = *h1p++;
          if (SREP_UNLIKELY(h.check_bitarr<1>(hsh1))) {
            i++;
            hash2.value = hsh1;
            for (int j = 0; j < cycles - 1; j++)
              hash2.value += (uint64_t)buf[i + j] * prime1_pow[j];
            if ((uint32_t)i >= last_match_end && (uint32_t)i < match_start) {
              h.prefetch_match(hash2.value);
              *h2_last++ = hash2.value;
              *h2_last++ = (uint64_t)i;
            }
            for (int j = 0; j < cycles - 1; i++, j++) {
              hash2.update(buf[i], buf[i + L]);
              if ((uint32_t)(i + 1) >= last_match_end && (uint32_t)(i + 1) < match_start) {
                h.prefetch_match(hash2.value);
                *h2_last++ = hash2.value;
                *h2_last++ = (uint64_t)(i + 1);
              }
            }
          } else {
            i += cycles;
          }
        }

        for (uint64_t *h2p = hashes2_buf; h2p < h2_last;) {
          uint64_t hsh = *h2p++;
          uint32_t pos = (uint32_t)(*h2p++);
          uint32_t k = h.find_match(&buf[pos], (int)pos, block_size, hsh);
          if (k != 0) {
            uint32_t mend = 0;
            if (record_match(round_matches, L, min_match, base_len, block_start, h, buf, block_size,
                             stat, last_match_end, mend, literal_bytes, pos, k)) {
              last_match_end = mend;
              break;
            }
          }
        }
      }

      hash2.value = hash1.value = saved_hash1;
      h.mark_bitarr<1>(hash1.value);
      for (int j = 1; j < cycles; j++) {
        hash1.update(buf[i - cycles + j + offset], buf[i - cycles + j + L]);
        h.mark_bitarr<1>(hash1.value);
        hash2.update(0, buf[i - cycles + j + L]);
      }
      h.add_hash(&buf[i], i, block_size, (uint32_t)((block_start + i) / L),
                 hash2.value, block_start + i);
    }
  }
}

static void dispatch_compress(uint32_t accelerator, bool round_matches, uint32_t L,
                              uint32_t min_match, uint32_t base_len, uint64_t block_start,
                              HashTable &h, const uint8_t *buf, int block_size,
                              uint32_t &literal_bytes, const std::vector<uint32_t> &aux_stat,
                              std::vector<uint32_t> &stat) {
  switch (accelerator) {
  case 0:
    compress_fixed<0>(round_matches, L, min_match, base_len, block_start, h, buf, block_size,
                      literal_bytes, aux_stat, stat);
    break;
  case 4:
    compress_fixed<4>(round_matches, L, min_match, base_len, block_start, h, buf, block_size,
                      literal_bytes, aux_stat, stat);
    break;
  default:
    compress_fixed_dyn(accelerator, round_matches, L, min_match, base_len, block_start, h, buf,
                       block_size, literal_bytes, aux_stat, stat);
    break;
  }
}

static void compute_block_digest(HashKind hk, uint64_t sip_k0, uint64_t sip_k1, const uint8_t *buf,
                                 uint32_t blen, uint8_t out[20]) {
  memset(out, 0, 20);
  if (hk == HASH_MD5)
    md5_compute(buf, blen, out);
  else if (hk == HASH_SHA1)
    sha1_compute_20(buf, blen, out);
  else if (hk == HASH_SIPHASH) {
    uint64_t tag = siphash24(sip_k0, sip_k1, buf, blen);
    memcpy(out, &tag, 8);
  }
}

struct PrepSlot {
  uint8_t *own_buf;
  const uint8_t *data;
  uint64_t pos;
  uint64_t done_block;
  uint32_t blen;
  int rc;
  bool ready;
  uint8_t hash_digest[20];
  PrepSlot()
      : own_buf(NULL), data(NULL), pos(0), done_block(0), blen(0), rc(ENC_OK), ready(false) {
    memset(hash_digest, 0, sizeof(hash_digest));
  }
};

struct PrepPool {
  enum { kMaxSlots = 4, kMaxWorkers = 3 };
  PrepSlot slots[kMaxSlots];
  int nslots;
  int nworkers;
  bool zero_copy;
  bool can_parallel_ht;
  uint32_t bufsize;
  uint64_t filesize;
  uint64_t nblocks;
  HashKind hash_kind;
  uint64_t sip_k0, sip_k1;
  InputSpool *spool;
  HashTable *ht;

  uint64_t next_assign;
  uint64_t next_consume;
  bool stop;
  bool sync_init;

#if defined(_WIN32)
  CRITICAL_SECTION mu;
  CONDITION_VARIABLE cv;
  HANDLE threads[kMaxWorkers];
#else
  pthread_mutex_t mu;
  pthread_cond_t cv;
  pthread_t threads[kMaxWorkers];
#endif

  PrepPool()
      : nslots(0), nworkers(0), zero_copy(false), can_parallel_ht(false), bufsize(0), filesize(0),
        nblocks(0), hash_kind(HASH_MD5), sip_k0(0), sip_k1(0), spool(NULL), ht(NULL),
        next_assign(0), next_consume(0), stop(false), sync_init(false) {
    for (int i = 0; i < kMaxWorkers; i++)
      threads[i] = 0;
  }

  void lock_mu() {
#if defined(_WIN32)
    EnterCriticalSection(&mu);
#else
    pthread_mutex_lock(&mu);
#endif
  }
  void unlock_mu() {
#if defined(_WIN32)
    LeaveCriticalSection(&mu);
#else
    pthread_mutex_unlock(&mu);
#endif
  }
  void wait_cv() {
#if defined(_WIN32)
    SleepConditionVariableCS(&cv, &mu, INFINITE);
#else
    pthread_cond_wait(&cv, &mu);
#endif
  }
  void wake_all() {
#if defined(_WIN32)
    WakeAllConditionVariable(&cv);
#else
    pthread_cond_broadcast(&cv);
#endif
  }

  void worker_loop() {
    for (;;) {
      lock_mu();
      while (!stop && (next_assign >= nblocks || next_assign - next_consume >= (uint64_t)nslots))
        wait_cv();
      if (stop || next_assign >= nblocks) {
        unlock_mu();
        return;
      }
      uint64_t b = next_assign++;
      unlock_mu();

      PrepSlot *s = &slots[b % (uint64_t)nslots];
      uint64_t pos = b * (uint64_t)bufsize;
      uint32_t blen = (uint32_t)std::min<uint64_t>(bufsize, filesize - pos);
      int rc = ENC_OK;
      const uint8_t *cur = NULL;
      if (zero_copy) {
        cur = spool->mem + pos;
      } else {
        rc = spool->read_at(pos, s->own_buf, blen);
        cur = s->own_buf;
      }
      if (rc == ENC_OK) {
        compute_block_digest(hash_kind, sip_k0, sip_k1, cur, blen, s->hash_digest);
        if (can_parallel_ht)
          ht->prepare_buffer(pos, cur, blen);
      }

      lock_mu();
      s->data = cur;
      s->pos = pos;
      s->blen = blen;
      s->rc = rc;
      s->done_block = b;
      s->ready = true;
      wake_all();
      unlock_mu();
    }
  }

#if defined(_WIN32)
  static DWORD WINAPI thread_entry(LPVOID arg) {
    ((PrepPool *)arg)->worker_loop();
    return 0;
  }
#else
  static void *thread_entry(void *arg) {
    ((PrepPool *)arg)->worker_loop();
    return NULL;
  }
#endif

  bool start(int want_slots, bool _zero_copy, bool _can_parallel_ht, uint32_t _bufsize,
             uint64_t _filesize, HashKind _hk, uint64_t _sk0, uint64_t _sk1, InputSpool *_sp,
             HashTable *_ht) {
    if (want_slots < 2)
      return false;
    if (want_slots > kMaxSlots)
      want_slots = kMaxSlots;
    nslots = want_slots;
    zero_copy = _zero_copy;
    can_parallel_ht = _can_parallel_ht;
    bufsize = _bufsize;
    filesize = _filesize;
    nblocks = (filesize + bufsize - 1) / bufsize;
    hash_kind = _hk;
    sip_k0 = _sk0;
    sip_k1 = _sk1;
    spool = _sp;
    ht = _ht;

    if (!zero_copy) {
      for (int i = 0; i < nslots; i++) {
        slots[i].own_buf = (uint8_t *)malloc((size_t)bufsize + 1);
        if (!slots[i].own_buf) {
          cleanup();
          return false;
        }
      }
    }

#if defined(_WIN32)
    InitializeCriticalSection(&mu);
    InitializeConditionVariable(&cv);
#else
    pthread_mutex_init(&mu, NULL);
    pthread_cond_init(&cv, NULL);
#endif
    sync_init = true;

    int want_workers = std::min<int>(nslots - 1, kMaxWorkers);
    for (int i = 0; i < want_workers; i++) {
#if defined(_WIN32)
      HANDLE h = CreateThread(NULL, 0, thread_entry, this, 0, NULL);
      if (!h)
        break;
      threads[nworkers++] = h;
#else
      if (pthread_create(&threads[nworkers], NULL, thread_entry, this) != 0)
        break;
      nworkers++;
#endif
    }
    if (nworkers == 0) {
      cleanup();
      return false;
    }
    return true;
  }

  const PrepSlot *acquire_block(uint64_t b) {
    PrepSlot *s = &slots[b % (uint64_t)nslots];
    lock_mu();
    while (!s->ready || s->done_block != b)
      wait_cv();
    unlock_mu();
    return s;
  }

  void release_block(uint64_t b) {
    PrepSlot *s = &slots[b % (uint64_t)nslots];
    lock_mu();
    s->ready = false;
    next_consume = b + 1;
    wake_all();
    unlock_mu();
  }

  void cleanup() {
    if (sync_init) {
      lock_mu();
      stop = true;
      wake_all();
      unlock_mu();
      for (int i = 0; i < nworkers; i++) {
#if defined(_WIN32)
        if (threads[i]) {
          WaitForSingleObject(threads[i], INFINITE);
          CloseHandle(threads[i]);
          threads[i] = 0;
        }
#else
        pthread_join(threads[i], NULL);
#endif
      }
      nworkers = 0;
#if defined(_WIN32)
      DeleteCriticalSection(&mu);
#else
      pthread_cond_destroy(&cv);
      pthread_mutex_destroy(&mu);
#endif
      sync_init = false;
    }
    for (int i = 0; i < kMaxSlots; i++) {
      free(slots[i].own_buf);
      slots[i].own_buf = NULL;
    }
  }

  ~PrepPool() { cleanup(); }
};

} // namespace

int srep_parse_enc_method(const char *method, uint64_t *mem_hint_out, uint64_t *dict_out) {
  SrepParams p;
  int rc = parse_params(method, &p);
  if (rc != ENC_OK)
    return rc;
  if (dict_out)
    *dict_out = p.dictsize;
  if (mem_hint_out) {
    uint64_t est = (uint64_t)p.bufsize * 2u;
    if (p.dictsize > 0)
      est += p.dictsize + DictCompressor::estimate_mem(p.dictsize, p.dict_hashsize, p.dict_chunk);
    if (p.vm_mem_hint > est)
      est = p.vm_mem_hint;
    if (est == 0)
      est = 64ull << 20;
    *mem_hint_out = est;
  }
  return ENC_OK;
}

int srep_compress(SrepEncCallback *cb, void *aux, const SrepEncConfig *cfg) {
  if (!cb)
    return ENC_ERR;
  SrepEncConfig local;
  if (!cfg) {
    memset(&local, 0, sizeof(local));
    cfg = &local;
  }

  SrepParams p;
  int rc = parse_params(cfg->method, &p);
  if (rc != ENC_OK)
    return rc;

  const bool inmem_only = (p.method == 0);
  const bool cdc = (p.method == 1 || p.method == 2);
  const bool zpaq_cdc = (p.method == 2);
  const bool compare_digests = (p.method <= 3);
  const bool precompute_digests = (p.method == 3);

  const bool has_explicit_limit = (cfg->limit_comp_mem > 0);
  const uint64_t mem_budget = has_explicit_limit ? clamp_ram(cfg->limit_comp_mem) : kDefaultAutoSpoolCap;
  const uint64_t spool_cap = has_explicit_limit ? std::max<uint64_t>(mem_budget / 3, 65536)
                                                : kDefaultAutoSpoolCap;

  InputSpool spool;
  spool.temp_dir = cfg->temp_dir;
  {
    std::vector<uint8_t> rdbuf(65536);
    for (;;) {
      int got = cb("read", rdbuf.data(), (int)rdbuf.size(), aux);
      if (got < 0)
        return got;
      if (got == 0)
        break;
      rc = spool.append(rdbuf.data(), (size_t)got, spool_cap);
      if (rc != ENC_OK)
        return rc;
    }
  }
  rc = spool.finish_write();
  if (rc != ENC_OK)
    return rc;

  const uint64_t filesize = spool.size;

  /* Fit working buffers, HashTable, and DictCompressor under explicit -lc when given. */
  if (has_explicit_limit) {
    if (mem_budget < (256ull << 10))
      return ENC_MEM;
    if (p.bufsize > mem_budget / 4)
      p.bufsize = std::max<uint32_t>(65536u, rounddown_pow2_u32((uint32_t)(mem_budget / 4)));
    if (p.dictsize > 0) {
      uint64_t max_dict = (mem_budget > (uint64_t)p.bufsize * 2)
                              ? (mem_budget - (uint64_t)p.bufsize * 2) / 2
                              : (64ull << 10);
      if (p.dictsize > max_dict)
        p.dictsize = std::max<uint64_t>(64ull << 10, max_dict);
    }
    if (!spool.on_file) {
      uint64_t need_ht = HashTable::plan_mem(compare_digests, inmem_only, cdc, filesize, p.L,
                                             p.min_match, p.io_accelerator, p.accel * 8u);
      uint64_t need_dict = p.dictsize
                               ? (roundup_mult(p.dictsize, p.bufsize) + p.bufsize +
                                  DictCompressor::estimate_mem(p.dictsize, p.dict_hashsize, p.dict_chunk))
                               : p.bufsize;
      if (need_ht == UINT64_MAX || (uint64_t)spool.cap + need_ht + need_dict > mem_budget) {
        rc = spool.spill_to_file();
        if (rc != ENC_OK)
          return rc;
      }
    }
    /* First shed optional accelerators cleanly, then scale L if hash still exceeds -lc. */
    uint64_t dict_ram = p.dictsize
                            ? (roundup_mult(p.dictsize, p.bufsize) + p.bufsize +
                               DictCompressor::estimate_mem(p.dictsize, p.dict_hashsize, p.dict_chunk))
                            : p.bufsize;
    uint64_t ht_ram = HashTable::plan_mem(compare_digests, inmem_only, cdc, filesize, p.L,
                                          p.min_match, p.io_accelerator, p.accel * 8u);
    if (ht_ram == UINT64_MAX || ht_ram + dict_ram > mem_budget) {
      p.io_accelerator = -1;
      p.accel = 0;
      p.accelerator = 0;
      ht_ram = HashTable::plan_mem(compare_digests, inmem_only, cdc, filesize, p.L,
                                   p.min_match, -1, 0);
      while ((ht_ram == UINT64_MAX || ht_ram + dict_ram > mem_budget) && p.L < (16u << 20)) {
        if (p.bufsize > 256u << 10 && ht_ram + dict_ram > mem_budget) {
          p.bufsize = std::max<uint32_t>(65536u, p.bufsize / 2u);
          dict_ram = p.dictsize
                         ? (roundup_mult(p.dictsize, p.bufsize) + p.bufsize +
                            DictCompressor::estimate_mem(p.dictsize, p.dict_hashsize, p.dict_chunk))
                         : p.bufsize;
        }
        p.L *= 2u;
        if (!cdc && p.method != 5 && p.min_match < p.L)
          p.min_match = p.L;
        ht_ram = HashTable::plan_mem(compare_digests, inmem_only, cdc, filesize, p.L,
                                     p.min_match, -1, 0);
      }
      if (ht_ram == UINT64_MAX || ht_ram + dict_ram > mem_budget)
        return ENC_MEM;
    }
  } else {
    /* Even without explicit -lc, keep total_chunks within uint32 Chunk range. */
    while (HashTable::plan_mem(compare_digests, inmem_only, cdc, filesize, p.L,
                               p.min_match, p.io_accelerator, p.accel * 8u) == UINT64_MAX &&
           p.L < (16u << 20)) {
      p.L *= 2u;
      if (!cdc && p.method != 5 && p.min_match < p.L)
        p.min_match = p.L;
    }
  }

  /* Ensure bufsize >= 4 * L, and align fixed-chunk bufsize to a multiple of L
     so HashTable chunk index k = pos / L stays exact across block boundaries. */
  uint64_t min_buf64 = std::max<uint64_t>(65536ull, (uint64_t)p.L * 4ull);
  uint64_t b64 = std::max<uint64_t>(p.bufsize, min_buf64);
  if (!cdc) {
    b64 = roundup_mult(b64, p.L);
    if (b64 > (512ull << 20))
      b64 = ((512ull << 20) / p.L) * p.L;
    if (b64 < (uint64_t)p.L * 2ull)
      return ENC_METHOD;
  } else if (b64 > (512ull << 20)) {
    b64 = (512ull << 20);
  }
  p.bufsize = (uint32_t)b64;
  p.accelerator = clamp_accelerator(std::min(p.accelerator, p.L / 2u));

  const uint32_t base_len = p.dictsize ? std::min(p.min_match, p.dict_min_match) : p.min_match;
  const bool round_matches = (p.method == 3 && p.dictsize == 0 && p.L == base_len);
  const uint32_t futurelz_base_len = p.io_lz ? base_len : 0u;
  const uint32_t hash_num =
      (p.hash_kind == HASH_NONE) ? 1u
                                 : (p.hash_kind == HASH_SHA1 ? 2u : (p.hash_kind == HASH_SIPHASH ? 5u : 0u));
  const uint32_t hash_seed_size = (p.hash_kind == HASH_SIPHASH) ? 16u : 0u;
  const uint32_t hash_size = (p.hash_kind == HASH_SHA1) ? 20u : (p.hash_kind == HASH_SIPHASH ? 8u : 16u);
  const uint32_t block_header_size = 12u + hash_size;

  uint64_t sip_k0 = 0, sip_k1 = 0;
  uint8_t sip_seed[16];
  if (hash_seed_size) {
    fill_random_bytes(sip_seed, sizeof(sip_seed));
    sip_k0 = ld64(sip_seed);
    sip_k1 = ld64(sip_seed + 8);
  }

  /* 0x01 framing byte matching FreeArc C_External, plus 16-byte SREP archive header */
  if (!cfg->no_prefix) {
    uint8_t prefix = 0x01u;
    rc = emit_cb(cb, aux, &prefix, 1);
    if (rc != ENC_OK)
      return rc;
  }

  uint32_t fmt_ver = p.index_lz ? kFormatV4
                                : (p.future_lz ? kFormatV3 : (round_matches ? kFormatV1 : kFormatV2));
  uint8_t arc_hdr[16];
  st32(arc_hdr + 0, kBulatSig);
  st32(arc_hdr + 4, kSrepSig);
  st32(arc_hdr + 8,
       fmt_ver | (hash_num << 8) | (hash_seed_size << 16) | (((uint32_t)(hash_size - 16u) & 255u) << 24));
  st32(arc_hdr + 12, futurelz_base_len);
  rc = emit_cb(cb, aux, arc_hdr, sizeof(arc_hdr));
  if (rc != ENC_OK)
    return rc;
  if (hash_seed_size) {
    rc = emit_cb(cb, aux, sip_seed, hash_seed_size);
    if (rc != ENC_OK)
      return rc;
  }

  if (filesize == 0) {
    if (p.index_lz) {
      uint8_t foot[kFooterSize];
      st32(foot + 0, 0u);
      st32(foot + 4, 0u);
      st32(foot + 8, kFooterSize);
      st32(foot + 12, kFooterV1);
      st32(foot + 16, ~kSrepSig);
      st32(foot + 20, ~kBulatSig);
      return emit_cb(cb, aux, foot, kFooterSize);
    }
    return ENC_OK;
  }

  HashTable ht;
  rc = ht.init(round_matches, compare_digests, precompute_digests, inmem_only, cdc, p.L,
               p.min_match, p.io_accelerator, p.accel * 8u, &spool, filesize);
  if (rc != ENC_OK)
    return rc;

  DictCompressor inmem;
  rc = inmem.init(p.dictsize, p.dict_hashsize, p.dict_min_match, p.dict_chunk, base_len);
  if (rc != ENC_OK)
    return rc;

  /* Zero-copy directly from spool.mem when entire input fits in RAM and no dict ring is needed. */
  const bool zero_copy_spool = (!spool.on_file && p.dictsize == 0);
  const int req_threads = std::min(4, std::max(1, p.threads > 0 ? p.threads : (cfg->threads > 0 ? cfg->threads : 1)));
  const uint64_t nblocks = (filesize + p.bufsize - 1) / p.bufsize;
  const bool can_parallel_ht = (!ht.cdc && (p.bufsize % p.L == 0));

  int want_slots = 1;
  if (req_threads >= 2 && p.dictsize == 0 && nblocks >= 2) {
    int target_slots = (int)std::min<uint64_t>((uint64_t)req_threads, nblocks);
    if (zero_copy_spool || !has_explicit_limit) {
      want_slots = target_slots;
    } else {
      uint64_t ht_mem = HashTable::plan_mem(compare_digests, inmem_only, cdc, filesize, p.L,
                                            p.min_match, p.io_accelerator, p.accel * 8u);
      uint64_t base_used = ht_mem + p.bufsize;
      uint64_t avail = (mem_budget > base_used) ? (mem_budget - base_used) : 0;
      int extra = (int)std::min<uint64_t>((uint64_t)(target_slots - 1), avail / p.bufsize);
      want_slots = 1 + std::max(0, extra);
    }
  }

  PrepPool prep_pool;
  const bool use_pool = prep_pool.start(want_slots, zero_copy_spool, can_parallel_ht, p.bufsize,
                                        filesize, p.hash_kind, sip_k0, sip_k1, &spool, &ht);

  uint64_t ring64 = p.dictsize ? roundup_mult(p.dictsize, p.bufsize) : 0;
  if (ring64 > (uint64_t)SIZE_MAX / 2 - p.bufsize)
    return ENC_MEM;
  size_t dict_ring_size = (size_t)ring64 + (size_t)p.bufsize;
  struct FreeGuard {
    uint8_t *ptr;
    FreeGuard(uint8_t *x = NULL) : ptr(x) {}
    ~FreeGuard() { free(ptr); }
    void reset(uint8_t *x = NULL) { free(ptr); ptr = x; }
  };
  FreeGuard ring_guard((zero_copy_spool || use_pool) ? NULL
                                                    : (uint8_t *)malloc(dict_ring_size + 1));
  uint8_t *ring_buf = ring_guard.ptr;
  if (!zero_copy_spool && !use_pool && !ring_buf)
    return ENC_MEM;

  static const uint32_t kInmemPrefetch = 100;
  std::vector<size_t> inmem_hashptr(p.dictsize ? ((p.bufsize / inmem.L + kInmemPrefetch) * 2u) : 1u);
  std::vector<uint32_t> aux_stat;
  std::vector<uint32_t> statbuf;
  std::vector<uint8_t> outbuf;
  std::vector<CompBlock> blocks;
  uint64_t lz_matches_count = 0;

  /* ---------------- PASS 1 ---------------- */
  uint64_t pos = 0;
  size_t buf_off = 0;
  uint64_t block_idx = 0;
  while (pos < filesize) {
    uint32_t blen = (uint32_t)std::min<uint64_t>(p.bufsize, filesize - pos);
    const uint8_t *cur_buf = NULL;
    uint8_t hash_digest[20];
    if (use_pool) {
      const PrepSlot *slot = prep_pool.acquire_block(block_idx);
      if (slot->rc != ENC_OK)
        return slot->rc;
      cur_buf = slot->data;
      memcpy(hash_digest, slot->hash_digest, sizeof(hash_digest));
      if (!can_parallel_ht)
        ht.prepare_buffer(pos, cur_buf, blen);
    } else {
      if (zero_copy_spool) {
        cur_buf = spool.mem + pos;
      } else {
        uint8_t *dst_buf = ring_buf + buf_off;
        rc = spool.read_at(pos, dst_buf, blen);
        if (rc != ENC_OK)
          return rc;
        cur_buf = dst_buf;
      }
      compute_block_digest(p.hash_kind, sip_k0, sip_k1, cur_buf, blen, hash_digest);
      ht.prepare_buffer(pos, cur_buf, blen);
      if (p.dictsize > 0)
        inmem.prepare(inmem_hashptr.data(), cur_buf, blen, kInmemPrefetch);
    }

    uint32_t literal_bytes = blen;
    inmem.compress_block(ring_buf, dict_ring_size, cur_buf, blen, inmem_hashptr.data(),
                         literal_bytes, inmem_only ? statbuf : aux_stat, kInmemPrefetch);

    if (inmem_only) {
      /* Match stats already in statbuf */
    } else if (cdc) {
      compress_cdc_block(zpaq_cdc, p.L, p.min_match, pos, ht, cur_buf, (int)blen, literal_bytes,
                         statbuf);
    } else {
      dispatch_compress(p.accelerator, round_matches, p.L, p.min_match, base_len, pos, ht, cur_buf,
                        (int)blen, literal_bytes, aux_stat, statbuf);
    }

    uint32_t stat_bytes = (uint32_t)(statbuf.size() * sizeof(uint32_t));
    uint8_t blk_hdr[32];
    st32(blk_hdr + 0, literal_bytes);
    st32(blk_hdr + 4, blen);
    st32(blk_hdr + 8, p.index_lz ? 0u : stat_bytes);
    memcpy(blk_hdr + 12, hash_digest, hash_size);

    if (!p.future_lz) {
      rc = emit_cb(cb, aux, blk_hdr, block_header_size);
      if (rc == ENC_OK && p.io_lz && stat_bytes > 0)
        rc = emit_cb(cb, aux, statbuf.data(), stat_bytes);
      if (rc == ENC_OK)
        rc = emit_literals(cb, aux, cur_buf, blen, statbuf, round_matches, base_len, outbuf);
      if (rc != ENC_OK)
        return rc;
    }

    if (p.future_lz || p.index_lz) {
      CompBlock cb_rec;
      cb_rec.start = pos;
      cb_rec.end = pos + blen;
      cb_rec.size = blen;
      cb_rec.literal_bytes = literal_bytes;
      if (p.future_lz)
        cb_rec.header.assign(blk_hdr, blk_hdr + block_header_size);
      cb_rec.stat = statbuf;
      blocks.push_back(std::move(cb_rec));
      uint32_t spm = round_matches ? 3u : 4u;
      lz_matches_count += statbuf.size() / spm;
    }

    if (use_pool)
      prep_pool.release_block(block_idx);

    pos += blen;
    block_idx++;
    buf_off = (buf_off + p.bufsize) % dict_ring_size;
  }

  prep_pool.cleanup();
  ring_guard.reset();
  ring_buf = NULL;

  /* Free Pass 1 tables before Pass 2 allocations so peak RAM stays under -lc. */
  ht.release();
  inmem.release();
  std::vector<size_t>().swap(inmem_hashptr);
  std::vector<uint32_t>().swap(aux_stat);
  std::vector<uint32_t>().swap(statbuf);

  /* ---------------- PASS 2 (FUTURE_LZ / INDEX_LZ) ---------------- */
  if (p.future_lz || p.index_lz) {
    if (lz_matches_count > ((uint64_t)SIZE_MAX / 2) / sizeof(LzMatch) - 1u)
      return ENC_MEM;
    struct MatchArrGuard {
      LzMatch *ptr;
      MatchArrGuard(LzMatch *x = NULL) : ptr(x) {}
      ~MatchArrGuard() { free(ptr); }
    };
    MatchArrGuard lzm_guard((LzMatch *)malloc((size_t)(lz_matches_count + 1u) * sizeof(LzMatch)));
    LzMatch *lz_matches = lzm_guard.ptr;
    if (!lz_matches)
      return ENC_MEM;
    size_t mi = 0;
    for (size_t bi = 0; bi < blocks.size(); bi++) {
      CompBlock &blk = blocks[bi];
      uint64_t bpos = blk.start;
      const uint32_t *sp = blk.stat.data();
      const uint32_t *send = sp + blk.stat.size();
      const unsigned spm = round_matches ? 3u : 4u;
      while ((size_t)(send - sp) >= spm) {
        uint32_t lit_len = 0;
        LzMatch m;
        dec_stat(sp, round_matches, base_len, bpos, &lit_len, &m);
        lz_matches[mi++] = m;
        bpos += lit_len + m.len;
      }
      if (!p.future_lz)
        std::vector<uint32_t>().swap(blk.stat);
    }
    std::sort(lz_matches, lz_matches + (ptrdiff_t)mi,
              [](const LzMatch &a, const LzMatch &b) {
                if (a.src != b.src)
                  return a.src < b.src;
                return a.dest < b.dest;
              });
    lz_matches[mi].src = filesize;

    std::vector<uint32_t> stat2;
    std::vector<uint32_t> statsize_buf;
    if (p.index_lz)
      statsize_buf.reserve(blocks.size());
    FreeGuard p2_guard((p.future_lz && !zero_copy_spool) ? (uint8_t *)malloc(p.bufsize) : NULL);
    if (p.future_lz && !zero_copy_spool && !p2_guard.ptr)
      return ENC_MEM;
    uint8_t *pass2_inbuf = p2_guard.ptr;
    uint64_t total_stat_size = 0;

    size_t idx = 0;
    for (size_t bi = 0; bi < blocks.size(); bi++) {
      CompBlock &blk = blocks[bi];
      stat2.clear();
      uint64_t bpos = blk.start;
      size_t saved_i = idx;
      bool prefix_skip = true;

      for (; lz_matches[idx].src < blk.end; idx++) {
        if (lz_matches[idx].src + lz_matches[idx].len <= blk.start) {
          if (prefix_skip)
            saved_i = idx + 1;
          continue;
        }
        prefix_skip = false;
        uint64_t src = std::max(lz_matches[idx].src, blk.start);
        uint64_t len64 = lz_matches[idx].len - (src - lz_matches[idx].src);
        len64 = std::min(len64, blk.end - src);
        emit_stat(stat2, false, futurelz_base_len, (uint32_t)(src - bpos),
                  lz_matches[idx].dest - lz_matches[idx].src, (uint32_t)len64);
        bpos = src;
      }
      idx = saved_i;

      uint32_t stat2_bytes = (uint32_t)(stat2.size() * sizeof(uint32_t));
      total_stat_size += stat2_bytes;

      if (p.future_lz) {
        st32(blk.header.data() + 8, stat2_bytes);
        rc = emit_cb(cb, aux, blk.header.data(), block_header_size);
        if (rc == ENC_OK && stat2_bytes > 0)
          rc = emit_cb(cb, aux, stat2.data(), stat2_bytes);
        const uint8_t *p2buf = zero_copy_spool ? (spool.mem + blk.start) : pass2_inbuf;
        if (rc == ENC_OK && !zero_copy_spool)
          rc = spool.read_at(blk.start, pass2_inbuf, blk.size);
        if (rc == ENC_OK)
          rc = emit_literals(cb, aux, p2buf, blk.size, blk.stat, round_matches,
                             base_len, outbuf);
        if (rc != ENC_OK)
          return rc;
      } else {
        if (stat2_bytes > 0) {
          rc = emit_cb(cb, aux, stat2.data(), stat2_bytes);
          if (rc != ENC_OK)
            return rc;
        }
        statsize_buf.push_back(stat2_bytes);
      }
    }

    if (p.index_lz) {
      uint32_t statsize_bytes = (uint32_t)(statsize_buf.size() * sizeof(uint32_t));
      if (statsize_bytes > 0) {
        rc = emit_cb(cb, aux, statsize_buf.data(), statsize_bytes);
        if (rc != ENC_OK)
          return rc;
      }
      uint8_t foot[kFooterSize];
      st32(foot + 0, (uint32_t)total_stat_size);
      st32(foot + 4, (uint32_t)(total_stat_size >> 32));
      st32(foot + 8, kFooterSize + statsize_bytes);
      st32(foot + 12, kFooterV1);
      st32(foot + 16, ~kSrepSig);
      st32(foot + 20, ~kBulatSig);
      rc = emit_cb(cb, aux, foot, kFooterSize);
      if (rc != ENC_OK)
        return rc;
    }
  }

  return ENC_OK;
}

#endif /* !defined(FREEARC_DECOMPRESS_ONLY) */
