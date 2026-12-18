// cls-xtool - base implementation (I/O, hashes, crypto, platform helpers).
#include "xtool_base.hpp"

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <new>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <dirent.h>
#  include <dlfcn.h>
#  include <sys/stat.h>
#  include <unistd.h>
#  include <limits.h>
#endif

// xxHash v0.8.2, header-only inline implementation for this TU.
#define XXH_INLINE_ALL
#include "xxhash.h"

#include "zlib.h"

namespace xtool {

// ---------------- ClsIO ----------------
bool ClsIO::read_chunk(std::vector<uint8_t>& out, uint32_t want, int& err, bool& eof) {
  err = 0;
  eof = false;
  out.clear();
  if (want == 0) return true;
  out.reserve(want);
  while (out.size() < want) {
    size_t remain = (size_t)want - out.size();
    int req = (int)std::min<size_t>(remain, 1u << 20);
    size_t old = out.size();
    out.resize(old + (size_t)req);
    int r = cb_(inst_, CLS_PARTIAL_READ, out.data() + old, req);
    if (r < 0) {
      out.resize(old);
      err = r;
      return false;
    }
    if (r == 0) {
      out.resize(old);
      eof = true;
      return true;
    }
    out.resize(old + (size_t)r);
  }
  return true;
}

void ClsIO::write_all(const uint8_t* data, size_t len) {
  size_t pos = 0;
  while (pos < len) {
    int chunk = (int)std::min<size_t>(len - pos, 1u << 20);
    int r = cb_(inst_, CLS_FULL_WRITE, const_cast<uint8_t*>(data + pos), chunk);
    if (r < 0) fail(r);
    if (r != chunk) fail(CLS_ERROR_WRITE);
    pos += (size_t)chunk;
  }
}

// ---------------- hashes ----------------
void hash_xxh3_128(const uint8_t* data, size_t len, uint8_t out[16]) {
  XXH128_hash_t h = XXH3_128bits(data, len);
  st64(out, h.low64);
  st64(out + 8, h.high64);
}
uint64_t hash_xxh64(const uint8_t* data, size_t len, uint64_t seed) {
  return (uint64_t)XXH64(data, len, (XXH64_hash_t)seed);
}
uint32_t crc32_calc(const uint8_t* data, size_t len, uint32_t seed) {
  uLong c = crc32(0L, Z_NULL, 0);
  if (seed) c = crc32(c, Z_NULL, 0) ^ 0; // CRC-32 is seeded through crc32() API via init value:
  // zlib's crc32() accepts an initial CRC directly.
  c = (uLong)seed;
  size_t pos = 0;
  while (pos < len) {
    uInt n = (uInt)std::min<size_t>(len - pos, 1u << 30);
    c = crc32(c, data + pos, n);
    pos += n;
  }
  return (uint32_t)c;
}
uint32_t adler32_calc(const uint8_t* data, size_t len) {
  uLong a = adler32(0L, Z_NULL, 0);
  size_t pos = 0;
  while (pos < len) {
    uInt n = (uInt)std::min<size_t>(len - pos, 1u << 30);
    a = adler32(a, data + pos, n);
    pos += n;
  }
  return (uint32_t)a;
}

// ---------------- SHA-1 / MD5 (self-contained) ----------------
namespace {
inline uint32_t rol32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
inline uint32_t ror32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
inline uint32_t ld32le(const uint8_t* p) { return ld32(p); }
inline void st32be(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
inline void st32le(uint8_t* p, uint32_t v) { st32(p, v); }
inline void st64le(uint8_t* p, uint64_t v) { st64(p, v); }
} // namespace

bool sha1_calc(const uint8_t* data, size_t len, uint8_t out[20]) {
  uint32_t h0 = 0x67452301, h1 = 0xEFCDAB89, h2 = 0x98BADCFE, h3 = 0x10325476, h4 = 0xC3D2E1F0;
  std::vector<uint8_t> msg(data, data + len);
  uint64_t bits = (uint64_t)len * 8;
  msg.push_back(0x80);
  while ((msg.size() % 64) != 56) msg.push_back(0);
  uint8_t lb[8];
  for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (56 - 8 * i));
  msg.insert(msg.end(), lb, lb + 8);
  for (size_t off = 0; off < msg.size(); off += 64) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) w[i] = bd32(&msg[off + i * 4]);
    for (int i = 16; i < 80; i++) w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
    for (int i = 0; i < 80; i++) {
      uint32_t f, k;
      if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999; }
      else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
      else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
      else { f = b ^ c ^ d; k = 0xCA62C1D6; }
      uint32_t t = rol32(a, 5) + f + e + k + w[i];
      e = d; d = c; c = rol32(b, 30); b = a; a = t;
    }
    h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
  }
  st32be(out, h0); st32be(out + 4, h1); st32be(out + 8, h2); st32be(out + 12, h3); st32be(out + 16, h4);
  return true;
}

