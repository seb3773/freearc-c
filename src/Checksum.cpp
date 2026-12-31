#include "Checksum.h"

#ifdef _WIN32
#include "WinCompat.h"
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdint.h>

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#include <immintrin.h>
#elif (defined(__aarch64__) || defined(_M_ARM64)) && (defined(__GNUC__) || defined(__clang__))
#include <arm_neon.h>
#if defined(__linux__)
#include <sys/auxv.h>
#ifndef HWCAP_SHA2
#define HWCAP_SHA2 (1UL << 6)
#endif
#endif
#endif

#ifdef _MSC_VER
#define CSUM_STRCASECMP _stricmp
#define CSUM_STRNCASECMP _strnicmp
#else
#include <strings.h>
#define CSUM_STRCASECMP strcasecmp
#define CSUM_STRNCASECMP strncasecmp
#endif

namespace {

static const size_t kMaxSidecarBytes = 65536;
static const size_t kIoBufferBytes   = 131072;

static inline uint32_t rotr32(uint32_t x, unsigned n) {
  return (x >> n) | (x << (32U - n));
}

static inline uint32_t rotl32(uint32_t x, unsigned n) {
  return (x << n) | (x >> (32U - n));
}

static inline uint32_t load_le32(const uint8_t *p) {
  uint32_t v;
  memcpy(&v, p, 4);
#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  v = ((v & 0xFF000000U) >> 24) | ((v & 0x00FF0000U) >> 8) |
      ((v & 0x0000FF00U) << 8)  | ((v & 0x000000FFU) << 24);
#endif
  return v;
}

static inline uint32_t load_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline void store_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFU);
  p[1] = (uint8_t)((v >> 8) & 0xFFU);
  p[2] = (uint8_t)((v >> 16) & 0xFFU);
  p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static inline void store_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)((v >> 24) & 0xFFU);
  p[1] = (uint8_t)((v >> 16) & 0xFFU);
  p[2] = (uint8_t)((v >> 8) & 0xFFU);
  p[3] = (uint8_t)(v & 0xFFU);
}

/* ---------- MD5 (RFC 1321) ---------- */
struct Md5Ctx {
  uint32_t state[4];
  uint64_t total_bytes;
  uint8_t  buf[64];
  size_t   buf_len;
};

static void md5_init(Md5Ctx *c) {
  c->state[0] = 0x67452301U;
  c->state[1] = 0xEFCDAB89U;
  c->state[2] = 0x98BADCFEU;
  c->state[3] = 0x10325476U;
  c->total_bytes = 0;
  c->buf_len = 0;
}

static void md5_transform(uint32_t state[4], const uint8_t block[64]) {
  const uint32_t m0  = load_le32(block +  0), m1  = load_le32(block +  4);
  const uint32_t m2  = load_le32(block +  8), m3  = load_le32(block + 12);
  const uint32_t m4  = load_le32(block + 16), m5  = load_le32(block + 20);
  const uint32_t m6  = load_le32(block + 24), m7  = load_le32(block + 28);
  const uint32_t m8  = load_le32(block + 32), m9  = load_le32(block + 36);
  const uint32_t m10 = load_le32(block + 40), m11 = load_le32(block + 44);
  const uint32_t m12 = load_le32(block + 48), m13 = load_le32(block + 52);
  const uint32_t m14 = load_le32(block + 56), m15 = load_le32(block + 60);

  uint32_t a = state[0], b = state[1], c = state[2], d = state[3];

  /* Single-buffer ILP schedule (animetosho/md5-optimisation principles):
     pre-add next step's (m + K) onto `d` while `rotl32` finishes on `a`,
     and pre-combine `c` and `d` before depending on `b`. */
#define MD5_R1(a_, b_, c_, d_, s_, mk_next_) do { \
    uint32_t cd_ = (c_) ^ (d_);                   \
    (a_) += (d_) ^ ((b_) & cd_);                  \
    (d_) += (mk_next_);                           \
    (a_) = rotl32((a_), (s_)) + (b_);             \
  } while (0)

#define MD5_R2(a_, b_, c_, d_, s_, mk_next_) do { \
    uint32_t nd_ = ~(d_);                         \
    uint32_t cnd_ = (c_) & nd_;                   \
    (a_) += cnd_ | ((b_) & (d_));                 \
    (d_) += (mk_next_);                           \
    (a_) = rotl32((a_), (s_)) + (b_);             \
  } while (0)

#define MD5_R3(a_, b_, c_, d_, s_, mk_next_) do { \
    uint32_t cd_ = (c_) ^ (d_);                   \
    (a_) += (b_) ^ cd_;                           \
    (d_) += (mk_next_);                           \
    (a_) = rotl32((a_), (s_)) + (b_);             \
  } while (0)

