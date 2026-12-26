/*
 * aes_ni_accel.h - Runtime-dispatched AES-NI + PCLMULQDQ acceleration for
 * FreeArc-c AES-128/192/256-CTR (LibTomCrypt compatible) and AES-GCM.
 *
 * Purely optional fast path on x86_64 GCC/Clang; falls back to existing C
 * LibTomCrypt / modern_crypto.h implementations on all other CPUs/targets.
 * Ciphertext and GCM authentication tags are 100% bit-exact with software.
 */
#ifndef FREEARC_AES_NI_ACCEL_H
#define FREEARC_AES_NI_ACCEL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#include <immintrin.h>
#include <wmmintrin.h>

#define FREEARC_HAVE_AESNI_BUILD 1
#define FREEARC_AESNI_TARGET __attribute__((target("sse2,ssse3,aes,pclmul")))

static inline int fa_aesni_probe_caps(void) {
  static int s_caps = -1;
#if defined(__GNUC__) || defined(__clang__)
  int cur = __atomic_load_n(&s_caps, __ATOMIC_RELAXED);
  if (cur >= 0)
    return cur;
#else
  if (s_caps >= 0)
    return s_caps;
#endif
  unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
  int caps = 0;
  if (__get_cpuid(1, &eax, &ebx, &ecx, &edx)) {
    int has_ssse3 = (ecx & (1u << 9)) != 0;
    int has_aes = (ecx & (1u << 25)) != 0;
    int has_pclmul = (ecx & (1u << 1)) != 0;
    if (has_aes)
      caps |= 1;
    if (has_aes && has_pclmul && has_ssse3)
      caps |= 2;
  }
#if defined(__GNUC__) || defined(__clang__)
  __atomic_store_n(&s_caps, caps, __ATOMIC_RELAXED);
#else
  s_caps = caps;
#endif
  return caps;
}

static inline int fa_cpu_has_aesni(void) {
  return (fa_aesni_probe_caps() & 1) != 0;
}

static inline int fa_cpu_has_aesni_pclmul(void) {
  return (fa_aesni_probe_caps() & 2) != 0;
}

typedef struct {
  __m128i rk[15];
  int rounds;
} fa_aesni_key;

typedef struct {
  fa_aesni_key key;
  __m128i ctr;
  uint8_t pad[16];
  int padlen;
} fa_aesni_ctr_ctx;

static inline FREEARC_AESNI_TARGET __m128i fa_aes128_expand_assist(__m128i k,
                                                                   __m128i r) {
  r = _mm_shuffle_epi32(r, 0xff);
  k = _mm_xor_si128(k, _mm_slli_si128(k, 4));
  k = _mm_xor_si128(k, _mm_slli_si128(k, 4));
  k = _mm_xor_si128(k, _mm_slli_si128(k, 4));
  return _mm_xor_si128(k, r);
}

static inline FREEARC_AESNI_TARGET void fa_aes192_expand_assist(__m128i *k1,
                                                                __m128i *k2,
                                                                __m128i r) {
  __m128i t1 = *k1;
  __m128i t3 = *k2;
  r = _mm_shuffle_epi32(r, 0x55);
  __m128i t2 = _mm_slli_si128(t1, 4);
  t1 = _mm_xor_si128(t1, t2);
  t2 = _mm_slli_si128(t2, 4);
  t1 = _mm_xor_si128(t1, t2);
  t2 = _mm_slli_si128(t2, 4);
  t1 = _mm_xor_si128(t1, t2);
  t1 = _mm_xor_si128(t1, r);
  t2 = _mm_shuffle_epi32(t1, 0xff);
  __m128i t4 = _mm_slli_si128(t3, 4);
  t3 = _mm_xor_si128(t3, t4);
  t3 = _mm_xor_si128(t3, t2);
  *k1 = t1;
  *k2 = t3;
}

static inline FREEARC_AESNI_TARGET void fa_aes256_expand_1(__m128i *k1,
                                                           __m128i r) {
  __m128i t1 = *k1;
  r = _mm_shuffle_epi32(r, 0xff);
  __m128i t2 = _mm_slli_si128(t1, 4);
  t1 = _mm_xor_si128(t1, t2);
  t2 = _mm_slli_si128(t2, 4);
  t1 = _mm_xor_si128(t1, t2);
  t2 = _mm_slli_si128(t2, 4);
  t1 = _mm_xor_si128(t1, t2);
  *k1 = _mm_xor_si128(t1, r);
}