void md5_calc(const uint8_t* data, size_t len, uint8_t out[16]) {
  static const uint32_t K[64] = {
    0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
    0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
    0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
    0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
    0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
    0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
    0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
    0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391};
  static const int S[64] = {7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
                            5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
                            4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
                            6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21};
  uint32_t a0 = 0x67452301, b0 = 0xefcdab89, c0 = 0x98badcfe, d0 = 0x10325476;
  std::vector<uint8_t> msg(data, data + len);
  uint64_t bits = (uint64_t)len * 8;
  msg.push_back(0x80);
  while ((msg.size() % 64) != 56) msg.push_back(0);
  uint8_t lb[8];
  for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (8 * i));
  msg.insert(msg.end(), lb, lb + 8);
  for (size_t off = 0; off < msg.size(); off += 64) {
    uint32_t M[16];
    for (int i = 0; i < 16; i++) M[i] = ld32le(&msg[off + i * 4]);
    uint32_t A = a0, B = b0, C = c0, D = d0;
    for (int i = 0; i < 64; i++) {
      uint32_t F; int g;
      if (i < 16) { F = (B & C) | ((~B) & D); g = i; }
      else if (i < 32) { F = (D & B) | ((~D) & C); g = (5 * i + 1) % 16; }
      else if (i < 48) { F = B ^ C ^ D; g = (3 * i + 5) % 16; }
      else { F = C ^ (B | (~D)); g = (7 * i) % 16; }
      uint32_t tmp = D;
      D = C; C = B;
      B = B + rol32(A + F + K[i] + M[g], S[i]);
      A = tmp;
    }
    a0 += A; b0 += B; c0 += C; d0 += D;
  }
  st32le(out, a0); st32le(out + 4, b0); st32le(out + 8, c0); st32le(out + 12, d0);
}

// ---------------- crypto ----------------
void xor_apply(uint8_t* data, size_t len, const uint8_t* key, size_t keylen) {
  if (!keylen) return;
  for (size_t i = 0; i < len; i++) data[i] ^= key[i % keylen];
}

void rc4_apply(uint8_t* data, size_t len, const uint8_t* key, size_t keylen) {
  if (!keylen) return;
  uint8_t S[256];
  for (int i = 0; i < 256; i++) S[i] = (uint8_t)i;
  uint8_t j = 0;
  for (size_t i = 0; i < 256; i++) {
    j = (uint8_t)(j + S[i] + key[i % keylen]);
    std::swap(S[i], S[j]);
  }
  uint8_t i = 0;
  j = 0;
  for (size_t n = 0; n < len; n++) {
    i = (uint8_t)(i + 1);
    j = (uint8_t)(j + S[i]);
    std::swap(S[i], S[j]);
    data[n] ^= S[(uint8_t)(S[i] + S[j])];
  }
}