#define MD5_R4(a_, b_, c_, d_, s_, mk_next_) do { \
    uint32_t nd_ = ~(d_);                         \
    (a_) += (c_) ^ ((b_) | nd_);                  \
    (d_) += (mk_next_);                           \
    (a_) = rotl32((a_), (s_)) + (b_);             \
  } while (0)

  a += m0 + 0xd76aa478U;
  MD5_R1(a, b, c, d,  7, m1  + 0xe8c7b756U);
  MD5_R1(d, a, b, c, 12, m2  + 0x242070dbU);
  MD5_R1(c, d, a, b, 17, m3  + 0xc1bdceeeU);
  MD5_R1(b, c, d, a, 22, m4  + 0xf57c0fafU);
  MD5_R1(a, b, c, d,  7, m5  + 0x4787c62aU);
  MD5_R1(d, a, b, c, 12, m6  + 0xa8304613U);
  MD5_R1(c, d, a, b, 17, m7  + 0xfd469501U);
  MD5_R1(b, c, d, a, 22, m8  + 0x698098d8U);
  MD5_R1(a, b, c, d,  7, m9  + 0x8b44f7afU);
  MD5_R1(d, a, b, c, 12, m10 + 0xffff5bb1U);
  MD5_R1(c, d, a, b, 17, m11 + 0x895cd7beU);
  MD5_R1(b, c, d, a, 22, m12 + 0x6b901122U);
  MD5_R1(a, b, c, d,  7, m13 + 0xfd987193U);
  MD5_R1(d, a, b, c, 12, m14 + 0xa679438eU);
  MD5_R1(c, d, a, b, 17, m15 + 0x49b40821U);
  MD5_R1(b, c, d, a, 22, m1  + 0xf61e2562U);

  MD5_R2(a, b, c, d,  5, m6  + 0xc040b340U);
  MD5_R2(d, a, b, c,  9, m11 + 0x265e5a51U);
  MD5_R2(c, d, a, b, 14, m0  + 0xe9b6c7aaU);
  MD5_R2(b, c, d, a, 20, m5  + 0xd62f105dU);
  MD5_R2(a, b, c, d,  5, m10 + 0x02441453U);
  MD5_R2(d, a, b, c,  9, m15 + 0xd8a1e681U);
  MD5_R2(c, d, a, b, 14, m4  + 0xe7d3fbc8U);
  MD5_R2(b, c, d, a, 20, m9  + 0x21e1cde6U);
  MD5_R2(a, b, c, d,  5, m14 + 0xc33707d6U);
  MD5_R2(d, a, b, c,  9, m3  + 0xf4d50d87U);
  MD5_R2(c, d, a, b, 14, m8  + 0x455a14edU);
  MD5_R2(b, c, d, a, 20, m13 + 0xa9e3e905U);
  MD5_R2(a, b, c, d,  5, m2  + 0xfcefa3f8U);
  MD5_R2(d, a, b, c,  9, m7  + 0x676f02d9U);
  MD5_R2(c, d, a, b, 14, m12 + 0x8d2a4c8aU);
  MD5_R2(b, c, d, a, 20, m5  + 0xfffa3942U);

  MD5_R3(a, b, c, d,  4, m8  + 0x8771f681U);
  MD5_R3(d, a, b, c, 11, m11 + 0x6d9d6122U);
  MD5_R3(c, d, a, b, 16, m14 + 0xfde5380cU);
  MD5_R3(b, c, d, a, 23, m1  + 0xa4beea44U);
  MD5_R3(a, b, c, d,  4, m4  + 0x4bdecfa9U);
  MD5_R3(d, a, b, c, 11, m7  + 0xf6bb4b60U);
  MD5_R3(c, d, a, b, 16, m10 + 0xbebfbc70U);
  MD5_R3(b, c, d, a, 23, m13 + 0x289b7ec6U);
  MD5_R3(a, b, c, d,  4, m0  + 0xeaa127faU);
  MD5_R3(d, a, b, c, 11, m3  + 0xd4ef3085U);
  MD5_R3(c, d, a, b, 16, m6  + 0x04881d05U);
  MD5_R3(b, c, d, a, 23, m9  + 0xd9d4d039U);
  MD5_R3(a, b, c, d,  4, m12 + 0xe6db99e5U);
  MD5_R3(d, a, b, c, 11, m15 + 0x1fa27cf8U);
  MD5_R3(c, d, a, b, 16, m2  + 0xc4ac5665U);
  MD5_R3(b, c, d, a, 23, m0  + 0xf4292244U);

  MD5_R4(a, b, c, d,  6, m7  + 0x432aff97U);
  MD5_R4(d, a, b, c, 10, m14 + 0xab9423a7U);
  MD5_R4(c, d, a, b, 15, m5  + 0xfc93a039U);
  MD5_R4(b, c, d, a, 21, m12 + 0x655b59c3U);
  MD5_R4(a, b, c, d,  6, m3  + 0x8f0ccc92U);
  MD5_R4(d, a, b, c, 10, m10 + 0xffeff47dU);
  MD5_R4(c, d, a, b, 15, m1  + 0x85845dd1U);
  MD5_R4(b, c, d, a, 21, m8  + 0x6fa87e4fU);
  MD5_R4(a, b, c, d,  6, m15 + 0xfe2ce6e0U);
  MD5_R4(d, a, b, c, 10, m6  + 0xa3014314U);
  MD5_R4(c, d, a, b, 15, m13 + 0x4e0811a1U);
  MD5_R4(b, c, d, a, 21, m4  + 0xf7537e82U);
  MD5_R4(a, b, c, d,  6, m11 + 0xbd3af235U);
  MD5_R4(d, a, b, c, 10, m2  + 0x2ad7d2bbU);
  MD5_R4(c, d, a, b, 15, m9  + 0xeb86d391U);
  /* Final round (63): no next mk to preload */
  {
    uint32_t nd_ = ~a;
    b += d ^ (c | nd_);
    b = rotl32(b, 21) + c;
  }

#undef MD5_R1
#undef MD5_R2
#undef MD5_R3
#undef MD5_R4

  state[0] += a; state[1] += b; state[2] += c; state[3] += d;
}

static void md5_update(Md5Ctx *c, const uint8_t *data, size_t len) {
  c->total_bytes += (uint64_t)len;
  size_t off = 0;
  if (c->buf_len > 0) {
    size_t take = 64 - c->buf_len;
    if (take > len) take = len;
    memcpy(c->buf + c->buf_len, data, take);
    c->buf_len += take;
    off += take;
    if (c->buf_len == 64) {
      md5_transform(c->state, c->buf);
      c->buf_len = 0;
    }
  }
  while (off + 64 <= len) {
    md5_transform(c->state, data + off);
    off += 64;
  }
  if (off < len) {
    c->buf_len = len - off;
    memcpy(c->buf, data + off, c->buf_len);
  }
}

static void md5_final(Md5Ctx *c, uint8_t out[16]) {
  uint64_t total_bits = c->total_bytes * 8ULL;
  uint8_t pad = 0x80;
  md5_update(c, &pad, 1);
  pad = 0x00;
  while (c->buf_len != 56)
    md5_update(c, &pad, 1);
  uint8_t len_le[8];
  store_le32(len_le,     (uint32_t)(total_bits & 0xFFFFFFFFULL));
  store_le32(len_le + 4, (uint32_t)(total_bits >> 32));
  md5_update(c, len_le, 8);
  for (int i = 0; i < 4; i++)
    store_le32(out + i * 4, c->state[i]);
}

/* ---------- SHA-256 (FIPS 180-4) ---------- */
struct Sha256Ctx {
  uint32_t state[8];
  uint64_t total_bytes;
  uint8_t  buf[64];
  size_t   buf_len;
};