static inline FREEARC_AESNI_TARGET void fa_aes256_expand_2(__m128i k1,
                                                           __m128i *k3) {
  __m128i t4 = _mm_aeskeygenassist_si128(k1, 0x00);
  __m128i t2 = _mm_shuffle_epi32(t4, 0xaa);
  __m128i t3 = *k3;
  __m128i t1 = _mm_slli_si128(t3, 4);
  t3 = _mm_xor_si128(t3, t1);
  t1 = _mm_slli_si128(t1, 4);
  t3 = _mm_xor_si128(t3, t1);
  t1 = _mm_slli_si128(t1, 4);
  t3 = _mm_xor_si128(t3, t1);
  *k3 = _mm_xor_si128(t3, t2);
}

static inline FREEARC_AESNI_TARGET int
fa_aesni_key_init(fa_aesni_key *ctx, const uint8_t *key, int keysize) {
  __m128i *rk = ctx->rk;
  if (keysize == 16) {
    ctx->rounds = 10;
    rk[0] = _mm_loadu_si128((const __m128i *)key);
    rk[1] = fa_aes128_expand_assist(rk[0], _mm_aeskeygenassist_si128(rk[0], 0x01));
    rk[2] = fa_aes128_expand_assist(rk[1], _mm_aeskeygenassist_si128(rk[1], 0x02));
    rk[3] = fa_aes128_expand_assist(rk[2], _mm_aeskeygenassist_si128(rk[2], 0x04));
    rk[4] = fa_aes128_expand_assist(rk[3], _mm_aeskeygenassist_si128(rk[3], 0x08));
    rk[5] = fa_aes128_expand_assist(rk[4], _mm_aeskeygenassist_si128(rk[4], 0x10));
    rk[6] = fa_aes128_expand_assist(rk[5], _mm_aeskeygenassist_si128(rk[5], 0x20));
    rk[7] = fa_aes128_expand_assist(rk[6], _mm_aeskeygenassist_si128(rk[6], 0x40));
    rk[8] = fa_aes128_expand_assist(rk[7], _mm_aeskeygenassist_si128(rk[7], 0x80));
    rk[9] = fa_aes128_expand_assist(rk[8], _mm_aeskeygenassist_si128(rk[8], 0x1b));
    rk[10] = fa_aes128_expand_assist(rk[9], _mm_aeskeygenassist_si128(rk[9], 0x36));
    return 0;
  }
  if (keysize == 24) {
    ctx->rounds = 12;
    __m128i t1 = _mm_loadu_si128((const __m128i *)key);
    uint64_t hi;
    memcpy(&hi, key + 16, 8);
    __m128i t3 = _mm_set_epi64x(0, (long long)hi);
    rk[0] = t1;
    rk[1] = t3;
    fa_aes192_expand_assist(&t1, &t3, _mm_aeskeygenassist_si128(t3, 0x01));
    rk[1] = _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(rk[1]),
                                            _mm_castsi128_pd(t1), 0));
    rk[2] = _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(t1),
                                            _mm_castsi128_pd(t3), 1));
    fa_aes192_expand_assist(&t1, &t3, _mm_aeskeygenassist_si128(t3, 0x02));
    rk[3] = t1;
    rk[4] = t3;
    fa_aes192_expand_assist(&t1, &t3, _mm_aeskeygenassist_si128(t3, 0x04));
    rk[4] = _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(rk[4]),
                                            _mm_castsi128_pd(t1), 0));
    rk[5] = _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(t1),
                                            _mm_castsi128_pd(t3), 1));
    fa_aes192_expand_assist(&t1, &t3, _mm_aeskeygenassist_si128(t3, 0x08));
    rk[6] = t1;
    rk[7] = t3;
    fa_aes192_expand_assist(&t1, &t3, _mm_aeskeygenassist_si128(t3, 0x10));
    rk[7] = _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(rk[7]),
                                            _mm_castsi128_pd(t1), 0));
    rk[8] = _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(t1),
                                            _mm_castsi128_pd(t3), 1));
    fa_aes192_expand_assist(&t1, &t3, _mm_aeskeygenassist_si128(t3, 0x20));
    rk[9] = t1;
    rk[10] = t3;
    fa_aes192_expand_assist(&t1, &t3, _mm_aeskeygenassist_si128(t3, 0x40));
    rk[10] = _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(rk[10]),
                                             _mm_castsi128_pd(t1), 0));
    rk[11] = _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(t1),
                                             _mm_castsi128_pd(t3), 1));
    fa_aes192_expand_assist(&t1, &t3, _mm_aeskeygenassist_si128(t3, 0x80));
    rk[12] = t1;
    return 0;
  }
  if (keysize == 32) {
    ctx->rounds = 14;
    __m128i t1 = _mm_loadu_si128((const __m128i *)key);
    __m128i t3 = _mm_loadu_si128((const __m128i *)(key + 16));
    rk[0] = t1;
    rk[1] = t3;
    fa_aes256_expand_1(&t1, _mm_aeskeygenassist_si128(t3, 0x01));
    rk[2] = t1;
    fa_aes256_expand_2(t1, &t3);
    rk[3] = t3;
    fa_aes256_expand_1(&t1, _mm_aeskeygenassist_si128(t3, 0x02));
    rk[4] = t1;
    fa_aes256_expand_2(t1, &t3);
    rk[5] = t3;
    fa_aes256_expand_1(&t1, _mm_aeskeygenassist_si128(t3, 0x04));
    rk[6] = t1;
    fa_aes256_expand_2(t1, &t3);
    rk[7] = t3;
    fa_aes256_expand_1(&t1, _mm_aeskeygenassist_si128(t3, 0x08));
    rk[8] = t1;
    fa_aes256_expand_2(t1, &t3);
    rk[9] = t3;
    fa_aes256_expand_1(&t1, _mm_aeskeygenassist_si128(t3, 0x10));
    rk[10] = t1;
    fa_aes256_expand_2(t1, &t3);
    rk[11] = t3;
    fa_aes256_expand_1(&t1, _mm_aeskeygenassist_si128(t3, 0x20));
    rk[12] = t1;
    fa_aes256_expand_2(t1, &t3);
    rk[13] = t3;
    fa_aes256_expand_1(&t1, _mm_aeskeygenassist_si128(t3, 0x40));
    rk[14] = t1;
    return 0;
  }
  return -1;
}