namespace {
// AES (FIPS-197) ECB/CBC/CTR, 128/192/256-bit keys.
const uint8_t kSbox[256] = {
  0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
  0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
  0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
  0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
  0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
  0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
  0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
  0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
  0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
  0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
  0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
  0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
  0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
  0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
  0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
  0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16};
const uint8_t kInvSbox[256] = {
  0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
  0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
  0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
  0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
  0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
  0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
  0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
  0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
  0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
  0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
  0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
  0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
  0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
  0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
  0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
  0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d};
inline uint8_t xtime(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }
inline uint8_t gmul(uint8_t a, uint8_t b) {
  uint8_t p = 0;
  for (int i = 0; i < 8; i++) {
    if (b & 1) p ^= a;
    a = xtime(a);
    b >>= 1;
  }
  return p;
}
struct AesKey {
  int nr = 0;
  uint8_t rk[240];
  bool expand(const uint8_t* key, size_t keylen) {
    int nk;
    if (keylen == 16) nk = 4;
    else if (keylen == 24) nk = 6;
    else if (keylen == 32) nk = 8;
    else return false;
    nr = nk + 6;
    memcpy(rk, key, keylen);
    int total = 4 * (nr + 1);
    uint8_t rcon = 1;
    for (int i = nk; i < total; i++) {
      uint8_t t[4];
      memcpy(t, &rk[(i - 1) * 4], 4);
      if (i % nk == 0) {
        uint8_t tmp = t[0];
        t[0] = kSbox[t[1]] ^ rcon; t[1] = kSbox[t[2]]; t[2] = kSbox[t[3]]; t[3] = kSbox[tmp];
        rcon = xtime(rcon);
      } else if (nk > 6 && i % nk == 4) {
        for (int j = 0; j < 4; j++) t[j] = kSbox[t[j]];
      }
      for (int j = 0; j < 4; j++) rk[i * 4 + j] = rk[(i - nk) * 4 + j] ^ t[j];
    }
    return true;
  }
  void add_round_key(uint8_t s[16], int round) const {
    for (int i = 0; i < 16; i++) s[i] ^= rk[round * 16 + i];
  }
  void encrypt_block(uint8_t s[16]) const {
    add_round_key(s, 0);
    for (int r = 1; r <= nr; r++) {
      // SubBytes
      for (int i = 0; i < 16; i++) s[i] = kSbox[s[i]];
      // ShiftRows (column-major state)
      uint8_t t;
      t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
      t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
      t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;
      // MixColumns
      if (r < nr) {
        for (int c = 0; c < 4; c++) {
          uint8_t* col = s + c * 4;
          uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
          uint8_t x = a0 ^ a1 ^ a2 ^ a3;
          col[0] ^= x ^ xtime(a0 ^ a1);
          col[1] ^= x ^ xtime(a1 ^ a2);
          col[2] ^= x ^ xtime(a2 ^ a3);
          col[3] ^= x ^ xtime(a3 ^ a0);
        }
      }
      add_round_key(s, r);
    }
  }
  void decrypt_block(uint8_t s[16]) const {
    add_round_key(s, nr);
    for (int r = nr - 1; r >= 0; r--) {
      // InvShiftRows
      uint8_t t;
      t = s[13]; s[13] = s[9]; s[9] = s[5]; s[5] = s[1]; s[1] = t;
      t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
      t = s[3]; s[3] = s[7]; s[7] = s[11]; s[11] = s[15]; s[15] = t;
      // InvSubBytes
      for (int i = 0; i < 16; i++) s[i] = kInvSbox[s[i]];
      add_round_key(s, r);
      // InvMixColumns
      if (r > 0) {
        for (int c = 0; c < 4; c++) {
          uint8_t* col = s + c * 4;
          uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
          col[0] = gmul(a0,14) ^ gmul(a1,11) ^ gmul(a2,13) ^ gmul(a3,9);
          col[1] = gmul(a0,9) ^ gmul(a1,14) ^ gmul(a2,11) ^ gmul(a3,13);
          col[2] = gmul(a0,13) ^ gmul(a1,9) ^ gmul(a2,14) ^ gmul(a3,11);
          col[3] = gmul(a0,11) ^ gmul(a1,13) ^ gmul(a2,9) ^ gmul(a3,14);
        }
      }
    }
  }
};
} // namespace

