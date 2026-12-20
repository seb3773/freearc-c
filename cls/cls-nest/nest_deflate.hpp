// nest_deflate.hpp - bounded RFC 1951 deflate stream boundary / output-size
// scanner (bit-exact, no output materialization).
#ifndef NEST_DEFLATE_HPP
#define NEST_DEFLATE_HPP

#include <stdint.h>
#include <string.h>

#include "nest_common.hpp"

namespace nest {

struct BitReader {
  const uint8_t* p;
  size_t n;
  size_t pos;
  uint64_t buf;
  int cnt;
  bool ok;

  BitReader(const uint8_t* p_, size_t n_)
      : p(p_), n(n_), pos(0), buf(0), cnt(0), ok(true) {}

  bool fill(int need) {
    while (cnt < need) {
      if (pos >= n) return false;
      buf |= (uint64_t)p[pos++] << cnt;
      cnt += 8;
    }
    return true;
  }

  uint32_t get(int nb) {
    if (nb <= 0) return 0;
    if (!ok) return 0;
    if (!fill(nb)) {
      ok = false;
      return 0;
    }
    uint32_t v = (uint32_t)(buf & ((1ULL << nb) - 1ULL));
    buf >>= nb;
    cnt -= nb;
    return v;
  }

  void align_byte() {
    int drop = cnt & 7;
    buf >>= drop;
    cnt -= drop;
  }

  bool skip_bytes(uint64_t len) {
    while (len > 0 && cnt >= 8) {
      buf >>= 8;
      cnt -= 8;
      len--;
    }
    if (len > 0) {
      uint64_t rem = (uint64_t)(n - pos);
      if (len > rem) return false;
      pos += (size_t)len;
    }
    return true;
  }