static inline FREEARC_AESNI_TARGET __m128i
fa_aesni_encrypt_blk(const fa_aesni_key *k, __m128i b) {
  b = _mm_xor_si128(b, k->rk[0]);
  for (int r = 1; r < k->rounds; r++)
    b = _mm_aesenc_si128(b, k->rk[r]);
  return _mm_aesenclast_si128(b, k->rk[k->rounds]);
}

static inline FREEARC_AESNI_TARGET void
fa_aesni_enc8(const fa_aesni_key *k, __m128i *b0, __m128i *b1, __m128i *b2,
              __m128i *b3, __m128i *b4, __m128i *b5, __m128i *b6, __m128i *b7) {
  __m128i rk0 = k->rk[0];
  __m128i x0 = _mm_xor_si128(*b0, rk0);
  __m128i x1 = _mm_xor_si128(*b1, rk0);
  __m128i x2 = _mm_xor_si128(*b2, rk0);
  __m128i x3 = _mm_xor_si128(*b3, rk0);
  __m128i x4 = _mm_xor_si128(*b4, rk0);
  __m128i x5 = _mm_xor_si128(*b5, rk0);
  __m128i x6 = _mm_xor_si128(*b6, rk0);
  __m128i x7 = _mm_xor_si128(*b7, rk0);
  for (int r = 1; r < k->rounds; r++) {
    __m128i rkr = k->rk[r];
    x0 = _mm_aesenc_si128(x0, rkr);
    x1 = _mm_aesenc_si128(x1, rkr);
    x2 = _mm_aesenc_si128(x2, rkr);
    x3 = _mm_aesenc_si128(x3, rkr);
    x4 = _mm_aesenc_si128(x4, rkr);
    x5 = _mm_aesenc_si128(x5, rkr);
    x6 = _mm_aesenc_si128(x6, rkr);
    x7 = _mm_aesenc_si128(x7, rkr);
  }
  __m128i rkl = k->rk[k->rounds];
  *b0 = _mm_aesenclast_si128(x0, rkl);
  *b1 = _mm_aesenclast_si128(x1, rkl);
  *b2 = _mm_aesenclast_si128(x2, rkl);
  *b3 = _mm_aesenclast_si128(x3, rkl);
  *b4 = _mm_aesenclast_si128(x4, rkl);
  *b5 = _mm_aesenclast_si128(x5, rkl);
  *b6 = _mm_aesenclast_si128(x6, rkl);
  *b7 = _mm_aesenclast_si128(x7, rkl);
}