bool aes_apply(uint8_t* data, size_t len, const uint8_t* key, size_t keylen,
               const uint8_t* iv, size_t ivlen, int mode, bool decrypt) {
  AesKey ak;
  if (!ak.expand(key, keylen)) return false;
  if (mode == 0) { // ECB
    if (len % 16 != 0) return false;
    for (size_t off = 0; off < len; off += 16) {
      if (decrypt) ak.decrypt_block(data + off);
      else ak.encrypt_block(data + off);
    }
    return true;
  }
  if (mode == 1) { // CBC
    if (len % 16 != 0 || ivlen != 16 || !iv) return false;
    uint8_t prev[16];
    memcpy(prev, iv, 16);
    for (size_t off = 0; off < len; off += 16) {
      uint8_t cur[16];
      memcpy(cur, data + off, 16);
      if (decrypt) {
        ak.decrypt_block(cur);
        for (int i = 0; i < 16; i++) cur[i] ^= prev[i];
        memcpy(prev, data + off, 16);
      } else {
        for (int i = 0; i < 16; i++) cur[i] ^= prev[i];
        ak.encrypt_block(cur);
        memcpy(prev, cur, 16);
      }
      memcpy(data + off, cur, 16);
    }
    return true;
  }
  if (mode == 2) { // CTR (big-endian 128-bit counter)
    if (ivlen != 16 || !iv) return false;
    uint8_t ctr[16];
    memcpy(ctr, iv, 16);
    size_t off = 0;
    while (off < len) {
      uint8_t ks[16];
      memcpy(ks, ctr, 16);
      ak.encrypt_block(ks);
      size_t n = std::min<size_t>(16, len - off);
      for (size_t i = 0; i < n; i++) data[off + i] ^= ks[i];
      off += n;
      for (int i = 15; i >= 0; i--) {
        if (++ctr[i] != 0) break;
      }
    }
    return true;
  }
  return false;
}

// ---------------- string / path helpers ----------------
std::string to_lower(std::string s) {
  for (char& c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}
std::string trim_str(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}
bool iequals(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); i++)
    if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i])) return false;
  return true;
}
bool starts_with_ci(const std::string& s, const std::string& prefix) {
  if (s.size() < prefix.size()) return false;
  for (size_t i = 0; i < prefix.size(); i++)
    if (std::tolower((unsigned char)s[i]) != std::tolower((unsigned char)prefix[i])) return false;
  return true;
}
bool hex_decode(const std::string& s, std::vector<uint8_t>& out, bool allow_prefix) {
  size_t pos = 0;
  if (allow_prefix) {
    if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) pos = 2;
    else if (!s.empty() && (s[0] == '$' || s[0] == '#')) pos = 1;
  }
  if ((s.size() - pos) == 0 || ((s.size() - pos) & 1)) return false;
  out.clear();
  for (; pos < s.size(); pos += 2) {
    int hi, lo;
    char a = s[pos], b = s[pos + 1];
    if (a >= '0' && a <= '9') hi = a - '0';
    else if (a >= 'a' && a <= 'f') hi = a - 'a' + 10;
    else if (a >= 'A' && a <= 'F') hi = a - 'A' + 10;
    else return false;
    if (b >= '0' && b <= '9') lo = b - '0';
    else if (b >= 'a' && b <= 'f') lo = b - 'a' + 10;
    else if (b >= 'A' && b <= 'F') lo = b - 'A' + 10;
    else return false;
    out.push_back((uint8_t)((hi << 4) | lo));
  }
  return true;
}
bool parse_u32(const std::string& s, uint32_t& out) {
  if (s.empty()) return false;
  uint64_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + (uint64_t)(c - '0');
    if (v > 0xFFFFFFFFull) return false;
  }
  out = (uint32_t)v;
  return true;
}
bool parse_size_arg(const std::string& s, uint32_t& out) {
  std::string t = trim_str(s);
  if (t.empty()) return false;
  uint64_t mult = 1;
  char last = (char)std::tolower((unsigned char)t.back());
  if (last == 'k') { mult = 1024ull; t.pop_back(); }
  else if (last == 'm') { mult = 1024ull * 1024ull; t.pop_back(); }
  else if (last == 'g') { mult = 1024ull * 1024ull * 1024ull; t.pop_back(); }
  uint32_t base;
  if (!parse_u32(t, base)) return false;
  uint64_t v = (uint64_t)base * mult;
  if (v > 0xFFFFFFFFull) return false;
  out = (uint32_t)v;
  return true;
}