static void sha256_init(Sha256Ctx *c) {
  c->state[0] = 0x6a09e667U;
  c->state[1] = 0xbb67ae85U;
  c->state[2] = 0x3c6ef372U;
  c->state[3] = 0xa54ff53aU;
  c->state[4] = 0x510e527fU;
  c->state[5] = 0x9b05688cU;
  c->state[6] = 0x1f83d9abU;
  c->state[7] = 0x5be0cd19U;
  c->total_bytes = 0;
  c->buf_len = 0;
}

static const uint32_t kSha256K[64] = {
  0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
  0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
  0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
  0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
  0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
  0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
  0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
  0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
  0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
  0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
  0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
  0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
  0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
  0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
  0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
  0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
};

static void sha256_blocks_scalar(uint32_t state[8], const uint8_t *blocks, size_t nblocks) {
  for (size_t b = 0; b < nblocks; b++) {
    const uint8_t *block = blocks + b * 64;
    uint32_t W[64];
    for (int i = 0; i < 16; i++)
      W[i] = load_be32(block + i * 4);
    for (int i = 16; i < 64; i++) {
      uint32_t s0 = rotr32(W[i - 15], 7) ^ rotr32(W[i - 15], 18) ^ (W[i - 15] >> 3);
      uint32_t s1 = rotr32(W[i - 2], 17) ^ rotr32(W[i - 2], 19)  ^ (W[i - 2] >> 10);
      W[i] = W[i - 16] + s0 + W[i - 7] + s1;
    }

    uint32_t va = state[0], vb = state[1], vc = state[2], vd = state[3];
    uint32_t ve = state[4], vf = state[5], vg = state[6], vh = state[7];
    for (int i = 0; i < 64; i++) {
      uint32_t S1 = rotr32(ve, 6) ^ rotr32(ve, 11) ^ rotr32(ve, 25);
      uint32_t ch = (ve & vf) ^ ((~ve) & vg);
      uint32_t t1 = vh + S1 + ch + kSha256K[i] + W[i];
      uint32_t S0 = rotr32(va, 2) ^ rotr32(va, 13) ^ rotr32(va, 22);
      uint32_t maj = (va & vb) ^ (va & vc) ^ (vb & vc);
      uint32_t t2 = S0 + maj;
      vh = vg; vg = vf; vf = ve; ve = vd + t1;
      vd = vc; vc = vb; vb = va; va = t1 + t2;
    }
    state[0] += va; state[1] += vb; state[2] += vc; state[3] += vd;
    state[4] += ve; state[5] += vf; state[6] += vg; state[7] += vh;
  }
}

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
static bool cpu_has_shani() {
  static int cached = -1;
  int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
  if (v >= 0) return v != 0;
  unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
  bool ok = false;
  if (__get_cpuid_max(0, NULL) >= 7) {
    __get_cpuid_count(1, 0, &eax, &ebx, &ecx, &edx);
    if ((ecx & (1U << 9)) && (ecx & (1U << 19))) { /* SSSE3 + SSE4.1 */
      __get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx);
      ok = (ebx & (1U << 29)) != 0;                /* SHA */
    }
  }
  __atomic_store_n(&cached, ok ? 1 : 0, __ATOMIC_RELAXED);
  return ok;
}

__attribute__((target("sha,sse4.1,ssse3")))
static void sha256_blocks_shani(uint32_t state[8], const uint8_t *blocks, size_t nblocks) {
  __m128i STATE0 = _mm_set_epi32((int)state[0], (int)state[1], (int)state[4], (int)state[5]);
  __m128i STATE1 = _mm_set_epi32((int)state[2], (int)state[3], (int)state[6], (int)state[7]);
  const __m128i BSWAP = _mm_set_epi64x(0x0c0d0e0f08090a0bULL, 0x0405060700010203ULL);

  for (size_t b = 0; b < nblocks; b++) {
    const uint8_t *blk = blocks + b * 64;
    const __m128i ABEF_SAVE = STATE0;
    const __m128i CDGH_SAVE = STATE1;

    __m128i MSG0 = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(blk +  0)), BSWAP);
    __m128i MSG1 = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(blk + 16)), BSWAP);
    __m128i MSG2 = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(blk + 32)), BSWAP);
    __m128i MSG3 = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(blk + 48)), BSWAP);
    __m128i MSG, TMP;

#define SHANI_4RNDS(M_, IDX_) do {                                        \
      MSG    = _mm_add_epi32((M_), _mm_loadu_si128((const __m128i *)&kSha256K[(IDX_)])); \
      STATE1 = _mm_sha256rnds2_epu32(STATE1, STATE0, MSG);               \
      MSG    = _mm_shuffle_epi32(MSG, 0x0E);                              \
      STATE0 = _mm_sha256rnds2_epu32(STATE0, STATE1, MSG);               \
    } while (0)

#define SHANI_STEP(M0_, M1_, M2_, M3_, IDX_) do {                         \
      SHANI_4RNDS((M0_), (IDX_));                                         \
      (M0_) = _mm_sha256msg1_epu32((M0_), (M1_));                         \
      TMP   = _mm_alignr_epi8((M3_), (M2_), 4);                           \
      (M0_) = _mm_add_epi32((M0_), TMP);                                  \
      (M0_) = _mm_sha256msg2_epu32((M0_), (M3_));                         \
    } while (0)

    SHANI_STEP(MSG0, MSG1, MSG2, MSG3,  0);
    SHANI_STEP(MSG1, MSG2, MSG3, MSG0,  4);
    SHANI_STEP(MSG2, MSG3, MSG0, MSG1,  8);
    SHANI_STEP(MSG3, MSG0, MSG1, MSG2, 12);

    SHANI_STEP(MSG0, MSG1, MSG2, MSG3, 16);
    SHANI_STEP(MSG1, MSG2, MSG3, MSG0, 20);
    SHANI_STEP(MSG2, MSG3, MSG0, MSG1, 24);
    SHANI_STEP(MSG3, MSG0, MSG1, MSG2, 28);

    SHANI_STEP(MSG0, MSG1, MSG2, MSG3, 32);
    SHANI_STEP(MSG1, MSG2, MSG3, MSG0, 36);
    SHANI_STEP(MSG2, MSG3, MSG0, MSG1, 40);
    SHANI_STEP(MSG3, MSG0, MSG1, MSG2, 44);

    SHANI_4RNDS(MSG0, 48);
    SHANI_4RNDS(MSG1, 52);
    SHANI_4RNDS(MSG2, 56);
    SHANI_4RNDS(MSG3, 60);