static inline FREEARC_AESNI_TARGET __m128i fa_ctr128_le_inc(__m128i ctr) {
  uint64_t lo = (uint64_t)_mm_cvtsi128_si64(ctr);
  uint64_t hi = (uint64_t)_mm_cvtsi128_si64(_mm_srli_si128(ctr, 8));
  lo++;
  if (lo == 0)
    hi++;
  return _mm_set_epi64x((long long)hi, (long long)lo);
}

static FREEARC_AESNI_TARGET void
fa_aesni_ctr_le_start(fa_aesni_ctr_ctx *ctx, const uint8_t *key, int keysize,
                      const uint8_t iv[16]) {
  fa_aesni_key_init(&ctx->key, key, keysize);
  ctx->ctr = _mm_loadu_si128((const __m128i *)iv);
  __m128i ks = fa_aesni_encrypt_blk(&ctx->key, ctx->ctr);
  _mm_storeu_si128((__m128i *)ctx->pad, ks);
  ctx->padlen = 0;
}

/* Matches LibTomCrypt ctr_start/ctr_encrypt (CTR_COUNTER_LITTLE_ENDIAN) bit-for-bit. */
static FREEARC_AESNI_TARGET void
fa_aesni_ctr_le_crypt(fa_aesni_ctr_ctx *ctx, const uint8_t *in, uint8_t *out,
                      size_t len) {
  while (len > 0 && ctx->padlen < 16) {
    *out++ = (uint8_t)(*in++ ^ ctx->pad[ctx->padlen++]);
    len--;
  }
  if (len == 0)
    return;

  while (len >= 128) {
    uint64_t lo = (uint64_t)_mm_cvtsi128_si64(ctx->ctr);
    if (lo <= UINT64_MAX - 8ULL) {
      uint64_t hi = (uint64_t)_mm_cvtsi128_si64(_mm_srli_si128(ctx->ctr, 8));
      __m128i b0 = _mm_set_epi64x((long long)hi, (long long)(lo + 1));
      __m128i b1 = _mm_set_epi64x((long long)hi, (long long)(lo + 2));
      __m128i b2 = _mm_set_epi64x((long long)hi, (long long)(lo + 3));
      __m128i b3 = _mm_set_epi64x((long long)hi, (long long)(lo + 4));
      __m128i b4 = _mm_set_epi64x((long long)hi, (long long)(lo + 5));
      __m128i b5 = _mm_set_epi64x((long long)hi, (long long)(lo + 6));
      __m128i b6 = _mm_set_epi64x((long long)hi, (long long)(lo + 7));
      __m128i b7 = _mm_set_epi64x((long long)hi, (long long)(lo + 8));
      ctx->ctr = b7;
      fa_aesni_enc8(&ctx->key, &b0, &b1, &b2, &b3, &b4, &b5, &b6, &b7);
      _mm_storeu_si128((__m128i *)(out + 0),
                       _mm_xor_si128(_mm_loadu_si128((const __m128i *)(in + 0)), b0));
      _mm_storeu_si128((__m128i *)(out + 16),
                       _mm_xor_si128(_mm_loadu_si128((const __m128i *)(in + 16)), b1));
      _mm_storeu_si128((__m128i *)(out + 32),
                       _mm_xor_si128(_mm_loadu_si128((const __m128i *)(in + 32)), b2));
      _mm_storeu_si128((__m128i *)(out + 48),
                       _mm_xor_si128(_mm_loadu_si128((const __m128i *)(in + 48)), b3));
      _mm_storeu_si128((__m128i *)(out + 64),
                       _mm_xor_si128(_mm_loadu_si128((const __m128i *)(in + 64)), b4));
      _mm_storeu_si128((__m128i *)(out + 80),
                       _mm_xor_si128(_mm_loadu_si128((const __m128i *)(in + 80)), b5));
      _mm_storeu_si128((__m128i *)(out + 96),
                       _mm_xor_si128(_mm_loadu_si128((const __m128i *)(in + 96)), b6));
      _mm_storeu_si128((__m128i *)(out + 112),
                       _mm_xor_si128(_mm_loadu_si128((const __m128i *)(in + 112)), b7));
      in += 128;
      out += 128;
      len -= 128;
    } else {
      break;
    }
  }

  while (len >= 16) {
    ctx->ctr = fa_ctr128_le_inc(ctx->ctr);
    __m128i ks = fa_aesni_encrypt_blk(&ctx->key, ctx->ctr);
    _mm_storeu_si128((__m128i *)out,
                     _mm_xor_si128(_mm_loadu_si128((const __m128i *)in), ks));
    in += 16;
    out += 16;
    len -= 16;
  }

  if (len > 0) {
    ctx->ctr = fa_ctr128_le_inc(ctx->ctr);
    __m128i ks = fa_aesni_encrypt_blk(&ctx->key, ctx->ctr);
    _mm_storeu_si128((__m128i *)ctx->pad, ks);
    for (size_t i = 0; i < len; i++)
      out[i] = (uint8_t)(in[i] ^ ctx->pad[i]);
    ctx->padlen = (int)len;
  } else {
    ctx->padlen = 16;
  }
}