#ifdef _WIN32
std::wstring utf8_to_wide(const std::string& s) {
  if (s.empty()) return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0);
  if (n <= 0) n = MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w;
  w.resize((size_t)n);
  if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
  return w;
}
std::wstring utf8_to_wide(const char* s) { return utf8_to_wide(std::string(s ? s : "")); }
std::string wide_to_utf8(const wchar_t* s) {
  if (!s || !*s) return std::string();
  int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
  if (n <= 0) return std::string();
  std::string out;
  out.resize((size_t)n - 1);
  WideCharToMultiByte(CP_UTF8, 0, s, -1, &out[0], n - 1, nullptr, nullptr);
  return out;
}
std::string wide_to_utf8(const char16_t* s) {
  if (!s) return std::string();
  size_t len = 0;
  while (len < 256 && s[len]) len++;
  std::wstring w(len, L' ');
  for (size_t i = 0; i < len; i++) w[i] = (wchar_t)s[i];
  return wide_to_utf8(w.c_str());
}
#endif

bool file_exists(const std::string& path) {
  if (path.empty()) return false;
#ifdef _WIN32
  DWORD a = GetFileAttributesW(utf8_to_wide(path).c_str());
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
#else
  struct stat st;
  return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
#endif
}
bool dir_exists(const std::string& path) {
  if (path.empty()) return false;
#ifdef _WIN32
  DWORD a = GetFileAttributesW(utf8_to_wide(path).c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
  struct stat st;
  return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}
std::string path_dirname(const std::string& path) {
  size_t p = path.find_last_of("/\\");
  if (p == std::string::npos) return ".";
  if (p == 0) return path.substr(0, 1);
  return path.substr(0, p);
}
std::string path_basename(const std::string& path) {
  size_t p = path.find_last_of("/\\");
  return p == std::string::npos ? path : path.substr(p + 1);
}
std::string path_stem(const std::string& path) {
  std::string b = path_basename(path);
  size_t p = b.find_last_of('.');
  return (p == std::string::npos || p == 0) ? b : b.substr(0, p);
}
std::string path_join(const std::string& a, const std::string& b) {
  if (a.empty()) return b;
  if (b.empty()) return a;
  char last = a.back();
  if (last == '/' || last == '\\') return a + b;
  return a + "/" + b;
}
bool read_file_bytes(const std::string& path, std::vector<uint8_t>& out) {
  out.clear();
#ifdef _WIN32
  FILE* f = _wfopen(utf8_to_wide(path).c_str(), L"rb");
#else
  FILE* f = fopen(path.c_str(), "rb");
#endif
  if (!f) return false;
  uint8_t buf[65536];
  for (;;) {
    size_t n = fread(buf, 1, sizeof(buf), f);
    if (n > 0) out.insert(out.end(), buf, buf + n);
    if (n < sizeof(buf)) break;
  }
  fclose(f);
  return true;
}
std::vector<std::string> list_directory(const std::string& dir) {
  std::vector<std::string> res;
#ifdef _WIN32
  std::wstring pat = utf8_to_wide(path_join(dir, "*"));
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pat.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return res;
  do {
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
      std::string name = wide_to_utf8(fd.cFileName);
      if (name != "." && name != "..") res.push_back(path_join(dir, name));
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
#else
  DIR* d = opendir(dir.c_str());
  if (!d) return res;
  struct dirent* e;
  while ((e = readdir(d)) != nullptr) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    std::string p = path_join(dir, e->d_name);
    struct stat st;
    if (stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode)) res.push_back(p);
  }
  closedir(d);
#endif
  std::sort(res.begin(), res.end());
  return res;
}
std::string current_dir() {
#ifdef _WIN32
  wchar_t wbuf[4096];
  DWORD n = GetCurrentDirectoryW(4096, wbuf);
  if (n == 0 || n >= 4096) return ".";
  return wide_to_utf8(wbuf);
#else
  char buf[4096];
  if (getcwd(buf, sizeof(buf))) return std::string(buf);
  return ".";
#endif
}
std::string exe_dir() {
#ifdef _WIN32
  wchar_t buf[4096];
  DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
  if (n == 0 || n >= 4096) return ".";
  return path_dirname(wide_to_utf8(buf));
#else
  char buf[4096];
  ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n <= 0) return ".";
  buf[n] = 0;
  return path_dirname(std::string(buf));