#undef SHANI_STEP
#undef SHANI_4RNDS

    STATE0 = _mm_add_epi32(STATE0, ABEF_SAVE);
    STATE1 = _mm_add_epi32(STATE1, CDGH_SAVE);
  }

  state[0] = (uint32_t)_mm_extract_epi32(STATE0, 3);
  state[1] = (uint32_t)_mm_extract_epi32(STATE0, 2);
  state[4] = (uint32_t)_mm_extract_epi32(STATE0, 1);
  state[5] = (uint32_t)_mm_extract_epi32(STATE0, 0);
  state[2] = (uint32_t)_mm_extract_epi32(STATE1, 3);
  state[3] = (uint32_t)_mm_extract_epi32(STATE1, 2);
  state[6] = (uint32_t)_mm_extract_epi32(STATE1, 1);
  state[7] = (uint32_t)_mm_extract_epi32(STATE1, 0);
}
#elif (defined(__aarch64__) || defined(_M_ARM64)) && (defined(__GNUC__) || defined(__clang__))
static bool cpu_has_arm64_sha2() {
  static int cached = -1;
  int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
  if (v >= 0) return v != 0;
  bool ok = false;
#if defined(__linux__)
  ok = (getauxval(AT_HWCAP) & HWCAP_SHA2) != 0;
#elif defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_SHA2)
  ok = true;
#endif
  __atomic_store_n(&cached, ok ? 1 : 0, __ATOMIC_RELAXED);
  return ok;
}

__attribute__((target("+crypto")))
static void sha256_blocks_arm64(uint32_t state[8], const uint8_t *blocks, size_t nblocks) {
  uint32x4_t abcd = vld1q_u32(&state[0]);
  uint32x4_t efgh = vld1q_u32(&state[4]);

  for (size_t b = 0; b < nblocks; b++) {
    const uint8_t *blk = blocks + b * 64;
    const uint32x4_t abcd_save = abcd;
    const uint32x4_t efgh_save = efgh;

    uint32x4_t w0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(blk +  0)));
    uint32x4_t w1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(blk + 16)));
    uint32x4_t w2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(blk + 32)));
    uint32x4_t w3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(blk + 48)));
    uint32x4_t t, old_abcd;

#define ARM_SHA_4RNDS(W_, IDX_) do {                      \
      t        = vaddq_u32((W_), vld1q_u32(&kSha256K[(IDX_)])); \
      old_abcd = abcd;                                    \
      abcd     = vsha256hq_u32(abcd, efgh, t);            \
      efgh     = vsha256h2q_u32(efgh, old_abcd, t);       \
    } while (0)

#define ARM_SHA_STEP(W0_, W1_, W2_, W3_, IDX_) do {       \
      ARM_SHA_4RNDS((W0_), (IDX_));                       \
      (W0_) = vsha256su1q_u32(vsha256su0q_u32((W0_), (W1_)), (W2_), (W3_)); \
    } while (0)

    ARM_SHA_STEP(w0, w1, w2, w3,  0);
    ARM_SHA_STEP(w1, w2, w3, w0,  4);
    ARM_SHA_STEP(w2, w3, w0, w1,  8);
    ARM_SHA_STEP(w3, w0, w1, w2, 12);

    ARM_SHA_STEP(w0, w1, w2, w3, 16);
    ARM_SHA_STEP(w1, w2, w3, w0, 20);
    ARM_SHA_STEP(w2, w3, w0, w1, 24);
    ARM_SHA_STEP(w3, w0, w1, w2, 28);

    ARM_SHA_STEP(w0, w1, w2, w3, 32);
    ARM_SHA_STEP(w1, w2, w3, w0, 36);
    ARM_SHA_STEP(w2, w3, w0, w1, 40);
    ARM_SHA_STEP(w3, w0, w1, w2, 44);

    ARM_SHA_4RNDS(w0, 48);
    ARM_SHA_4RNDS(w1, 52);
    ARM_SHA_4RNDS(w2, 56);
    ARM_SHA_4RNDS(w3, 60);

#undef ARM_SHA_STEP
#undef ARM_SHA_4RNDS

    abcd = vaddq_u32(abcd, abcd_save);
    efgh = vaddq_u32(efgh, efgh_save);
  }

  vst1q_u32(&state[0], abcd);
  vst1q_u32(&state[4], efgh);
}
#endif

static void sha256_blocks(uint32_t state[8], const uint8_t *blocks, size_t nblocks) {
  if (nblocks == 0) return;
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
  if (cpu_has_shani()) {
    sha256_blocks_shani(state, blocks, nblocks);
    return;
  }
#elif (defined(__aarch64__) || defined(_M_ARM64)) && (defined(__GNUC__) || defined(__clang__))
  if (cpu_has_arm64_sha2()) {
    sha256_blocks_arm64(state, blocks, nblocks);
    return;
  }
#endif
  sha256_blocks_scalar(state, blocks, nblocks);
}

static void sha256_update(Sha256Ctx *c, const uint8_t *data, size_t len) {
  c->total_bytes += (uint64_t)len;
  size_t off = 0;
  if (c->buf_len > 0) {
    size_t take = 64 - c->buf_len;
    if (take > len) take = len;
    memcpy(c->buf + c->buf_len, data, take);
    c->buf_len += take;
    off += take;
    if (c->buf_len == 64) {
      sha256_blocks(c->state, c->buf, 1);
      c->buf_len = 0;
    }
  }
  size_t nblocks = (len - off) >> 6;
  if (nblocks > 0) {
    sha256_blocks(c->state, data + off, nblocks);
    off += nblocks << 6;
  }
  if (off < len) {
    c->buf_len = len - off;
    memcpy(c->buf, data + off, c->buf_len);
  }
}

static void sha256_final(Sha256Ctx *c, uint8_t out[32]) {
  uint64_t total_bits = c->total_bytes * 8ULL;
  uint8_t pad = 0x80;
  sha256_update(c, &pad, 1);
  pad = 0x00;
  while (c->buf_len != 56)
    sha256_update(c, &pad, 1);
  uint8_t len_be[8];
  store_be32(len_be,     (uint32_t)(total_bits >> 32));
  store_be32(len_be + 4, (uint32_t)(total_bits & 0xFFFFFFFFULL));
  sha256_update(c, len_be, 8);
  for (int i = 0; i < 8; i++)
    store_be32(out + i * 4, c->state[i]);
}

