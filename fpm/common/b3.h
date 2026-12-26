/*
 * b3.h - Compact standalone spec-compliant BLAKE3 (256-bit) hasher for FPM plugins
 */
#ifndef FREEARC_FPM_COMMON_B3_H
#define FREEARC_FPM_COMMON_B3_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace fpm_b3 {

static const uint32_t B3_IV[8] = {
    0x6A09E667u, 0xBB67AE85u, 0x3C6EF372u, 0xA54FF53Au,
    0x510E527Fu, 0x9B05688Cu, 0x1F83D9ABu, 0x5BE0CD19u};

static const uint8_t B3_MSG_PERM[16] = {2, 6, 3, 10, 7, 0, 4, 13,
                                        1, 11, 12, 5, 9, 14, 15, 8};

static const uint32_t B3_CHUNK_START = 1u << 0;
static const uint32_t B3_CHUNK_END = 1u << 1;
static const uint32_t B3_PARENT = 1u << 2;
static const uint32_t B3_ROOT = 1u << 3;
static const size_t B3_BLOCK_LEN = 64;
static const size_t B3_CHUNK_LEN = 1024;

static inline uint32_t b3_rotr(uint32_t x, unsigned n) {
  return (x >> n) | (x << (32u - n));
}

static inline uint32_t b3_load32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline void b3_store32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void b3_g(uint32_t *s, size_t a, size_t b, size_t c, size_t d,
                        uint32_t mx, uint32_t my) {
  s[a] = s[a] + s[b] + mx;
  s[d] = b3_rotr(s[d] ^ s[a], 16);
  s[c] = s[c] + s[d];
  s[b] = b3_rotr(s[b] ^ s[c], 12);
  s[a] = s[a] + s[b] + my;
  s[d] = b3_rotr(s[d] ^ s[a], 8);
  s[c] = s[c] + s[d];
  s[b] = b3_rotr(s[b] ^ s[c], 7);
}

static inline void b3_round(uint32_t *s, const uint32_t *m) {
  b3_g(s, 0, 4, 8, 12, m[0], m[1]);
  b3_g(s, 1, 5, 9, 13, m[2], m[3]);
  b3_g(s, 2, 6, 10, 14, m[4], m[5]);
  b3_g(s, 3, 7, 11, 15, m[6], m[7]);
  b3_g(s, 0, 5, 10, 15, m[8], m[9]);
  b3_g(s, 1, 6, 11, 12, m[10], m[11]);
  b3_g(s, 2, 7, 8, 13, m[12], m[13]);
  b3_g(s, 3, 4, 9, 14, m[14], m[15]);
}

static inline void b3_compress(const uint32_t cv[8], const uint8_t block[64],
                               uint32_t block_len, uint64_t counter,
                               uint32_t flags, uint32_t out[16]) {
  uint32_t m[16];
  for (size_t i = 0; i < 16; i++)
    m[i] = b3_load32(block + i * 4);
  uint32_t s[16] = {cv[0], cv[1], cv[2], cv[3], cv[4], cv[5], cv[6], cv[7],
                    B3_IV[0], B3_IV[1], B3_IV[2], B3_IV[3],
                    (uint32_t)(counter & 0xFFFFFFFFu),
                    (uint32_t)(counter >> 32), block_len, flags};
  for (int r = 0; r < 7; r++) {
    b3_round(s, m);
    if (r < 6) {
      uint32_t perm[16];
      for (size_t i = 0; i < 16; i++)
        perm[i] = m[B3_MSG_PERM[i]];
      memcpy(m, perm, sizeof(m));
    }
  }
  for (size_t i = 0; i < 8; i++) {
    s[i] ^= s[i + 8];
    s[i + 8] ^= cv[i];
  }
  memcpy(out, s, sizeof(s));
}

struct B3Output {
  uint32_t cv[8];
  uint8_t block[64];
  uint32_t block_len;
  uint64_t counter;
  uint32_t flags;

  void chaining_value(uint32_t out[8]) const {
    uint32_t words[16];
    b3_compress(cv, block, block_len, counter, flags, words);
    memcpy(out, words, 8 * sizeof(uint32_t));
  }

  void root_digest(uint8_t out[32]) const {
    uint32_t words[16];
    b3_compress(cv, block, block_len, 0, flags | B3_ROOT, words);
    for (size_t i = 0; i < 8; i++)
      b3_store32(out + i * 4, words[i]);
  }
};