#endif
}
// Defined in cls-xtool.cpp
std::string cls_module_dir();

std::vector<std::string> default_plugin_dirs(const Options& opt, bool include_cwd) {
  std::vector<std::string> dirs;
  auto add = [&](const std::string& d) {
    if (d.empty()) return;
    for (const auto& e : dirs)
      if (e == d) return;
    if (dir_exists(d)) dirs.push_back(d);
  };
  for (const auto& d : opt.plugin_dirs) add(d);
  add(cls_module_dir());
  add(exe_dir());
  if (include_cwd) add(current_dir());
  return dirs;
}

void* load_dynamic_library(const std::string& path) {
#ifdef _WIN32
  return (void*)LoadLibraryW(utf8_to_wide(path).c_str());
#else
  return dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
}
void* lib_symbol(void* handle, const char* name) {
  if (!handle) return nullptr;
#ifdef _WIN32
  return (void*)GetProcAddress((HMODULE)handle, name);
#else
  return dlsym(handle, name);
#endif
}
void close_dynamic_library(void* handle) {
  if (!handle) return;
#ifdef _WIN32
  FreeLibrary((HMODULE)handle);
#else
  dlclose(handle);
#endif
}

// ---------------- option parsing ----------------
namespace {
std::vector<std::string> split_param_tokens(const std::string& s) {
  std::vector<std::string> toks;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && (s[i] == ':' || s[i] == ',' || s[i] == ' ' || s[i] == '\t' || s[i] == ';')) i++;
    if (i >= s.size()) break;
    size_t start = i;
    while (i < s.size()) {
      char c = s[i];
      if (c == ' ' || c == '\t' || c == ',' || c == ';') break;
      if (c == ':') {
        std::string low = to_lower(s.substr(start, i - start));
        bool pathopt = low.rfind("oodle=", 0) == 0 || low.rfind("plugins=", 0) == 0 ||
                       low.rfind("ini=", 0) == 0 || low.rfind("db=", 0) == 0;
        if (pathopt && i + 1 < s.size() && (s[i + 1] == '\\' || s[i + 1] == '/')) {
          i++;
          continue;
        }
        break;
      }
      i++;
    }
    toks.push_back(s.substr(start, i - start));
    if (i < s.size()) i++;
  }
  return toks;
}

bool parse_dec_int(const std::string& s, long lo, long hi, long& out) {
  if (s.empty()) return false;
  std::string t = trim_str(s);
  if (t.empty()) return false;
  char* end = nullptr;
  errno = 0;
  long v = strtol(t.c_str(), &end, 10);
  if (errno != 0 || !end || *end != 0 || v < lo || v > hi) return false;
  out = v;
  return true;
}

