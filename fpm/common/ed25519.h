/*
 * fpm/common/ed25519.h - Header-only RFC 8032 Ed25519 sign & verify
 *
 * Adapted from the public-domain TweetNaCl Curve25519 / Ed25519 reference
 * (Bernstein, van Gastel, Janssen, Lange, Schwabe, Smetsers), reusing
 * fpm/common/sha512.h. Zero external dependencies, zero heap allocations,
 * zero mutable globals, constant-time scalar multiplication & comparisons.
 *
 * Strict RFC 8032 verification: rejects non-canonical S (>= L) and
 * non-canonical R encodings.
 */
#ifndef FPM_COMMON_ED25519_H
#define FPM_COMMON_ED25519_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "sha512.h"

namespace fpm_ed25519 {

typedef int64_t gf[16];

static inline int vn(const uint8_t *x, const uint8_t *y, int n) {
  uint32_t d = 0;
  for (int i = 0; i < n; i++)
    d |= (uint32_t)(x[i] ^ y[i]);
  return (int)((1u & ((d - 1u) >> 8)) - 1u);
}

static inline void set25519(gf r, const gf a) {
  for (int i = 0; i < 16; i++)
    r[i] = a[i];
}

static inline void car25519(gf o) {
  for (int i = 0; i < 16; i++) {
    o[i] += (1LL << 16);
    int64_t c = o[i] >> 16;
    o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
    o[i] -= c * (1LL << 16);
  }
}

static inline void sel25519(gf p, gf q, int b) {
  int64_t c = ~(int64_t)(b - 1);
  for (int i = 0; i < 16; i++) {
    int64_t t = c & (p[i] ^ q[i]);
    p[i] ^= t;
    q[i] ^= t;
  }
}

static inline void pack25519(uint8_t o[32], const gf n) {
  gf m, t;
  for (int i = 0; i < 16; i++)
    t[i] = n[i];
  car25519(t);
  car25519(t);
  car25519(t);
  for (int j = 0; j < 2; j++) {
    m[0] = t[0] - 0xffed;
    for (int i = 1; i < 15; i++) {
      m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
      m[i - 1] &= 0xffff;
    }
    m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
    int b = (int)((m[15] >> 16) & 1);
    m[14] &= 0xffff;
    sel25519(t, m, 1 - b);
  }
  for (int i = 0; i < 16; i++) {
    o[2 * i] = (uint8_t)(t[i] & 0xff);
    o[2 * i + 1] = (uint8_t)(t[i] >> 8);
  }
}

static inline int neq25519(const gf a, const gf b) {
  uint8_t c[32], d[32];
  pack25519(c, a);
  pack25519(d, b);
  return vn(c, d, 32);
}

static inline uint8_t par25519(const gf a) {
  uint8_t d[32];
  pack25519(d, a);
  return (uint8_t)(d[0] & 1);
}

static inline void unpack25519(gf o, const uint8_t n[32]) {
  for (int i = 0; i < 16; i++)
    o[i] = (int64_t)n[2 * i] + ((int64_t)n[2 * i + 1] << 8);
  o[15] &= 0x7fff;
}

static inline void A(gf o, const gf a, const gf b) {
  for (int i = 0; i < 16; i++)
    o[i] = a[i] + b[i];
}

static inline void Z(gf o, const gf a, const gf b) {
  for (int i = 0; i < 16; i++)
    o[i] = a[i] - b[i];
}

static inline void M(gf o, const gf a, const gf b) {
  int64_t t[31];
  for (int i = 0; i < 31; i++)
    t[i] = 0;
  for (int i = 0; i < 16; i++)
    for (int j = 0; j < 16; j++)
      t[i + j] += a[i] * b[j];
  for (int i = 0; i < 15; i++)
    t[i] += 38 * t[i + 16];
  for (int i = 0; i < 16; i++)
    o[i] = t[i];
  car25519(o);
  car25519(o);
}

static inline void S(gf o, const gf a) { M(o, a, a); }

static inline void inv25519(gf o, const gf i) {
  gf c;
  for (int a = 0; a < 16; a++)
    c[a] = i[a];
  for (int a = 253; a >= 0; a--) {
    S(c, c);
    if (a != 2 && a != 4)
      M(c, c, i);
  }
  for (int a = 0; a < 16; a++)
    o[a] = c[a];
}

static inline void pow2523(gf o, const gf i) {
  gf c;
  for (int a = 0; a < 16; a++)
    c[a] = i[a];
  for (int a = 250; a >= 0; a--) {
    S(c, c);
    if (a != 1)
      M(c, c, i);
  }
  for (int a = 0; a < 16; a++)
    o[a] = c[a];
}

static inline const int64_t *gf_d() {
  static const gf D = {0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141,
                       0x0a4d, 0x0070, 0xe898, 0x7779, 0x4079, 0x8cc7,
                       0xfe73, 0x2b6f, 0x6cee, 0x5203};
  return D;
}

static inline const int64_t *gf_d2() {
  static const gf D2 = {0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283,
                        0x149a, 0x00e0, 0xd130, 0xeef3, 0x80f2, 0x198e,
                        0xfce7, 0x56df, 0xd9dc, 0x2406};
  return D2;
}

static inline const int64_t *gf_X() {
  static const gf X = {0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525,
                       0xc760, 0x692c, 0xdc5c, 0xfdd6, 0xe231, 0xc0a4,
                       0x53fe, 0xcd6e, 0x36d3, 0x2169};
  return X;
}

static inline const int64_t *gf_Y() {
  static const gf Y = {0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
                       0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
                       0x6666, 0x6666, 0x6666, 0x6666};
  return Y;
}

static inline const int64_t *gf_I() {
  static const gf I = {0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f,
                       0x1806, 0x2f43, 0xd7a7, 0x3dfb, 0x0099, 0x2b4d,
                       0xdf0b, 0x4fc1, 0x2480, 0x2b83};
  return I;
}

static inline const uint8_t *scalar_L() {
  static const uint8_t L[32] = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
                                0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
                                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10};
  return L;
}