static std::string to_hex_lower(const uint8_t *bytes, size_t len) {
  static const char kHex[] = "0123456789abcdef";
  std::string s(len * 2, '0');
  for (size_t i = 0; i < len; i++) {
    s[i * 2]     = kHex[(bytes[i] >> 4) & 0x0F];
    s[i * 2 + 1] = kHex[bytes[i] & 0x0F];
  }
  return s;
}

static FILE *open_file_bin(const std::string &path, const char *mode) {
#ifdef _WIN32
  return win_fopen_utf8(path.c_str(), mode);
#else
  return fopen(path.c_str(), mode);
#endif
}

static bool file_exists_readable(const std::string &path) {
  FILE *f = open_file_bin(path, "rb");
  if (!f) return false;
  fclose(f);
  return true;
}

static std::string basename_of(const std::string &path) {
  size_t pos = path.find_last_of("/\\");
  return (pos == std::string::npos) ? path : path.substr(pos + 1);
}

static std::string dirname_of(const std::string &path) {
  size_t pos = path.find_last_of("/\\");
  return (pos == std::string::npos) ? std::string() : path.substr(0, pos + 1);
}

static bool ends_with_ci(const std::string &s, const char *suf) {
  size_t slen = strlen(suf);
  if (s.size() < slen) return false;
  return CSUM_STRCASECMP(s.c_str() + s.size() - slen, suf) == 0;
}

static std::string strip_archive_ext(const std::string &path) {
  size_t slash = path.find_last_of("/\\");
  size_t base_start = (slash == std::string::npos) ? 0 : slash + 1;
  static const char *const kExts[] = {".arc", ".sfx", ".exe", ".run"};
  for (size_t i = 0; i < sizeof(kExts) / sizeof(kExts[0]); i++) {
    size_t elen = strlen(kExts[i]);
    if (path.size() - base_start > elen && ends_with_ci(path, kExts[i])) {
      return path.substr(0, path.size() - elen);
    }
  }
  return path;
}

/* Strip volume suffix like `.001` or `.part01.arc` when resolving a volume arg back to sidecar stem. */
static std::string strip_volume_suffix(const std::string &path) {
  size_t slash = path.find_last_of("/\\");
  size_t base_start = (slash == std::string::npos) ? 0 : slash + 1;
  size_t dot = path.rfind('.');
  if (dot != std::string::npos && dot > base_start) {
    size_t digits = 0;
    for (size_t i = dot + 1; i < path.size(); i++) {
      if (isdigit((unsigned char)path[i])) digits++;
      else { digits = 0; break; }
    }
    if (digits >= 3) return path.substr(0, dot);
  }
  if (ends_with_ci(path, ".arc") && path.size() - base_start > 9) {
    size_t p = path.size() - 4;
    size_t dstart = p;
    while (dstart > base_start && isdigit((unsigned char)path[dstart - 1])) dstart--;
    if (dstart < p && dstart >= base_start + 5 &&
        CSUM_STRNCASECMP(path.c_str() + dstart - 5, ".part", 5) == 0) {
      return path.substr(0, dstart - 5);
    }
  }
  return std::string();
}

static std::string sidecar_path_for(const std::string &arcname, const char *ext, bool stem_naming) {
  std::string base = stem_naming ? strip_archive_ext(arcname) : arcname;
  return base + ext;
}

static bool compute_file_hashes(const std::string &path,
                                bool want_md5,
                                bool want_sha256,
                                std::string &md5_hex,
                                std::string &sha256_hex,
                                std::string &err_out) {
  FILE *f = open_file_bin(path, "rb");
  if (!f) {
    err_out = std::string("ERROR: can't open file for checksum: ") + path;
    return false;
  }

  std::vector<uint8_t> buf(kIoBufferBytes);
  Md5Ctx md5;
  Sha256Ctx sha;
  if (want_md5)    md5_init(&md5);
  if (want_sha256) sha256_init(&sha);

  for (;;) {
    size_t n = fread(&buf[0], 1, buf.size(), f);
    if (n > 0) {
      if (want_md5)    md5_update(&md5, &buf[0], n);
      if (want_sha256) sha256_update(&sha, &buf[0], n);
    }
    if (n < buf.size()) {
      if (ferror(f)) {
        fclose(f);
        err_out = std::string("ERROR: read error while computing checksum for ") + path;
        return false;
      }
      break;
    }
  }
  fclose(f);

  if (want_md5) {
    uint8_t d[16];
    md5_final(&md5, d);
    md5_hex = to_hex_lower(d, sizeof(d));
  }
  if (want_sha256) {
    uint8_t d[32];
    sha256_final(&sha, d);
    sha256_hex = to_hex_lower(d, sizeof(d));
  }
  return true;
}