struct B3Hasher {
  uint32_t chunk_cv[8];
  uint64_t chunk_counter;
  uint8_t block[64];
  uint8_t block_len;
  uint8_t blocks_compressed;
  uint32_t cv_stack[54][8];
  uint8_t cv_stack_len;

  void reset() {
    memcpy(chunk_cv, B3_IV, sizeof(B3_IV));
    chunk_counter = 0;
    memset(block, 0, sizeof(block));
    block_len = 0;
    blocks_compressed = 0;
    cv_stack_len = 0;
  }

  size_t chunk_len() const {
    return (size_t)blocks_compressed * B3_BLOCK_LEN + (size_t)block_len;
  }

  uint32_t chunk_start_flag() const {
    return (blocks_compressed == 0) ? B3_CHUNK_START : 0u;
  }

  B3Output chunk_output() const {
    B3Output o;
    memcpy(o.cv, chunk_cv, sizeof(chunk_cv));
    memcpy(o.block, block, sizeof(block));
    o.block_len = block_len;
    o.counter = chunk_counter;
    o.flags = chunk_start_flag() | B3_CHUNK_END;
    return o;
  }

  static B3Output parent_output(const uint32_t left[8],
                                const uint32_t right[8]) {
    B3Output o;
    memcpy(o.cv, B3_IV, sizeof(B3_IV));
    for (size_t i = 0; i < 8; i++) {
      b3_store32(o.block + i * 4, left[i]);
      b3_store32(o.block + (i + 8) * 4, right[i]);
    }
    o.block_len = (uint32_t)B3_BLOCK_LEN;
    o.counter = 0;
    o.flags = B3_PARENT;
    return o;
  }

  void add_chunk_cv(uint32_t new_cv[8], uint64_t total_chunks) {
    while ((total_chunks & 1u) == 0u) {
      uint32_t parent[8];
      B3Output po = parent_output(cv_stack[cv_stack_len - 1], new_cv);
      po.chaining_value(parent);
      memcpy(new_cv, parent, sizeof(parent));
      cv_stack_len--;
      total_chunks >>= 1;
    }
    memcpy(cv_stack[cv_stack_len], new_cv, 8 * sizeof(uint32_t));
    cv_stack_len++;
  }

  void update(const uint8_t *data, size_t len) {
    while (len > 0) {
      if (chunk_len() == B3_CHUNK_LEN) {
        uint32_t cv[8];
        chunk_output().chaining_value(cv);
        uint64_t total_chunks = chunk_counter + 1;
        add_chunk_cv(cv, total_chunks);
        memcpy(chunk_cv, B3_IV, sizeof(B3_IV));
        chunk_counter = total_chunks;
        memset(block, 0, sizeof(block));
        block_len = 0;
        blocks_compressed = 0;
      }
      size_t want = B3_CHUNK_LEN - chunk_len();
      size_t take = (len < want) ? len : want;
      while (take > 0) {
        if (block_len == B3_BLOCK_LEN) {
          uint32_t words[16];
          b3_compress(chunk_cv, block, (uint32_t)B3_BLOCK_LEN, chunk_counter,
                      chunk_start_flag(), words);
          memcpy(chunk_cv, words, sizeof(chunk_cv));
          blocks_compressed++;
          memset(block, 0, sizeof(block));
          block_len = 0;
        }
        size_t bw = B3_BLOCK_LEN - block_len;
        size_t bt = (take < bw) ? take : bw;
        memcpy(block + block_len, data, bt);
        block_len = (uint8_t)(block_len + bt);
        data += bt;
        take -= bt;
        len -= bt;
      }
    }
  }

  void finalize(uint8_t out[32]) const {
    B3Output o = chunk_output();
    uint8_t remaining = cv_stack_len;
    while (remaining > 0) {
      remaining--;
      uint32_t cv[8];
      o.chaining_value(cv);
      o = parent_output(cv_stack[remaining], cv);
    }
    o.root_digest(out);
  }
};

static inline void to_hex(const uint8_t *in, size_t n, char *out) {
  static const char h[] = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) {
    out[i * 2] = h[(in[i] >> 4) & 0xF];
    out[i * 2 + 1] = h[in[i] & 0xF];
  }
  out[n * 2] = '\0';
}

} /* namespace fpm_b3 */

#endif /* FREEARC_FPM_COMMON_B3_H */