static inline void add_pt(gf p[4], gf q[4]) {
  gf a, b, c, d, t, e, f, g, h;
  Z(a, p[1], p[0]);
  Z(t, q[1], q[0]);
  M(a, a, t);
  A(b, p[0], p[1]);
  A(t, q[0], q[1]);
  M(b, b, t);
  M(c, p[3], q[3]);
  M(c, c, gf_d2());
  M(d, p[2], q[2]);
  A(d, d, d);
  Z(e, b, a);
  Z(f, d, c);
  A(g, d, c);
  A(h, b, a);
  M(p[0], e, f);
  M(p[1], h, g);
  M(p[2], g, f);
  M(p[3], e, h);
}

static inline void cswap_pt(gf p[4], gf q[4], uint8_t b) {
  for (int i = 0; i < 4; i++)
    sel25519(p[i], q[i], b);
}

static inline void pack_pt(uint8_t r[32], gf p[4]) {
  gf tx, ty, zi;
  inv25519(zi, p[2]);
  M(tx, p[0], zi);
  M(ty, p[1], zi);
  pack25519(r, ty);
  r[31] ^= (uint8_t)(par25519(tx) << 7);
}

static inline void scalarmult(gf p[4], gf q[4], const uint8_t s[32]) {
  static const gf gf0 = {0};
  static const gf gf1 = {1};
  set25519(p[0], gf0);
  set25519(p[1], gf1);
  set25519(p[2], gf1);
  set25519(p[3], gf0);
  for (int i = 255; i >= 0; --i) {
    uint8_t b = (uint8_t)((s[i / 8] >> (i & 7)) & 1);
    cswap_pt(p, q, b);
    add_pt(q, p);
    add_pt(p, p);
    cswap_pt(p, q, b);
  }
}

static inline void scalarbase(gf p[4], const uint8_t s[32]) {
  gf q[4];
  set25519(q[0], gf_X());
  set25519(q[1], gf_Y());
  q[2][0] = 1;
  for (int i = 1; i < 16; i++)
    q[2][i] = 0;
  M(q[3], gf_X(), gf_Y());
  scalarmult(p, q, s);
}

static inline void modL(uint8_t r[32], int64_t x[64]) {
  const uint8_t *L = scalar_L();
  for (int i = 63; i >= 32; --i) {
    int64_t carry = 0;
    int j, k;
    for (j = i - 32, k = i - 12; j < k; ++j) {
      x[j] += carry - 16 * x[i] * L[j - (i - 32)];
      carry = (x[j] + 128) >> 8;
      x[j] -= carry * (1LL << 8);
    }
    x[j] += carry;
    x[i] = 0;
  }
  int64_t carry = 0;
  for (int j = 0; j < 32; j++) {
    x[j] += carry - (x[31] >> 4) * L[j];
    carry = x[j] >> 8;
    x[j] &= 255;
  }
  for (int j = 0; j < 32; j++)
    x[j] -= carry * L[j];
  for (int i = 0; i < 32; i++) {
    x[i + 1] += x[i] >> 8;
    r[i] = (uint8_t)(x[i] & 255);
  }
}

static inline void reduce(uint8_t r[64]) {
  int64_t x[64];
  for (int i = 0; i < 64; i++)
    x[i] = (uint64_t)r[i];
  for (int i = 0; i < 64; i++)
    r[i] = 0;
  modL(r, x);
}