bool parse_double_arg(const std::string& s, double& out) {
  std::string t = trim_str(s);
  if (t.empty()) return false;
  bool pct = false;
  if (t.back() == '%') { pct = true; t.pop_back(); }
  if (t.empty()) return false;
  char* end = nullptr;
  errno = 0;
  double v = strtod(t.c_str(), &end);
  if (errno != 0 || !end || *end != 0) return false;
  if (pct) v /= 100.0;
  else if (v > 1.0) v /= 100.0;
  if (!(v >= 0.0 && v <= 1.0)) return false;
  out = v;
  return true;
}

bool add_selected_builtin(const std::string& raw_name, Options& opt) {
  std::string n = to_lower(trim_str(raw_name));
  if (n.empty()) return false;
  // DEFLATE family
  if (n == "zlib" || n == "deflate" || n == "preflate" || n == "reflate" ||
      n == "rawdeflate" || n == "preflate_def" || n == "reflate_def") {
    opt.selected_builtins.insert("deflate");
    return true;
  }
  if (n == "gzip") { opt.selected_builtins.insert("gzip"); return true; }
  if (n == "png") { opt.selected_builtins.insert("png"); return true; }
  if (n == "lz4" || n == "lz4hc" || n == "lz4f") { opt.selected_builtins.insert("lz4"); return true; }
  if (n == "zstd") { opt.selected_builtins.insert("zstd"); return true; }
  if (n == "lzo" || n == "lzo1x") { opt.selected_builtins.insert("lzo"); return true; }
  if (n == "lzo2a") { opt.selected_builtins.insert("lzo2a"); return true; }
  if (n == "lzo1c") { opt.selected_builtins.insert("lzo1c"); return true; }
  if (n == "gdeflate") { opt.selected_builtins.insert("gdeflate"); return true; }
  if (n == "oodle" || n == "lzna" || n == "kraken" || n == "mermaid" || n == "selkie" ||
      n == "hydra" || n == "leviathan") {
    opt.selected_builtins.insert("oodle");
    opt.oodle_explicit = true;
    return true;
  }
  if (n == "unravel") { opt.selected_builtins.insert("unravel"); return true; }
  if (n == "crilayla") { opt.selected_builtins.insert("crilayla"); return true; }
  if (n == "lz4dunia") { opt.selected_builtins.insert("lz4dunia"); return true; }
  // Built-in parsers
  if (n == "skyrim" || n == "bethesda") n = "bsa";
  else if (n == "spiderman") n = "spidey";
  else if (n == "unreal") { opt.parsers.insert("ue3"); opt.parsers.insert("ue4"); return true; }
  if (n == "unity" || n == "ue3" || n == "ue4" || n == "bsa" || n == "hitman3" ||
      n == "sr22" || n == "spidey" || n == "hpk" || n == "anvil" ||
      n == "daysgone" || n == "kakt" || n == "madness") {
    opt.parsers.insert(n);
    if (n == "anvil" || n == "daysgone" || n == "kakt" || n == "madness") opt.oodle_explicit = true;
    return true;
  }
  return false;
}
} // namespace