  uint64_t bits_consumed() const {
    return (uint64_t)pos * 8u - (uint64_t)cnt;
  }
};

struct HuffTable {
  uint16_t count[16];
  uint32_t first_code[16];
  uint32_t first_idx[16];
  int16_t syms[320];
  int maxbits;
  bool valid;
};

static inline bool build_huff(const uint8_t* lens, int n, HuffTable* t) {
  memset(t->count, 0, sizeof(t->count));
  memset(t->first_code, 0, sizeof(t->first_code));
  memset(t->first_idx, 0, sizeof(t->first_idx));
  t->maxbits = 0;
  t->valid = false;
  for (int i = 0; i < n; i++) {
    int l = lens[i];
    if (l < 0 || l > 15) return false;
    if (l) {
      t->count[l]++;
      if (l > t->maxbits) t->maxbits = l;
    }
  }
  if (t->maxbits == 0) return false;
  int left = 1;
  for (int b = 1; b <= 15; b++) {
    left <<= 1;
    left -= t->count[b];
    if (left < 0) return false;
  }
  uint32_t code = 0;
  uint32_t idx = 0;
  for (int b = 1; b <= 15; b++) {
    code = (code + t->count[b - 1]) << 1;
    t->first_code[b] = code;
    t->first_idx[b] = idx;
    idx += t->count[b];
  }
  int cursor[16];
  for (int b = 0; b < 16; b++) cursor[b] = (int)t->first_idx[b];
  for (int s = 0; s < n; s++) {
    int l = lens[s];
    if (l) {
      if (cursor[l] >= 320) return false;
      t->syms[cursor[l]++] = (int16_t)s;
    }
  }
  t->valid = true;
  return true;
}

static inline int huff_decode(BitReader& br, const HuffTable& t) {
  if (!t.valid) return -1;
  uint32_t code = 0;
  for (int b = 1; b <= t.maxbits; b++) {
    uint32_t bit = br.get(1);
    if (!br.ok) return -1;
    code = (code << 1) | bit;
    uint32_t cnt = t.count[b];
    if (cnt && code >= t.first_code[b]) {
      uint32_t d = code - t.first_code[b];
      if (d < cnt) return t.syms[t.first_idx[b] + d];
    }
  }
  return -1;
}

static const HuffTable& fixed_lit_table() {
  static const HuffTable t = []() {
    uint8_t lens[288];
    for (int i = 0; i < 144; i++) lens[i] = 8;
    for (int i = 144; i < 256; i++) lens[i] = 9;
    for (int i = 256; i < 280; i++) lens[i] = 7;
    for (int i = 280; i < 288; i++) lens[i] = 8;
    HuffTable h;
    build_huff(lens, 288, &h);
    return h;
  }();
  return t;
}

static const HuffTable& fixed_dist_table() {
  static const HuffTable t = []() {
    uint8_t lens[32];
    for (int i = 0; i < 32; i++) lens[i] = 5;
    HuffTable h;
    build_huff(lens, 32, &h);
    return h;
  }();
  return t;
}

static const uint16_t kLenBase[29] = {
    3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
    31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                      2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t kDistBase[30] = {
    1,    2,    3,    4,    5,    7,    9,     13,    17,    25,
    33,   49,   65,   97,   129,  193,  257,   385,   513,   769,
    1025, 1537, 2049, 3073, 4097, 6145, 8193,  12289, 16385, 24577};
static const uint8_t kDistExtra[30] = {0, 0, 0,  0,  1,  1,  2,  2,  3,  3,
                                       4, 4, 5,  5,  6,  6,  7,  7,  8,  8,
                                       9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
static const uint8_t kClOrder[19] = {16, 17, 18, 0, 8,  7, 9,  6,  10, 5,
                                     11, 4,  12, 3, 13, 2, 14, 1,  15};

// Walks one complete raw deflate stream starting at p[0..n).
// Fails if the stream is malformed, truncated, or expands past max_out.
// On success returns consumed bytes (rounded up to a whole byte, matching
// preflate's deflate_size) and the exact uncompressed length.
static inline bool deflate_scan(const uint8_t* p, size_t n, uint64_t max_out,
                                size_t* consumed, uint64_t* out_len) {
  if (consumed) *consumed = 0;
  if (out_len) *out_len = 0;
  if (!p) return false;
  BitReader br(p, n);
  uint64_t total_out = 0;
  int bfinal = 0;
  int guard = 0;
  do {
    if (++guard > 1000000) return false;
    bfinal = (int)br.get(1);
    int btype = (int)br.get(2);
    if (!br.ok) return false;
    if (btype == 0) {
      br.align_byte();
      uint32_t len = br.get(16);
      uint32_t nlen = br.get(16);
      if (!br.ok) return false;
      if ((len ^ 0xFFFFu) != nlen) return false;
      total_out += len;
      if (total_out > max_out) return false;
      if (!br.skip_bytes(len)) return false;
    } else if (btype == 1 || btype == 2) {
      HuffTable dyn_lit, dyn_dist;
      const HuffTable* lit;
      const HuffTable* dist;
      if (btype == 1) {
        lit = &fixed_lit_table();
        dist = &fixed_dist_table();
      } else {
        int hlit = (int)br.get(5) + 257;
        int hdist = (int)br.get(5) + 1;
        int hclen = (int)br.get(4) + 4;
        if (!br.ok) return false;
        if (hlit > 286 || hdist > 32 || hclen > 19) return false;
        uint8_t cl_lens[19] = {0};
        for (int i = 0; i < hclen; i++) {
          uint32_t v = br.get(3);
          if (!br.ok) return false;
          cl_lens[kClOrder[i]] = (uint8_t)v;
        }
        HuffTable cl_tbl;
        if (!build_huff(cl_lens, 19, &cl_tbl)) return false;
        uint8_t lens[320];
        memset(lens, 0, sizeof(lens));
        int total = hlit + hdist;
        int idx = 0;
        while (idx < total) {
          int sym = huff_decode(br, cl_tbl);
          if (sym < 0) return false;
          if (sym < 16) {
            lens[idx++] = (uint8_t)sym;
          } else if (sym == 16) {
            if (idx == 0) return false;
            int rep = 3 + (int)br.get(2);
            if (!br.ok || idx + rep > total) return false;
            uint8_t prev = lens[idx - 1];
            for (int k = 0; k < rep; k++) lens[idx++] = prev;
          } else if (sym == 17) {
            int rep = 3 + (int)br.get(3);
            if (!br.ok || idx + rep > total) return false;
            for (int k = 0; k < rep; k++) lens[idx++] = 0;
          } else if (sym == 18) {
            int rep = 11 + (int)br.get(7);
            if (!br.ok || idx + rep > total) return false;
            for (int k = 0; k < rep; k++) lens[idx++] = 0;
          } else {
            return false;
          }
        }
        if (!build_huff(lens, hlit, &dyn_lit)) return false;
        if (!build_huff(lens + hlit, hdist, &dyn_dist)) return false;
        lit = &dyn_lit;
        dist = &dyn_dist;
      }
      for (;;) {
        int sym = huff_decode(br, *lit);
        if (sym < 0) return false;
        if (sym < 256) {
          total_out++;
          if (total_out > max_out) return false;
        } else if (sym == 256) {
          break;
        } else if (sym <= 285) {
          int li = sym - 257;
          uint32_t len = kLenBase[li] + br.get(kLenExtra[li]);
          if (!br.ok) return false;
          int ds = huff_decode(br, *dist);
          if (ds < 0 || ds > 29) return false;
          br.get(kDistExtra[ds]);
          if (!br.ok) return false;
          total_out += len;
          if (total_out > max_out) return false;
        } else {
          return false;
        }
      }
    } else {
      return false;
    }
  } while (!bfinal);

  uint64_t bits = br.bits_consumed();
  uint64_t cbytes = (bits + 7u) >> 3;
  if (cbytes == 0 || cbytes > n) return false;
  if (consumed) *consumed = (size_t)cbytes;
  if (out_len) *out_len = total_out;
  return true;
}

}  // namespace nest

#endif  // NEST_DEFLATE_HPP
