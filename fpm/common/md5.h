/*
 * fpm/common/md5.h - Self-contained RFC 1321 MD5 helper for FPM plugins
 *
 * Header-only, zero external dependencies, endian-safe, thread-safe per instance.
 */
#ifndef FPM_COMMON_MD5_H
#define FPM_COMMON_MD5_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace fpm_md5 {

static inline uint32_t rotl32(uint32_t x, unsigned n) {
  return (x << n) | (x >> (32u - n));
}

static inline uint32_t load_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline void store_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}

class Md5Hasher {
public:
  Md5Hasher() { reset(); }

  void reset() {
    state_[0] = 0x67452301u;
    state_[1] = 0xefcdab89u;
    state_[2] = 0x98badcfeu;
    state_[3] = 0x10325476u;
    bits_ = 0;
    buf_len_ = 0;
  }

  void update(const uint8_t *data, size_t len) {
    if (!data || len == 0)
      return;
    bits_ += (uint64_t)len * 8u;
    if (buf_len_ > 0) {
      size_t take = 64u - buf_len_;
      if (len < take)
        take = len;
      memcpy(buf_ + buf_len_, data, take);
      buf_len_ += take;
      data += take;
      len -= take;
      if (buf_len_ == 64u) {
        compress(buf_);
        buf_len_ = 0;
      }
    }
    while (len >= 64u) {
      compress(data);
      data += 64u;
      len -= 64u;
    }
    if (len > 0) {
      memcpy(buf_, data, len);
      buf_len_ = len;
    }
  }

  void finalize(uint8_t out[16]) {
    uint8_t pad[64];
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80u;
    uint64_t total_bits = bits_;
    size_t pad_len = (buf_len_ < 56u) ? (56u - buf_len_) : (120u - buf_len_);
    update(pad, pad_len);
    uint8_t len_bytes[8];
    store_le32(len_bytes, (uint32_t)(total_bits & 0xffffffffu));
    store_le32(len_bytes + 4, (uint32_t)(total_bits >> 32));
    update(len_bytes, 8u);
    for (size_t i = 0; i < 4; i++)
      store_le32(out + i * 4, state_[i]);
  }

private:
  uint32_t state_[4];
  uint64_t bits_;
  uint8_t buf_[64];
  size_t buf_len_;

  void compress(const uint8_t block[64]) {
    static const uint32_t K[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu,
        0x4787c62au, 0xa8304613u, 0xfd469501u, 0x698098d8u, 0x8b44f7afu,
        0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu,
        0x49b40821u, 0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
        0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u, 0x21e1cde6u,
        0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u,
        0x676f02d9u, 0x8d2a4c8au, 0xfffa3942u, 0x8771f681u, 0x6d9d6122u,
        0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
        0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u,
        0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u, 0xf4292244u, 0x432aff97u,
        0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du,
        0x85845dd1u, 0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
        0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};
    static const uint8_t S[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};

    uint32_t m[16];
    for (size_t i = 0; i < 16; i++)
      m[i] = load_le32(block + i * 4);

    uint32_t a = state_[0];
    uint32_t b = state_[1];
    uint32_t c = state_[2];
    uint32_t d = state_[3];

    for (unsigned i = 0; i < 64u; i++) {
      uint32_t f, g;
      if (i < 16u) {
        f = (b & c) | ((~b) & d);
        g = i;
      } else if (i < 32u) {
        f = (d & b) | ((~d) & c);
        g = (5u * i + 1u) & 15u;
      } else if (i < 48u) {
        f = b ^ c ^ d;
        g = (3u * i + 5u) & 15u;
      } else {
        f = c ^ (b | (~d));
        g = (7u * i) & 15u;
      }
      uint32_t tmp = d;
      d = c;
      c = b;
      b = b + rotl32(a + f + K[i] + m[g], S[i]);
      a = tmp;
    }

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
  }
};

} /* namespace fpm_md5 */

#endif /* FPM_COMMON_MD5_H */