static bool write_sidecar_file(const std::string &sidecar_path,
                               const std::vector<std::string> &target_names,
                               const std::vector<std::string> &hexes,
                               std::string &err_out) {
#ifndef _WIN32
  std::string tmp_path = sidecar_path + ".tmp." + std::to_string((unsigned long)getpid());
  int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
  if (fd < 0) {
    err_out = std::string("ERROR: can't create checksum file ") + sidecar_path;
    return false;
  }
  FILE *f = fdopen(fd, "wb");
  if (!f) {
    close(fd);
    unlink(tmp_path.c_str());
    err_out = std::string("ERROR: can't create checksum file ") + sidecar_path;
    return false;
  }
  for (size_t i = 0; i < target_names.size(); i++) {
    std::string bname = basename_of(target_names[i]);
    if (fprintf(f, "%s  %s\n", hexes[i].c_str(), bname.c_str()) < 0) {
      fclose(f);
      unlink(tmp_path.c_str());
      err_out = std::string("ERROR: write error on checksum file ") + sidecar_path;
      return false;
    }
  }
  if (fflush(f) != 0 || fclose(f) != 0) {
    unlink(tmp_path.c_str());
    err_out = std::string("ERROR: failed to flush checksum file ") + sidecar_path;
    return false;
  }
  if (rename(tmp_path.c_str(), sidecar_path.c_str()) != 0) {
    unlink(tmp_path.c_str());
    err_out = std::string("ERROR: failed to finalize checksum file ") + sidecar_path;
    return false;
  }
  return true;
#else
  std::string tmp_s = sidecar_path + ".tmp." + std::to_string((unsigned long)GetCurrentProcessId());
  std::wstring wtmp = win_utf8_to_wide(tmp_s.c_str());
  std::wstring wdst = win_utf8_to_wide(sidecar_path.c_str());
  if (wtmp.empty() || wdst.empty()) {
    err_out = std::string("ERROR: can't create checksum file ") + sidecar_path;
    return false;
  }
  HANDLE h = CreateFileW(wtmp.c_str(), GENERIC_WRITE, 0, NULL,
                         CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    err_out = std::string("ERROR: can't create checksum file ") + sidecar_path;
    return false;
  }
  for (size_t i = 0; i < target_names.size(); i++) {
    std::string bname = basename_of(target_names[i]);
    std::string line = hexes[i] + "  " + bname + "\n";
    DWORD written = 0;
    if (!WriteFile(h, line.data(), (DWORD)line.size(), &written, NULL) ||
        written != (DWORD)line.size()) {
      CloseHandle(h);
      DeleteFileW(wtmp.c_str());
      err_out = std::string("ERROR: write error on checksum file ") + sidecar_path;
      return false;
    }
  }
  if (!CloseHandle(h)) {
    DeleteFileW(wtmp.c_str());
    err_out = std::string("ERROR: failed to flush checksum file ") + sidecar_path;
    return false;
  }
  DWORD dst_attr = GetFileAttributesW(wdst.c_str());
  if (dst_attr != INVALID_FILE_ATTRIBUTES &&
      (dst_attr & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
    DeleteFileW(wtmp.c_str());
    err_out = std::string("ERROR: refusing to overwrite unsafe checksum path ") + sidecar_path;
    return false;
  }
  if (!MoveFileExW(wtmp.c_str(), wdst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileW(wtmp.c_str());
    err_out = std::string("ERROR: failed to finalize checksum file ") + sidecar_path;
    return false;
  }
  return true;
#endif
}

static bool is_hex_digest(const std::string &s, size_t expected_len, std::string &lower_out) {
  if (s.size() != expected_len) return false;
  lower_out.resize(expected_len);
  for (size_t i = 0; i < expected_len; i++) {
    unsigned char ch = (unsigned char)s[i];
    if (!isxdigit(ch)) return false;
    lower_out[i] = (char)tolower(ch);
  }
  return true;
}

static std::string trim_ws(const std::string &s) {
  size_t a = 0;
  while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
  size_t b = s.size();
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
  return s.substr(a, b - a);
}

struct SidecarEntry {
  std::string hex;
  std::string name; /* empty for bare single-hash sidecar */
};

static bool parse_sidecar_file(const std::string &sidecar_path,
                               size_t digest_hex_len,
                               const char *alg_tag,
                               std::vector<SidecarEntry> &entries_out,
                               ChecksumResultCode &status_out,
                               std::string &err_out) {
  entries_out.clear();
  FILE *f = open_file_bin(sidecar_path, "rb");
  if (!f) {
    status_out = CHECKSUM_ERR_READ;
    err_out = std::string("ERROR: can't open checksum file ") + sidecar_path;
    return false;
  }

  std::string content;
  char chunk[4096];
  for (;;) {
    size_t n = fread(chunk, 1, sizeof(chunk), f);
    if (n > 0) {
      if (content.size() + n > kMaxSidecarBytes) {
        fclose(f);
        status_out = CHECKSUM_ERR_CORRUPT;
        err_out = std::string("ERROR: checksum file exceeds 64 KiB limit: ") + sidecar_path;
        return false;
      }
      content.append(chunk, n);
    }
    if (n < sizeof(chunk)) {
      if (ferror(f)) {
        fclose(f);
        status_out = CHECKSUM_ERR_READ;
        err_out = std::string("ERROR: read error on checksum file ") + sidecar_path;
        return false;
      }
      break;
    }
  }
  fclose(f);

  size_t alg_len = strlen(alg_tag);
  size_t pos = 0;
  while (pos < content.size()) {
    size_t eol = content.find('\n', pos);
    std::string raw = (eol == std::string::npos)
                          ? content.substr(pos)
                          : content.substr(pos, eol - pos);
    pos = (eol == std::string::npos) ? content.size() : eol + 1;

    std::string line = trim_ws(raw);
    if (line.empty() || line[0] == '#') continue;
    /* GNU escaped lines start with '\\' when filename contained special chars */
    if (line[0] == '\\') line.erase(0, 1);

    SidecarEntry ent;
    std::string norm_hex;
    /* 1) Bare digest: <hex> */
    if (is_hex_digest(line, digest_hex_len, norm_hex)) {
      ent.hex = norm_hex;
      entries_out.push_back(ent);
      continue;
    }

    /* 2) GNU format: <hex> [ *]<filename> */
    if (line.size() > digest_hex_len + 1 &&
        is_hex_digest(line.substr(0, digest_hex_len), digest_hex_len, norm_hex) &&
        (line[digest_hex_len] == ' ' || line[digest_hex_len] == '\t')) {
      size_t fn_pos = digest_hex_len + 1;
      if (fn_pos < line.size() && (line[fn_pos] == ' ' || line[fn_pos] == '*')) fn_pos++;
      std::string fname = trim_ws(line.substr(fn_pos));
      if (!fname.empty()) {
        ent.hex = norm_hex;
        ent.name = fname;
        entries_out.push_back(ent);
        continue;
      }
    }

    /* 3) BSD/OpenSSL format: ALG (<filename>) = <hex> */
    if (line.size() > alg_len + digest_hex_len + 5 &&
        CSUM_STRNCASECMP(line.c_str(), alg_tag, alg_len) == 0) {
      size_t lp = line.find('(', alg_len);
      size_t rp = line.rfind(") = ");
      if (lp != std::string::npos && rp != std::string::npos && rp > lp + 1) {
        std::string tail = trim_ws(line.substr(rp + 4));
        if (is_hex_digest(tail, digest_hex_len, norm_hex)) {
          ent.hex = norm_hex;
          ent.name = line.substr(lp + 1, rp - (lp + 1));
          entries_out.push_back(ent);
          continue;
        }
      }
    }

    status_out = CHECKSUM_ERR_CORRUPT;
    err_out = std::string("ERROR: invalid or corrupted checksum entry in ") + sidecar_path;
    return false;
  }

  if (entries_out.empty()) {
    status_out = CHECKSUM_ERR_CORRUPT;
    err_out = std::string("ERROR: empty checksum file ") + sidecar_path;
    return false;
  }
  /* Bare single-hash line is only allowed when there is exactly one entry. */
  if (entries_out.size() > 1) {
    for (size_t i = 0; i < entries_out.size(); i++) {
      if (entries_out[i].name.empty()) {
        status_out = CHECKSUM_ERR_CORRUPT;
        err_out = std::string("ERROR: ambiguous bare hash lines in ") + sidecar_path;
        return false;
      }
    }
  }
  return true;
}

static bool names_equal_fs(const std::string &a, const std::string &b) {
#ifdef _WIN32
  return CSUM_STRCASECMP(a.c_str(), b.c_str()) == 0;
#else
  return a == b;
#endif
}

static bool is_volume_entry_for(const std::string &entry_base, const std::string &arc_base) {
  if (names_equal_fs(entry_base, arc_base)) return true;
  /* `<arc_base>.001` or `<vol_base>.001` */
  std::string arc_vstem = strip_volume_suffix(arc_base);
  std::string ent_vstem = strip_volume_suffix(entry_base);
  if (!ent_vstem.empty() && names_equal_fs(ent_vstem, arc_base)) return true;
  if (!arc_vstem.empty() && !ent_vstem.empty() && names_equal_fs(ent_vstem, arc_vstem)) return true;
  if (!arc_vstem.empty() && names_equal_fs(entry_base, arc_vstem)) return true;
  /* Handle `--checksum` on `<stem>.part1.arc` when `arc_base` is `<stem>.arc`. */
  std::string arc_stem = strip_archive_ext(arc_base);
  if (!ent_vstem.empty() && names_equal_fs(ent_vstem, arc_stem)) return true;
  return false;
}

static std::string find_sidecar_for(const std::string &arcname, const char *ext) {
  std::vector<std::string> candidates;
  candidates.push_back(arcname + ext);

  std::string stem = strip_archive_ext(arcname);
  if (stem != arcname)
    candidates.push_back(stem + ext);

  std::string vstem = strip_volume_suffix(arcname);
  if (!vstem.empty()) {
    candidates.push_back(vstem + ext);
    std::string v_arc_stem = strip_archive_ext(vstem);
    if (v_arc_stem != vstem)
      candidates.push_back(v_arc_stem + ext);
    candidates.push_back(vstem + ".arc" + ext);
  }

  for (size_t i = 0; i < candidates.size(); i++) {
    if (file_exists_readable(candidates[i]))
      return candidates[i];
  }
  return std::string();
}

} /* namespace */

bool parse_verify_checksum_flag(const char *arg, int &mode) {
  if (!arg || !*arg) return false;
  if (CSUM_STRCASECMP(arg, "--verify-checksum") == 0 ||
      CSUM_STRCASECMP(arg, "--verify-checksum+") == 0 ||
      CSUM_STRCASECMP(arg, "--verify-hash") == 0 ||
      CSUM_STRCASECMP(arg, "--check-sidecar") == 0) {
    mode = CHECKSUM_VERIFY_AUTO;
    return true;
  }
  if (CSUM_STRCASECMP(arg, "--verify-sha256") == 0) {
    mode = CHECKSUM_VERIFY_SHA256;
    return true;
  }
  if (CSUM_STRCASECMP(arg, "--verify-md5") == 0) {
    mode = CHECKSUM_VERIFY_MD5;
    return true;
  }
  if (CSUM_STRCASECMP(arg, "--verify-checksum-") == 0 ||
      CSUM_STRCASECMP(arg, "--no-verify-checksum") == 0) {
    mode = CHECKSUM_VERIFY_NONE;
    return true;
  }
  return false;
}

bool write_archive_checksums(const std::string &arcname,
                             const std::vector<std::string> &targets,
                             bool want_md5,
                             bool want_sha256,
                             bool stem_naming,
                             std::string &written_summary,
                             std::string &err_out) {
  written_summary.clear();
  err_out.clear();
  if (!want_md5 && !want_sha256) return true;

  std::vector<std::string> files = targets;
  if (files.empty()) files.push_back(arcname);

  std::vector<std::string> md5_hexes;
  std::vector<std::string> sha_hexes;
  if (want_md5)    md5_hexes.resize(files.size());
  if (want_sha256) sha_hexes.resize(files.size());

  for (size_t i = 0; i < files.size(); i++) {
    std::string mhex, shex;
    if (!compute_file_hashes(files[i], want_md5, want_sha256, mhex, shex, err_out))
      return false;
    if (want_md5)    md5_hexes[i] = mhex;
    if (want_sha256) sha_hexes[i] = shex;
  }

  std::string written_sha_path;
  if (want_sha256) {
    std::string sp = sidecar_path_for(arcname, ".sha256", stem_naming);
    if (!write_sidecar_file(sp, files, sha_hexes, err_out))
      return false;
    written_sha_path = sp;
    written_summary += "SHA-256: " + sp;
    if (files.size() == 1) written_summary += " (" + sha_hexes[0] + ")";
  }
  if (want_md5) {
    std::string mp = sidecar_path_for(arcname, ".md5", stem_naming);
    if (!write_sidecar_file(mp, files, md5_hexes, err_out)) {
      if (!written_sha_path.empty()) {
#ifdef _WIN32
        std::wstring wsp = win_utf8_to_wide(written_sha_path.c_str());
        if (!wsp.empty()) DeleteFileW(wsp.c_str());
#else
        unlink(written_sha_path.c_str());
#endif
      }
      return false;
    }
    if (!written_summary.empty()) written_summary += "\n";
    written_summary += "MD5: " + mp;
    if (files.size() == 1) written_summary += " (" + md5_hexes[0] + ")";
  }
  return true;
}

bool verify_archive_checksum(const std::string &arcname,
                             int mode,
                             ChecksumResultCode &status_out,
                             std::string &verified_summary,
                             std::string &err_out) {
  status_out = CHECKSUM_OK;
  verified_summary.clear();
  err_out.clear();
  if (mode == CHECKSUM_VERIFY_NONE) return true;

  std::string sha_sidecar;
  std::string md5_sidecar;
  if (mode == CHECKSUM_VERIFY_SHA256 || mode == CHECKSUM_VERIFY_AUTO)
    sha_sidecar = find_sidecar_for(arcname, ".sha256");
  if (mode == CHECKSUM_VERIFY_MD5 || mode == CHECKSUM_VERIFY_AUTO)
    md5_sidecar = find_sidecar_for(arcname, ".md5");

  if (mode == CHECKSUM_VERIFY_SHA256 && sha_sidecar.empty()) {
    status_out = CHECKSUM_ERR_MISSING;
    err_out = std::string("ERROR: SHA-256 checksum file not found for ") + arcname +
              " (expected " + arcname + ".sha256 or " + strip_archive_ext(arcname) + ".sha256)";
    return false;
  }
  if (mode == CHECKSUM_VERIFY_MD5 && md5_sidecar.empty()) {
    status_out = CHECKSUM_ERR_MISSING;
    err_out = std::string("ERROR: MD5 checksum file not found for ") + arcname +
              " (expected " + arcname + ".md5 or " + strip_archive_ext(arcname) + ".md5)";
    return false;
  }
  if (mode == CHECKSUM_VERIFY_AUTO && sha_sidecar.empty() && md5_sidecar.empty()) {
    status_out = CHECKSUM_ERR_MISSING;
    err_out = std::string("ERROR: checksum file not found for ") + arcname +
              " (expected .sha256 or .md5 sidecar)";
    return false;
  }

  std::vector<SidecarEntry> sha_entries, md5_entries;
  if (!sha_sidecar.empty()) {
    if (!parse_sidecar_file(sha_sidecar, 64, "SHA256", sha_entries, status_out, err_out))
      return false;
  }
  if (!md5_sidecar.empty()) {
    if (!parse_sidecar_file(md5_sidecar, 32, "MD5", md5_entries, status_out, err_out))
      return false;
  }

  std::string arc_base = basename_of(arcname);
  std::string arc_dir  = dirname_of(arcname);

  /* Resolve target path on disk for each entry and enforce sidecar binding to arcname/volumes. */
  struct TargetCheck {
    std::string path;
    bool has_sha256;
    bool has_md5;
    std::string exp_sha256;
    std::string exp_md5;
  };
  std::vector<TargetCheck> checks;

  auto add_entries = [&](const std::string &sidecar, const std::vector<SidecarEntry> &entries,
                         bool is_sha) -> bool {
    std::string sc_dir = dirname_of(sidecar);
    std::vector<SidecarEntry> matched;
    for (size_t i = 0; i < entries.size(); i++) {
      if (entries[i].name.empty()) {
        matched.push_back(entries[i]);
      } else {
        std::string eb = basename_of(entries[i].name);
        if (is_volume_entry_for(eb, arc_base))
          matched.push_back(entries[i]);
      }
    }
    if (matched.empty()) {
      status_out = CHECKSUM_ERR_CORRUPT;
      err_out = std::string("ERROR: checksum file ") + sidecar +
                " has no entry matching " + arc_base;
      return false;
    }
    for (size_t i = 0; i < matched.size(); i++) {
      std::string target_path = matched[i].name.empty()
                                    ? arcname
                                    : (sc_dir + basename_of(matched[i].name));
      if (!file_exists_readable(target_path) && matched[i].name.empty() && !arc_dir.empty()) {
        target_path = arcname;
      }
      if (!file_exists_readable(target_path)) {
        status_out = CHECKSUM_ERR_READ;
        err_out = std::string("ERROR: archive/volume referenced by checksum not found: ") + target_path;
        return false;
      }
      size_t idx = checks.size();
      for (size_t j = 0; j < checks.size(); j++) {
        if (names_equal_fs(checks[j].path, target_path)) { idx = j; break; }
      }
      if (idx == checks.size()) {
        TargetCheck tc;
        tc.path = target_path;
        tc.has_sha256 = false;
        tc.has_md5 = false;
        checks.push_back(tc);
      }
      if (is_sha) {
        if (checks[idx].has_sha256 && checks[idx].exp_sha256 != matched[i].hex) {
          status_out = CHECKSUM_ERR_CORRUPT;
          err_out = std::string("ERROR: conflicting SHA-256 entries for ") +
                    target_path + " in " + sidecar;
          return false;
        }
        checks[idx].has_sha256 = true;
        checks[idx].exp_sha256 = matched[i].hex;
      } else {
        if (checks[idx].has_md5 && checks[idx].exp_md5 != matched[i].hex) {
          status_out = CHECKSUM_ERR_CORRUPT;
          err_out = std::string("ERROR: conflicting MD5 entries for ") +
                    target_path + " in " + sidecar;
          return false;
        }
        checks[idx].has_md5 = true;
        checks[idx].exp_md5 = matched[i].hex;
      }
    }
    return true;
  };

  if (!sha_sidecar.empty() && !add_entries(sha_sidecar, sha_entries, true))  return false;
  if (!md5_sidecar.empty() && !add_entries(md5_sidecar, md5_entries, false)) return false;

  for (size_t i = 0; i < checks.size(); i++) {
    std::string got_md5, got_sha, hash_err;
    if (!compute_file_hashes(checks[i].path, checks[i].has_md5, checks[i].has_sha256,
                             got_md5, got_sha, hash_err)) {
      status_out = CHECKSUM_ERR_READ;
      err_out = hash_err;
      return false;
    }
    if (checks[i].has_sha256 && got_sha != checks[i].exp_sha256) {
      status_out = CHECKSUM_ERR_MISMATCH;
      err_out = std::string("ERROR: SHA-256 checksum mismatch for ") + checks[i].path +
                " (expected " + checks[i].exp_sha256 + ", got " + got_sha + ")";
      return false;
    }
    if (checks[i].has_md5 && got_md5 != checks[i].exp_md5) {
      status_out = CHECKSUM_ERR_MISMATCH;
      err_out = std::string("ERROR: MD5 checksum mismatch for ") + checks[i].path +
                " (expected " + checks[i].exp_md5 + ", got " + got_md5 + ")";
      return false;
    }
  }

  if (!sha_sidecar.empty()) verified_summary += "SHA-256 OK (" + basename_of(sha_sidecar) + ")";
  if (!md5_sidecar.empty()) {
    if (!verified_summary.empty()) verified_summary += ", ";
    verified_summary += "MD5 OK (" + basename_of(md5_sidecar) + ")";
  }
  return true;
}