/* -------------------------------------------------------------------------- */
/* AES-NI + PCLMULQDQ GHASH (NIST SP 800-38D bit-exact)                       */
/* -------------------------------------------------------------------------- */

static inline FREEARC_AESNI_TARGET __m128i fa_gcm_bswap128(__m128i v) {
  const __m128i mask =
      _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
  return _mm_shuffle_epi8(v, mask);
}

/* Computes a * b mod (x^128 + x^127 + x^126 + x^121 + 1) in reflected domain */
static inline FREEARC_AESNI_TARGET __m128i fa_ghash_mul_pclmul(__m128i a,
                                                               __m128i b) {
  /* Karatsuba 128x128 carry-less multiply -> 256-bit (tmp6:tmp3) */
  __m128i tmp3 = _mm_clmulepi64_si128(a, b, 0x00);
  __m128i tmp4 = _mm_clmulepi64_si128(a, b, 0x10);
  __m128i tmp5 = _mm_clmulepi64_si128(a, b, 0x01);
  __m128i tmp6 = _mm_clmulepi64_si128(a, b, 0x11);
  tmp4 = _mm_xor_si128(tmp4, tmp5);
  tmp5 = _mm_slli_si128(tmp4, 8);
  tmp4 = _mm_srli_si128(tmp4, 8);
  tmp3 = _mm_xor_si128(tmp3, tmp5);
  tmp6 = _mm_xor_si128(tmp6, tmp4);

  /* Shift 256-bit product left by 1 bit for reflected GF(2^128) */
  __m128i tmp7 = _mm_srli_epi32(tmp3, 31);
  __m128i tmp8 = _mm_srli_epi32(tmp6, 31);
  tmp3 = _mm_slli_epi32(tmp3, 1);
  tmp6 = _mm_slli_epi32(tmp6, 1);
  __m128i tmp9 = _mm_srli_si128(tmp7, 12);
  tmp8 = _mm_slli_si128(tmp8, 4);
  tmp7 = _mm_slli_si128(tmp7, 4);
  tmp3 = _mm_or_si128(tmp3, tmp7);
  tmp6 = _mm_or_si128(tmp6, tmp8);
  tmp6 = _mm_or_si128(tmp6, tmp9);

  /* First reduction phase (Intel GHASH whitepaper) */
  tmp7 = _mm_slli_epi32(tmp3, 31);
  tmp8 = _mm_slli_epi32(tmp3, 30);
  tmp9 = _mm_slli_epi32(tmp3, 25);
  tmp7 = _mm_xor_si128(tmp7, tmp8);
  tmp7 = _mm_xor_si128(tmp7, tmp9);
  tmp8 = _mm_srli_si128(tmp7, 4);
  tmp7 = _mm_slli_si128(tmp7, 12);
  tmp3 = _mm_xor_si128(tmp3, tmp7);

  /* Second reduction phase */
  __m128i tmp2 = _mm_srli_epi32(tmp3, 1);
  tmp4 = _mm_srli_epi32(tmp3, 2);
  tmp5 = _mm_srli_epi32(tmp3, 7);
  tmp2 = _mm_xor_si128(tmp2, tmp4);
  tmp2 = _mm_xor_si128(tmp2, tmp5);
  tmp2 = _mm_xor_si128(tmp2, tmp8);
  tmp3 = _mm_xor_si128(tmp3, tmp2);
  return _mm_xor_si128(tmp6, tmp3);
}