static inline int unpackneg(gf r[4], const uint8_t p[32]) {
  static const gf gf0 = {0};
  static const gf gf1 = {1};
  gf t, chk, num, den, den2, den4, den6;
  set25519(r[2], gf1);
  unpack25519(r[1], p);
  S(num, r[1]);
  M(den, num, gf_d());
  Z(num, num, r[2]);
  A(den, r[2], den);
  S(den2, den);
  S(den4, den2);
  M(den6, den4, den2);
  M(t, den6, num);
  M(t, t, den);
  pow2523(t, t);
  M(t, t, num);
  M(t, t, den);
  M(t, t, den);
  M(r[0], t, den);
  S(chk, r[0]);
  M(chk, chk, den);
  if (neq25519(chk, num))
    M(r[0], r[0], gf_I());
  S(chk, r[0]);
  M(chk, chk, den);
  if (neq25519(chk, num))
    return -1;
  if (par25519(r[0]) == (p[31] >> 7))
    Z(r[0], gf0, r[0]);
  M(r[3], r[0], r[1]);
  return 0;
}

/* Check s < L (strict RFC 8032 canonical scalar check). */
static inline bool is_canonical_scalar(const uint8_t s[32]) {
  const uint8_t *L = scalar_L();
  for (int i = 31; i >= 0; --i) {
    if (s[i] < L[i])
      return true;
    if (s[i] > L[i])
      return false;
  }
  return false; /* s == L is non-canonical */
}

/* Derive 64-byte expanded secret key (seed || pubkey) and 32-byte public key. */
static inline void keypair_from_seed(const uint8_t seed[32], uint8_t sk[64],
                                     uint8_t pk[32]) {
  uint8_t d[64];
  gf p[4];
  fpm_sha512::hash(seed, 32, d);
  d[0] &= 248;
  d[31] &= 127;
  d[31] |= 64;
  scalarbase(p, d);
  pack_pt(pk, p);
  memcpy(sk, seed, 32);
  memcpy(sk + 32, pk, 32);
  fpm_sha512::secure_zero(d, sizeof(d));
}

/* Detached Ed25519 signature: sig = R[32] || S[32]. */
static inline void sign_detached(uint8_t sig[64], const uint8_t *msg,
                                 size_t msg_len, const uint8_t sk[64]) {
  uint8_t d[64], r[64], hram[64];
  int64_t x[64];
  gf p[4];

  fpm_sha512::hash(sk, 32, d);
  d[0] &= 248;
  d[31] &= 127;
  d[31] |= 64;

  fpm_sha512::Sha512 sr;
  sr.update(d + 32, 32);
  sr.update(msg, msg_len);
  sr.finalize(r);
  reduce(r);
  scalarbase(p, r);
  pack_pt(sig, p);

  fpm_sha512::Sha512 sh;
  sh.update(sig, 32);
  sh.update(sk + 32, 32);
  sh.update(msg, msg_len);
  sh.finalize(hram);
  reduce(hram);

  memset(x, 0, sizeof(x));
  for (int i = 0; i < 32; i++)
    x[i] = (int64_t)r[i];
  for (int i = 0; i < 32; i++)
    for (int j = 0; j < 32; j++)
      x[i + j] += (int64_t)hram[i] * (int64_t)d[j];
  modL(sig + 32, x);

  fpm_sha512::secure_zero(d, sizeof(d));
  fpm_sha512::secure_zero(r, sizeof(r));
  fpm_sha512::secure_zero(x, sizeof(x));
}

/* Reject small-order Ed25519 points by checking 8*Q != identity (0, 1). */
static inline bool is_small_order_pt(gf q[4]) {
  gf p[4], t[4];
  uint8_t packed[32];
  static const uint8_t id[32] = {1};
  for (int i = 0; i < 4; i++)
    set25519(p[i], q[i]);
  /* Unpacked q has Y negated vs standard affine? Note add_pt/pack_pt checks
   * directly on 8*P: since -(8*Q) = 0 iff 8*Q = 0, sign doesn't affect 0. */
  for (int r = 0; r < 3; r++) {
    for (int i = 0; i < 4; i++)
      set25519(t[i], p[i]);
    add_pt(p, t);
  }
  pack_pt(packed, p);
  return vn(packed, id, 32) == 0;
}

/* Detached Ed25519 verification: returns true iff signature is valid. */
static inline bool verify_detached(const uint8_t sig[64], const uint8_t *msg,
                                   size_t msg_len, const uint8_t pk[32]) {
  uint8_t t[32], h[64];
  gf p[4], q[4];
  if (!is_canonical_scalar(sig + 32))
    return false;
  if (unpackneg(q, pk) != 0)
    return false;
  if (is_small_order_pt(q))
    return false;

  fpm_sha512::Sha512 sh;
  sh.update(sig, 32);
  sh.update(pk, 32);
  sh.update(msg, msg_len);
  sh.finalize(h);
  reduce(h);

  scalarmult(p, q, h);
  scalarbase(q, sig + 32);
  add_pt(p, q);
  pack_pt(t, p);
  return vn(sig, t, 32) == 0;
}

} /* namespace fpm_ed25519 */

#endif /* FPM_COMMON_ED25519_H */
