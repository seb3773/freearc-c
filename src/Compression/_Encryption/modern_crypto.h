/*
 * modern_crypto.h - Compact self-contained cryptographic primitives for FreeArc-c:
 *   - BLAKE2b (RFC 7693)
 *   - Argon2id v1.3 (RFC 9106)
 *   - AES-GCM (NIST SP 800-38D, reusing LibTomCrypt AES-ECB encryption)
 *   - Streaming 64 KiB chunked AEAD framing (STREAM-style, anti-truncation)
 *
 * Designed for minimal binary footprint (~6-8 KiB) with zero external
 * dependencies, portable across Linux x86_64/ARM64/RISC-V64 and Windows x64.
 */
#ifndef FREEARC_MODERN_CRYPTO_H
#define FREEARC_MODERN_CRYPTO_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------- */
/* Helpers: endianness, rotations, constant-time compare, secure zero         */
/* -------------------------------------------------------------------------- */

#if defined(__GNUC__) && !defined(__clang__)
#define MC_NOINLINE __attribute__((noinline, optimize("Os")))
#elif defined(__clang__)
#define MC_NOINLINE __attribute__((noinline))
#else
#define MC_NOINLINE
#endif

static MC_NOINLINE void mc_secure_zero(void *ptr, size_t len) {
  volatile uint8_t *p = (volatile uint8_t *)ptr;
  while (len--)
    *p++ = 0;
}

static inline int mc_ct_memcmp(const uint8_t *a, const uint8_t *b, size_t len) {
  uint8_t diff = 0;
  for (size_t i = 0; i < len; i++)
    diff |= (uint8_t)(a[i] ^ b[i]);
  return diff != 0;
}

static inline uint32_t mc_load32_le(const uint8_t *p) {
  return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline void mc_store32_le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint64_t mc_load64_le(const uint8_t *p) {
  return ((uint64_t)mc_load32_le(p)) | ((uint64_t)mc_load32_le(p + 4) << 32);
}

static inline void mc_store64_le(uint8_t *p, uint64_t v) {
  mc_store32_le(p, (uint32_t)(v & 0xFFFFFFFFu));
  mc_store32_le(p + 4, (uint32_t)(v >> 32));
}

static inline uint32_t mc_load32_be(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | ((uint32_t)p[3]);
}

static inline void mc_store32_be(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)((v >> 24) & 0xFFu);
  p[1] = (uint8_t)((v >> 16) & 0xFFu);
  p[2] = (uint8_t)((v >> 8) & 0xFFu);
  p[3] = (uint8_t)(v & 0xFFu);
}

static inline uint64_t mc_load64_be(const uint8_t *p) {
  return ((uint64_t)mc_load32_be(p) << 32) | ((uint64_t)mc_load32_be(p + 4));
}

static inline void mc_store64_be(uint8_t *p, uint64_t v) {
  mc_store32_be(p, (uint32_t)(v >> 32));
  mc_store32_be(p + 4, (uint32_t)(v & 0xFFFFFFFFu));
}

static inline uint64_t mc_rotr64(uint64_t x, unsigned n) {
  return (x >> n) | (x << (64u - n));
}

/* -------------------------------------------------------------------------- */
/* BLAKE2b (RFC 7693)                                                         */
/* -------------------------------------------------------------------------- */

typedef struct {
  uint64_t h[8];
  uint64_t t[2];
  uint8_t buf[128];
  size_t buflen;
  size_t outlen;
} mc_blake2b_state;

static const uint64_t mc_blake2b_iv[8] = {
    0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL,
    0xa54ff53a5f1d36f1ULL, 0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL,
    0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL};