int parse_options(const std::string& param_str, Options& opt) {
  opt.param_string = param_str;
  std::vector<std::string> toks = split_param_tokens(param_str);
  bool explicit_names = false;
  for (const std::string& raw : toks) {
    if (raw.empty()) continue;
    std::string work = raw;
    if (work[0] == '-') work = work.substr(1);
    if (work.empty()) continue;
    opt.raw_tokens.push_back(work);
    std::string low = to_lower(work);
    size_t eq = low.find('=');
    if (eq != std::string::npos) {
      std::string key = trim_str(low.substr(0, eq));
      std::string val = work.substr(eq + 1);
      std::string lval = to_lower(trim_str(val));
      if (key == "m" || key == "codecs" || key == "codec") {
        std::string v = trim_str(val);
        size_t p = 0;
        while (p <= v.size()) {
          size_t q = v.find_first_of("+, ", p);
          if (q == std::string::npos) q = v.size();
          std::string nm = trim_str(v.substr(p, q - p));
          if (!nm.empty()) {
            if (add_selected_builtin(nm, opt)) explicit_names = true;
            else { opt.selected_names.push_back(nm); explicit_names = true; }
          }
          if (q == v.size()) break;
          p = q + 1;
        }
      } else if (key == "d" || key == "depth") {
        long v;
        if (!parse_dec_int(val, 1, 8, v)) return 0;
        opt.depth = (int)v;
      } else if (key == "b" || key == "c" || key == "s") {
        uint32_t sz;
        if (!parse_size_arg(lval, sz) || sz < kMinChunkSize || sz > kMaxChunkSize) return 0;
        opt.chunk_size = sz;
      } else if (key == "df") {
        double d;
        if (!parse_double_arg(val, d)) return 0;
        opt.diff_tolerance = d;
      } else if (key == "pl") {
        long v;
        if (!parse_dec_int(val, 1, 19, v)) return 0;
        opt.patch_level = (int)v;
      } else if (key == "t" || key == "threads") {
        long v;
        if (!parse_dec_int(val, 1, 64, v)) return 0;
        opt.threads = (int)v;
      } else if (key == "oodle") {
        if (val.empty()) return 0;
        opt.oodle_path = val;
      } else if (key == "plugins") {
        if (val.empty()) return 0;
        opt.plugin_dirs.push_back(val);
      } else if (key == "ini") {
        if (val.empty()) return 0;
        opt.ini_paths.push_back(val);
      } else if (key == "db") {
        if (val.empty()) return 0;
        opt.db_paths.push_back(val);
      } else if (key == "k" || key == "key") {
        std::vector<uint8_t> k;
        if (!hex_decode(val, k, true) || k.empty()) return 0;
        if (k.size() != 16 && k.size() != 24 && k.size() != 32) return 0;
        opt.has_ue4_key = true;
        opt.ue4_key = std::move(k);
      } else if (key == "dd" || key == "dedup") {
        if (lval.empty() || lval == "1" || lval == "true" || lval == "yes" || lval == "on") opt.dedup = true;
        else if (lval == "0" || lval == "false" || lval == "no" || lval == "off") opt.dedup = false;
        else return 0;
      } else if (key == "xor" || key == "rc4") {
        if (val.empty()) return 0;
        opt.crypto_specs.push_back(key + ":" + val);
        explicit_names = true;
      } else if (key == "aes") {
        if (val.empty()) return 0;
        // aes=KEY[/IV[/MODE]] or aes=KEY-IV-MODE (FreeArc treats '/' as a
        // method-group separator, so '-' or '.' are accepted as well).
        std::string spec = "aes";
        size_t p = 0;
        int parts = 0;
        while (p <= val.size() && parts < 3) {
          size_t q = val.find_first_of("/-.", p);
          if (q == std::string::npos) q = val.size();
          std::string seg = val.substr(p, q - p);
          if (!seg.empty()) { spec += ":" + seg; parts++; }
          if (q == val.size()) break;
          p = q + 1;
        }
        if (parts == 0) return 0;
        opt.crypto_specs.push_back(spec);
        explicit_names = true;
      } else {
        return 0;
      }
      continue;
    }
    // bare tokens
    if (low == "dd" || low == "dedup") {
      opt.dedup = true;
    } else if (add_selected_builtin(low, opt)) {
      explicit_names = true;
    } else {
      // May be an .ini basename, stream Name, or external plugin codec.
      opt.selected_names.push_back(work);
      explicit_names = true;
    }
  }
  opt.default_set = !explicit_names;
  opt.any_bare = !opt.selected_names.empty();
  return 1;
}

} // namespace xtool