static inline FREEARC_AESNI_TARGET __m128i
fa_ghash_update_pclmul(__m128i y, __m128i h_ref, const uint8_t *data,
                       size_t len) {
  while (len >= 16) {
    __m128i d = fa_gcm_bswap128(_mm_loadu_si128((const __m128i *)data));
    y = fa_ghash_mul_pclmul(_mm_xor_si128(y, d), h_ref);
    data += 16;
    len -= 16;
  }
  if (len > 0) {
    uint8_t tail[16];
    memset(tail, 0, sizeof(tail));
    memcpy(tail, data, len);
    __m128i d = fa_gcm_bswap128(_mm_loadu_si128((const __m128i *)tail));
    y = fa_ghash_mul_pclmul(_mm_xor_si128(y, d), h_ref);
  }
  return y;
}

static inline FREEARC_AESNI_TARGET __m128i fa_gcm_be_ctr_block(
    const uint8_t iv[12], uint32_t c) {
  uint8_t b[16];
  memcpy(b, iv, 12);
  b[12] = (uint8_t)(c >> 24);
  b[13] = (uint8_t)(c >> 16);
  b[14] = (uint8_t)(c >> 8);
  b[15] = (uint8_t)c;
  return _mm_loadu_si128((const __m128i *)b);
}

static FREEARC_AESNI_TARGET void
fa_aesni_gcm_crypt_and_tag(const fa_aesni_key *key, __m128i h_ref,
                           int is_encrypt, const uint8_t iv[12],
                           const uint8_t *aad, size_t aad_len,
                           const uint8_t *in, uint8_t *out, size_t len,
                           uint8_t tag[16]) {
  __m128i j0 = fa_gcm_be_ctr_block(iv, 1u);
  __m128i e_j0 = fa_aesni_encrypt_blk(key, j0);

  __m128i y = _mm_setzero_si128();
  if (aad && aad_len > 0)
    y = fa_ghash_update_pclmul(y, h_ref, aad, aad_len);

  if (!is_encrypt && len > 0)
    y = fa_ghash_update_pclmul(y, h_ref, in, len);

  uint32_t c = 1u;
  size_t pos = 0;
  while (len - pos >= 128) {
    __m128i b0 = fa_gcm_be_ctr_block(iv, c + 1u);
    __m128i b1 = fa_gcm_be_ctr_block(iv, c + 2u);
    __m128i b2 = fa_gcm_be_ctr_block(iv, c + 3u);
    __m128i b3 = fa_gcm_be_ctr_block(iv, c + 4u);
    __m128i b4 = fa_gcm_be_ctr_block(iv, c + 5u);
    __m128i b5 = fa_gcm_be_ctr_block(iv, c + 6u);
    __m128i b6 = fa_gcm_be_ctr_block(iv, c + 7u);
    __m128i b7 = fa_gcm_be_ctr_block(iv, c + 8u);
    c += 8u;
    fa_aesni_enc8(key, &b0, &b1, &b2, &b3, &b4, &b5, &b6, &b7);
    __m128i o0 = _mm_xor_si128(_mm_loadu_si128((const __m128i *)(in + pos + 0)), b0);
    __m128i o1 = _mm_xor_si128(_mm_loadu_si128((const __m128i *)(in + pos + 16)), b1);
    __m128i o2 = _mm_xor_si128(_mm_loadu_si128((const __m128i *)(in + pos + 32)), b2);
    __m128i o3 = _mm_xor_si128(_mm_loadu_si128((const __m128i *)(in + pos + 48)), b3);
    __m128i o4 = _mm_xor_si128(_mm_loadu_si128((const __m128i *)(in + pos + 64)), b4);
    __m128i o5 = _mm_xor_si128(_mm_loadu_si128((const __m128i *)(in + pos + 80)), b5);
    __m128i o6 = _mm_xor_si128(_mm_loadu_si128((const __m128i *)(in + pos + 96)), b6);
    __m128i o7 = _mm_xor_si128(_mm_loadu_si128((const __m128i *)(in + pos + 112)), b7);
    _mm_storeu_si128((__m128i *)(out + pos + 0), o0);
    _mm_storeu_si128((__m128i *)(out + pos + 16), o1);
    _mm_storeu_si128((__m128i *)(out + pos + 32), o2);
    _mm_storeu_si128((__m128i *)(out + pos + 48), o3);
    _mm_storeu_si128((__m128i *)(out + pos + 64), o4);
    _mm_storeu_si128((__m128i *)(out + pos + 80), o5);
    _mm_storeu_si128((__m128i *)(out + pos + 96), o6);
    _mm_storeu_si128((__m128i *)(out + pos + 112), o7);
    if (is_encrypt) {
      y = fa_ghash_mul_pclmul(_mm_xor_si128(y, fa_gcm_bswap128(o0)), h_ref);
      y = fa_ghash_mul_pclmul(_mm_xor_si128(y, fa_gcm_bswap128(o1)), h_ref);
      y = fa_ghash_mul_pclmul(_mm_xor_si128(y, fa_gcm_bswap128(o2)), h_ref);
      y = fa_ghash_mul_pclmul(_mm_xor_si128(y, fa_gcm_bswap128(o3)), h_ref);
      y = fa_ghash_mul_pclmul(_mm_xor_si128(y, fa_gcm_bswap128(o4)), h_ref);
      y = fa_ghash_mul_pclmul(_mm_xor_si128(y, fa_gcm_bswap128(o5)), h_ref);
      y = fa_ghash_mul_pclmul(_mm_xor_si128(y, fa_gcm_bswap128(o6)), h_ref);
      y = fa_ghash_mul_pclmul(_mm_xor_si128(y, fa_gcm_bswap128(o7)), h_ref);
    }
    pos += 128;
  }
  while (pos < len) {
    c++;
    __m128i ks = fa_aesni_encrypt_blk(key, fa_gcm_be_ctr_block(iv, c));
    size_t n = (len - pos < 16) ? (len - pos) : 16;
    uint8_t ksb[16];
    _mm_storeu_si128((__m128i *)ksb, ks);
    for (size_t i = 0; i < n; i++)
      out[pos + i] = (uint8_t)(in[pos + i] ^ ksb[i]);
    if (is_encrypt)
      y = fa_ghash_update_pclmul(y, h_ref, out + pos, n);
    pos += n;
  }

  uint8_t lens[16];
  uint64_t abits = (uint64_t)aad_len * 8ULL;
  uint64_t cbits = (uint64_t)len * 8ULL;
  for (int i = 0; i < 8; i++) {
    lens[i] = (uint8_t)(abits >> (56 - 8 * i));
    lens[8 + i] = (uint8_t)(cbits >> (56 - 8 * i));
  }
  y = fa_ghash_update_pclmul(y, h_ref, lens, 16);
  __m128i tvec = _mm_xor_si128(fa_gcm_bswap128(y), e_j0);
  _mm_storeu_si128((__m128i *)tag, tvec);
}

#else
#define FREEARC_HAVE_AESNI_BUILD 0
static inline int fa_cpu_has_aesni(void) { return 0; }
static inline int fa_cpu_has_aesni_pclmul(void) { return 0; }
#endif

#endif /* FREEARC_AES_NI_ACCEL_H */