static const uint8_t mc_blake2b_sigma[12][16] = {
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

static MC_NOINLINE void mc_blake2b_g(uint64_t v[16], int a, int b, int c, int d,
                                     uint64_t x, uint64_t y) {
  v[a] = v[a] + v[b] + x;
  v[d] = mc_rotr64(v[d] ^ v[a], 32);
  v[c] = v[c] + v[d];
  v[b] = mc_rotr64(v[b] ^ v[c], 24);
  v[a] = v[a] + v[b] + y;
  v[d] = mc_rotr64(v[d] ^ v[a], 16);
  v[c] = v[c] + v[d];
  v[b] = mc_rotr64(v[b] ^ v[c], 63);
}

static MC_NOINLINE void mc_blake2b_compress(mc_blake2b_state *S, const uint8_t block[128],
                                int is_last) {
  uint64_t m[16], v[16];
  for (int i = 0; i < 16; i++)
    m[i] = mc_load64_le(block + i * 8);
  for (int i = 0; i < 8; i++) {
    v[i] = S->h[i];
    v[i + 8] = mc_blake2b_iv[i];
  }
  v[12] ^= S->t[0];
  v[13] ^= S->t[1];
  if (is_last)
    v[14] = ~v[14];

  for (int r = 0; r < 12; r++) {
    const uint8_t *s = mc_blake2b_sigma[r];
    mc_blake2b_g(v, 0, 4, 8, 12, m[s[0]], m[s[1]]);
    mc_blake2b_g(v, 1, 5, 9, 13, m[s[2]], m[s[3]]);
    mc_blake2b_g(v, 2, 6, 10, 14, m[s[4]], m[s[5]]);
    mc_blake2b_g(v, 3, 7, 11, 15, m[s[6]], m[s[7]]);
    mc_blake2b_g(v, 0, 5, 10, 15, m[s[8]], m[s[9]]);
    mc_blake2b_g(v, 1, 6, 11, 12, m[s[10]], m[s[11]]);
    mc_blake2b_g(v, 2, 7, 8, 13, m[s[12]], m[s[13]]);
    mc_blake2b_g(v, 3, 4, 9, 14, m[s[14]], m[s[15]]);
  }
  for (int i = 0; i < 8; i++)
    S->h[i] ^= v[i] ^ v[i + 8];
}

static void mc_blake2b_inc_counter(mc_blake2b_state *S, uint64_t inc) {
  S->t[0] += inc;
  if (S->t[0] < inc)
    S->t[1]++;
}

static int mc_blake2b_init_key(mc_blake2b_state *S, size_t outlen,
                               const uint8_t *key, size_t keylen) {
  if (!S || outlen == 0 || outlen > 64 || keylen > 64)
    return -1;
  memset(S, 0, sizeof(*S));
  for (int i = 0; i < 8; i++)
    S->h[i] = mc_blake2b_iv[i];
  S->h[0] ^= 0x01010000ULL ^ ((uint64_t)keylen << 8) ^ (uint64_t)outlen;
  S->outlen = outlen;
  if (keylen > 0 && key) {
    memcpy(S->buf, key, keylen);
    S->buflen = 128;
  }
  return 0;
}

static int mc_blake2b_init(mc_blake2b_state *S, size_t outlen) {
  return mc_blake2b_init_key(S, outlen, NULL, 0);
}

static MC_NOINLINE void mc_blake2b_update(mc_blake2b_state *S, const uint8_t *in,
                              size_t inlen) {
  if (!in || inlen == 0)
    return;
  if (S->buflen + inlen <= 128) {
    memcpy(S->buf + S->buflen, in, inlen);
    S->buflen += inlen;
    return;
  }
  if (S->buflen > 0) {
    size_t fill = 128 - S->buflen;
    memcpy(S->buf + S->buflen, in, fill);
    mc_blake2b_inc_counter(S, 128);
    mc_blake2b_compress(S, S->buf, 0);
    in += fill;
    inlen -= fill;
    S->buflen = 0;
  }
  while (inlen > 128) {
    mc_blake2b_inc_counter(S, 128);
    mc_blake2b_compress(S, in, 0);
    in += 128;
    inlen -= 128;
  }
  memcpy(S->buf, in, inlen);
  S->buflen = inlen;
}

static MC_NOINLINE void mc_blake2b_final(mc_blake2b_state *S, uint8_t *out) {
  uint8_t digest[64];
  mc_blake2b_inc_counter(S, (uint64_t)S->buflen);
  if (S->buflen < 128)
    memset(S->buf + S->buflen, 0, 128 - S->buflen);
  mc_blake2b_compress(S, S->buf, 1);
  for (int i = 0; i < 8; i++)
    mc_store64_le(digest + i * 8, S->h[i]);
  memcpy(out, digest, S->outlen);
  mc_secure_zero(digest, sizeof(digest));
  mc_secure_zero(S, sizeof(*S));
}

static int mc_blake2b(uint8_t *out, size_t outlen, const uint8_t *in,
                      size_t inlen, const uint8_t *key, size_t keylen) {
  mc_blake2b_state S;
  if (mc_blake2b_init_key(&S, outlen, key, keylen) != 0)
    return -1;
  if (inlen > 0)
    mc_blake2b_update(&S, in, inlen);
  mc_blake2b_final(&S, out);
  return 0;
}

/* -------------------------------------------------------------------------- */
/* Argon2id v1.3 (RFC 9106)                                                   */
/* -------------------------------------------------------------------------- */

typedef struct {
  uint64_t v[128];
} mc_argon2_block;

static inline uint64_t mc_fblamka(uint64_t x, uint64_t y) {
  uint64_t xl = (uint64_t)(uint32_t)x;
  uint64_t yl = (uint64_t)(uint32_t)y;
  return x + y + 2ULL * (xl * yl);
}

static MC_NOINLINE void mc_argon2_gb(uint64_t *a, uint64_t *b, uint64_t *c,
                                     uint64_t *d) {
  *a = mc_fblamka(*a, *b);
  *d = mc_rotr64(*d ^ *a, 32);
  *c = mc_fblamka(*c, *d);
  *b = mc_rotr64(*b ^ *c, 24);
  *a = mc_fblamka(*a, *b);
  *d = mc_rotr64(*d ^ *a, 16);
  *c = mc_fblamka(*c, *d);
  *b = mc_rotr64(*b ^ *c, 63);
}

static MC_NOINLINE void mc_argon2_p16(uint64_t *v[16]) {
  mc_argon2_gb(v[0], v[4], v[8], v[12]);
  mc_argon2_gb(v[1], v[5], v[9], v[13]);
  mc_argon2_gb(v[2], v[6], v[10], v[14]);
  mc_argon2_gb(v[3], v[7], v[11], v[15]);
  mc_argon2_gb(v[0], v[5], v[10], v[15]);
  mc_argon2_gb(v[1], v[6], v[11], v[12]);
  mc_argon2_gb(v[2], v[7], v[8], v[13]);
  mc_argon2_gb(v[3], v[4], v[9], v[14]);
}

static MC_NOINLINE void mc_argon2_fill_block(const mc_argon2_block *prev,
                                 const mc_argon2_block *ref,
                                 mc_argon2_block *next, int with_xor) {
  mc_argon2_block R, Z;
  for (int i = 0; i < 128; i++)
    R.v[i] = ref->v[i] ^ prev->v[i];
  Z = R;

  uint64_t *p[16];
  for (int i = 0; i < 8; i++) {
    uint64_t *r = Z.v + 16 * i;
    for (int k = 0; k < 16; k++)
      p[k] = r + k;
    mc_argon2_p16(p);
  }
  for (int i = 0; i < 8; i++) {
    uint64_t *c = Z.v + 2 * i;
    for (int k = 0; k < 8; k++) {
      p[2 * k] = c + 16 * k;
      p[2 * k + 1] = c + 16 * k + 1;
    }
    mc_argon2_p16(p);
  }

  if (with_xor) {
    for (int i = 0; i < 128; i++)
      next->v[i] ^= R.v[i] ^ Z.v[i];
  } else {
    for (int i = 0; i < 128; i++)
      next->v[i] = R.v[i] ^ Z.v[i];
  }
}

static MC_NOINLINE void mc_argon2_hprime(uint8_t *out, uint32_t outlen, const uint8_t *in,
                             size_t inlen) {
  uint8_t len_le[4];
  mc_store32_le(len_le, outlen);

  mc_blake2b_state S;
  if (outlen <= 64) {
    mc_blake2b_init(&S, outlen);
    mc_blake2b_update(&S, len_le, 4);
    mc_blake2b_update(&S, in, inlen);
    mc_blake2b_final(&S, out);
    return;
  }

  uint8_t v[64];
  mc_blake2b_init(&S, 64);
  mc_blake2b_update(&S, len_le, 4);
  mc_blake2b_update(&S, in, inlen);
  mc_blake2b_final(&S, v);

  memcpy(out, v, 32);
  out += 32;
  uint32_t rem = outlen - 32;
  while (rem > 64) {
    mc_blake2b(v, 64, v, 64, NULL, 0);
    memcpy(out, v, 32);
    out += 32;
    rem -= 32;
  }
  mc_blake2b(out, rem, v, 64, NULL, 0);
  mc_secure_zero(v, sizeof(v));
}

static void mc_argon2_load_block(mc_argon2_block *dst, const uint8_t src[1024]) {
  for (int i = 0; i < 128; i++)
    dst->v[i] = mc_load64_le(src + i * 8);
}

static void mc_argon2_store_block(uint8_t dst[1024],
                                  const mc_argon2_block *src) {
  for (int i = 0; i < 128; i++)
    mc_store64_le(dst + i * 8, src->v[i]);
}

static void mc_argon2_next_addresses(mc_argon2_block *addr_block,
                                     mc_argon2_block *input_block,
                                     const mc_argon2_block *zero_block) {
  input_block->v[6]++;
  mc_argon2_fill_block(zero_block, input_block, addr_block, 0);
  mc_argon2_fill_block(zero_block, addr_block, addr_block, 0);
}

static uint32_t mc_argon2_index_alpha(uint32_t pass, uint32_t slice,
                                      uint32_t index, uint32_t seg_len,
                                      uint32_t lane_len, int same_lane,
                                      uint32_t pseudo_rand_j1) {
  uint32_t ref_area_size;
  if (pass == 0) {
    if (slice == 0) {
      ref_area_size = index - 1;
    } else if (same_lane) {
      ref_area_size = slice * seg_len + index - 1;
    } else {
      ref_area_size = slice * seg_len + (index == 0 ? (uint32_t)-1 : 0u);
    }
  } else {
    if (same_lane) {
      ref_area_size = lane_len - seg_len + index - 1;
    } else {
      ref_area_size = lane_len - seg_len + (index == 0 ? (uint32_t)-1 : 0u);
    }
  }

  uint64_t rel_pos = (uint64_t)pseudo_rand_j1;
  rel_pos = (rel_pos * rel_pos) >> 32;
  rel_pos = (uint64_t)ref_area_size - 1ULL -
            (((uint64_t)ref_area_size * rel_pos) >> 32);

  uint32_t start_pos = 0;
  if (pass != 0)
    start_pos = (slice == 3) ? 0u : (slice + 1u) * seg_len;

  return (uint32_t)(((uint64_t)start_pos + rel_pos) % (uint64_t)lane_len);
}

/*
 * Argon2id v1.3 (RFC 9106) key derivation.
 * Returns 0 on success, -1 on invalid params, -2 on allocation failure.
 */
static MC_NOINLINE int mc_argon2id_ex(const uint8_t *pwd, size_t pwdlen,
                          const uint8_t *salt, size_t saltlen,
                          const uint8_t *secret, size_t secretlen,
                          const uint8_t *ad, size_t adlen, uint32_t t_cost,
                          uint32_t m_cost_kib, uint32_t lanes, uint8_t *out,
                          uint32_t outlen) {
  if (!out || outlen < 4 || t_cost < 1 || lanes < 1 || lanes > 64)
    return -1;
  if (m_cost_kib < 8u * lanes || m_cost_kib > 2097152u)
    return -1;
  if (saltlen < 8 || !salt)
    return -1;

  uint32_t seg_len = m_cost_kib / (4u * lanes);
  if (seg_len < 2)
    return -1;
  uint32_t lane_len = seg_len * 4u;
  uint32_t memory_blocks = lane_len * lanes;

  mc_argon2_block *mem =
      (mc_argon2_block *)malloc((size_t)memory_blocks * sizeof(mc_argon2_block));
  if (!mem)
    return -2;

  /* H0 = BLAKE2b-512(...) */
  uint8_t h0_seed[72];
  uint8_t u32[4];
  mc_blake2b_state S;
  mc_blake2b_init(&S, 64);

  mc_store32_le(u32, lanes);
  mc_blake2b_update(&S, u32, 4);
  mc_store32_le(u32, outlen);
  mc_blake2b_update(&S, u32, 4);
  mc_store32_le(u32, m_cost_kib);
  mc_blake2b_update(&S, u32, 4);
  mc_store32_le(u32, t_cost);
  mc_blake2b_update(&S, u32, 4);
  mc_store32_le(u32, 0x13u); /* Argon2 v1.3 */
  mc_blake2b_update(&S, u32, 4);
  mc_store32_le(u32, 2u); /* Argon2id = 2 */
  mc_blake2b_update(&S, u32, 4);

  mc_store32_le(u32, (uint32_t)pwdlen);
  mc_blake2b_update(&S, u32, 4);
  if (pwdlen > 0 && pwd)
    mc_blake2b_update(&S, pwd, pwdlen);

  mc_store32_le(u32, (uint32_t)saltlen);
  mc_blake2b_update(&S, u32, 4);
  mc_blake2b_update(&S, salt, saltlen);

  mc_store32_le(u32, (uint32_t)secretlen);
  mc_blake2b_update(&S, u32, 4);
  if (secretlen > 0 && secret)
    mc_blake2b_update(&S, secret, secretlen);

  mc_store32_le(u32, (uint32_t)adlen);
  mc_blake2b_update(&S, u32, 4);
  if (adlen > 0 && ad)
    mc_blake2b_update(&S, ad, adlen);

  mc_blake2b_final(&S, h0_seed);

  /* Initial 2 blocks per lane */
  uint8_t block_bytes[1024];
  for (uint32_t l = 0; l < lanes; l++) {
    mc_store32_le(h0_seed + 64, 0u);
    mc_store32_le(h0_seed + 68, l);
    mc_argon2_hprime(block_bytes, 1024, h0_seed, 72);
    mc_argon2_load_block(&mem[l * lane_len + 0], block_bytes);

    mc_store32_le(h0_seed + 64, 1u);
    mc_store32_le(h0_seed + 68, l);
    mc_argon2_hprime(block_bytes, 1024, h0_seed, 72);
    mc_argon2_load_block(&mem[l * lane_len + 1], block_bytes);
  }
  mc_secure_zero(h0_seed, sizeof(h0_seed));

  mc_argon2_block zero_block, input_block, addr_block;
  memset(&zero_block, 0, sizeof(zero_block));

  for (uint32_t pass = 0; pass < t_cost; pass++) {
    for (uint32_t slice = 0; slice < 4; slice++) {
      int data_indep = (pass == 0 && slice < 2);
      for (uint32_t lane = 0; lane < lanes; lane++) {
        if (data_indep) {
          memset(&input_block, 0, sizeof(input_block));
          input_block.v[0] = pass;
          input_block.v[1] = lane;
          input_block.v[2] = slice;
          input_block.v[3] = memory_blocks;
          input_block.v[4] = t_cost;
          input_block.v[5] = 2u; /* Argon2id */
          input_block.v[6] = 0;
          mc_argon2_next_addresses(&addr_block, &input_block, &zero_block);
        }

        uint32_t start_idx = (pass == 0 && slice == 0) ? 2u : 0u;
        uint32_t cur_offset = lane * lane_len + slice * seg_len + start_idx;
        uint32_t prev_offset = (cur_offset % lane_len == 0)
                                   ? (cur_offset + lane_len - 1u)
                                   : (cur_offset - 1u);

        for (uint32_t i = start_idx; i < seg_len; i++) {
          if (cur_offset % lane_len == 1u && i != start_idx) {
            /* handled cleanly by sequential prev_offset update below */
          }
          uint64_t pseudo_rand;
          if (data_indep) {
            if (i % 128u == 0 && i > 0)
              mc_argon2_next_addresses(&addr_block, &input_block, &zero_block);
            pseudo_rand = addr_block.v[i % 128u];
          } else {
            pseudo_rand = mem[prev_offset].v[0];
          }

          uint32_t j1 = (uint32_t)(pseudo_rand & 0xFFFFFFFFULL);
          uint32_t j2 = (uint32_t)(pseudo_rand >> 32);
          uint32_t ref_lane = (pass == 0 && slice == 0) ? lane : (j2 % lanes);
          uint32_t ref_index =
              mc_argon2_index_alpha(pass, slice, i, seg_len, lane_len,
                                    ref_lane == lane, j1);

          const mc_argon2_block *ref_blk =
              &mem[ref_lane * lane_len + ref_index];
          mc_argon2_fill_block(&mem[prev_offset], ref_blk, &mem[cur_offset],
                               pass > 0);

          prev_offset = cur_offset;
          cur_offset++;
        }
      }
    }
  }

  /* Final block = XOR of last block in each lane */
  mc_argon2_block final_blk = mem[lane_len - 1u];
  for (uint32_t l = 1; l < lanes; l++) {
    const mc_argon2_block *lb = &mem[l * lane_len + lane_len - 1u];
    for (int i = 0; i < 128; i++)
      final_blk.v[i] ^= lb->v[i];
  }
  mc_argon2_store_block(block_bytes, &final_blk);
  mc_argon2_hprime(out, outlen, block_bytes, 1024);

  mc_secure_zero(block_bytes, sizeof(block_bytes));
  mc_secure_zero(&final_blk, sizeof(final_blk));
  mc_secure_zero(&addr_block, sizeof(addr_block));
  mc_secure_zero(&input_block, sizeof(input_block));
  mc_secure_zero(mem, (size_t)memory_blocks * sizeof(mc_argon2_block));
  free(mem);
  return 0;
}

static int mc_argon2id(const uint8_t *pwd, size_t pwdlen, const uint8_t *salt,
                       size_t saltlen, uint32_t t_cost, uint32_t m_cost_kib,
                       uint32_t lanes, uint8_t *out, uint32_t outlen) {
  return mc_argon2id_ex(pwd, pwdlen, salt, saltlen, NULL, 0, NULL, 0, t_cost,
                        m_cost_kib, lanes, out, outlen);
}

/* -------------------------------------------------------------------------- */
/* AES-GCM (NIST SP 800-38D) using caller-provided AES-ECB encrypt callback   */
/* -------------------------------------------------------------------------- */

typedef void (*mc_aes_ecb_fn)(const uint8_t in[16], uint8_t out[16],
                              void *key_ctx);

typedef struct {
  uint64_t hi;
  uint64_t lo;
} mc_gf128;

typedef struct {
  mc_aes_ecb_fn aes_enc;
  void *aes_ctx;
  mc_gf128 H_tbl[16]; /* 256-byte 4-bit Shoup GHASH table */
} mc_gcm_ctx;

/* Reduction table for shifting right by 4 bits in GF(2^128) (poly 0xE1) */
static const uint16_t mc_gcm_r4[16] = {
    0x0000, 0x1C20, 0x3840, 0x2460, 0x7080, 0x6CA0, 0x48C0, 0x54E0,
    0xE100, 0xFD20, 0xD940, 0xC560, 0x9180, 0x8DA0, 0xA9C0, 0xB5E0};

static inline mc_gf128 mc_gf128_mul_x(mc_gf128 v) {
  uint64_t lsb = v.lo & 1ULL;
  mc_gf128 r;
  r.lo = (v.lo >> 1) | (v.hi << 63);
  r.hi = (v.hi >> 1) ^ (lsb ? 0xE100000000000000ULL : 0ULL);
  return r;
}

static MC_NOINLINE void mc_gcm_init(mc_gcm_ctx *ctx, mc_aes_ecb_fn aes_enc, void *aes_ctx) {
  uint8_t zero[16], h_bytes[16];
  memset(zero, 0, sizeof(zero));
  ctx->aes_enc = aes_enc;
  ctx->aes_ctx = aes_ctx;
  aes_enc(zero, h_bytes, aes_ctx);

  mc_gf128 H;
  H.hi = mc_load64_be(h_bytes);
  H.lo = mc_load64_be(h_bytes + 8);
  mc_secure_zero(h_bytes, sizeof(h_bytes));

  ctx->H_tbl[0].hi = 0;
  ctx->H_tbl[0].lo = 0;
  ctx->H_tbl[8] = H;
  ctx->H_tbl[4] = mc_gf128_mul_x(ctx->H_tbl[8]);
  ctx->H_tbl[2] = mc_gf128_mul_x(ctx->H_tbl[4]);
  ctx->H_tbl[1] = mc_gf128_mul_x(ctx->H_tbl[2]);
  for (int i = 2; i < 16; i <<= 1) {
    for (int j = 1; j < i; j++) {
      ctx->H_tbl[i + j].hi = ctx->H_tbl[i].hi ^ ctx->H_tbl[j].hi;
      ctx->H_tbl[i + j].lo = ctx->H_tbl[i].lo ^ ctx->H_tbl[j].lo;
    }
  }
}

static MC_NOINLINE void mc_ghash_mul(const mc_gcm_ctx *ctx, uint8_t y[16]) {
  uint64_t zhi = 0, zlo = 0;
  for (int i = 15; i >= 0; i--) {
    uint8_t b = y[i];
    uint8_t lo = b & 0x0Fu;
    uint8_t hi = (uint8_t)(b >> 4);

    uint64_t rem = zlo & 0x0Fu;
    zlo = (zlo >> 4) | (zhi << 60);
    zhi = (zhi >> 4) ^ ((uint64_t)mc_gcm_r4[rem] << 48);
    zhi ^= ctx->H_tbl[lo].hi;
    zlo ^= ctx->H_tbl[lo].lo;

    rem = zlo & 0x0Fu;
    zlo = (zlo >> 4) | (zhi << 60);
    zhi = (zhi >> 4) ^ ((uint64_t)mc_gcm_r4[rem] << 48);
    zhi ^= ctx->H_tbl[hi].hi;
    zlo ^= ctx->H_tbl[hi].lo;
  }
  mc_store64_be(y, zhi);
  mc_store64_be(y + 8, zlo);
}

static void mc_ghash_update(const mc_gcm_ctx *ctx, uint8_t y[16],
                            const uint8_t *data, size_t len) {
  while (len >= 16) {
    for (int i = 0; i < 16; i++)
      y[i] ^= data[i];
    mc_ghash_mul(ctx, y);
    data += 16;
    len -= 16;
  }
  if (len > 0) {
    for (size_t i = 0; i < len; i++)
      y[i] ^= data[i];
    mc_ghash_mul(ctx, y);
  }
}

static MC_NOINLINE void mc_gcm_crypt_and_tag(const mc_gcm_ctx *ctx, int is_encrypt,
                                 const uint8_t iv[12], const uint8_t *aad,
                                 size_t aad_len, const uint8_t *in,
                                 uint8_t *out, size_t len, uint8_t tag[16]) {
  uint8_t j0[16], ctr[16], e_j0[16], ks[16], y[16];
  memcpy(j0, iv, 12);
  j0[12] = 0;
  j0[13] = 0;
  j0[14] = 0;
  j0[15] = 1;
  ctx->aes_enc(j0, e_j0, ctx->aes_ctx);

  memset(y, 0, sizeof(y));
  if (aad && aad_len > 0)
    mc_ghash_update(ctx, y, aad, aad_len);

  memcpy(ctr, j0, 16);
  uint32_t c = 1;
  size_t pos = 0;

  if (!is_encrypt && len > 0)
    mc_ghash_update(ctx, y, in, len);

  while (pos < len) {
    c++;
    mc_store32_be(ctr + 12, c);
    ctx->aes_enc(ctr, ks, ctx->aes_ctx);
    size_t n = (len - pos < 16) ? (len - pos) : 16;
    for (size_t i = 0; i < n; i++)
      out[pos + i] = (uint8_t)(in[pos + i] ^ ks[i]);
    pos += n;
  }

  if (is_encrypt && len > 0)
    mc_ghash_update(ctx, y, out, len);

  uint8_t lens[16];
  mc_store64_be(lens, (uint64_t)aad_len * 8ULL);
  mc_store64_be(lens + 8, (uint64_t)len * 8ULL);
  mc_ghash_update(ctx, y, lens, 16);

  for (int i = 0; i < 16; i++)
    tag[i] = (uint8_t)(y[i] ^ e_j0[i]);

  mc_secure_zero(e_j0, sizeof(e_j0));
  mc_secure_zero(ks, sizeof(ks));
}

static void mc_gcm_encrypt(const mc_gcm_ctx *ctx, const uint8_t iv[12],
                           const uint8_t *aad, size_t aad_len,
                           const uint8_t *pt, uint8_t *ct, size_t len,
                           uint8_t tag[16]) {
  mc_gcm_crypt_and_tag(ctx, 1, iv, aad, aad_len, pt, ct, len, tag);
}

static int mc_gcm_decrypt(const mc_gcm_ctx *ctx, const uint8_t iv[12],
                          const uint8_t *aad, size_t aad_len,
                          const uint8_t *ct, uint8_t *pt, size_t len,
                          const uint8_t expected_tag[16]) {
  uint8_t calc_tag[16];
  mc_gcm_crypt_and_tag(ctx, 0, iv, aad, aad_len, ct, pt, len, calc_tag);
  int bad = mc_ct_memcmp(calc_tag, expected_tag, 16);
  mc_secure_zero(calc_tag, sizeof(calc_tag));
  if (bad) {
    if (pt && len > 0)
      mc_secure_zero(pt, len);
    return -1;
  }
  return 0;
}

/* Streaming chunked AEAD constants & per-chunk nonce/AAD derivation */
#define MC_GCM_CHUNK_SIZE 65536u
#define MC_GCM_TAG_SIZE   16u

static inline void mc_gcm_chunk_iv_aad(const uint8_t base_iv[12],
                                       uint64_t chunk_idx, uint8_t is_final,
                                       uint8_t chunk_iv[12], uint8_t aad[9]) {
  memcpy(chunk_iv, base_iv, 4);
  uint64_t low = mc_load64_be(base_iv + 4) ^ chunk_idx;
  mc_store64_be(chunk_iv + 4, low);
  mc_store64_be(aad, chunk_idx);
  aad[8] = is_final;
}

#ifdef __cplusplus
}
#endif

#endif /* FREEARC_MODERN_CRYPTO_H */

