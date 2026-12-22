/*
 * cls-balz.cpp - Native 64-bit CLS v0.11 plugin for BALZ v1.20 (ROLZ + CM)
 *
 * Core algorithm based on balz.cpp v1.20 (Public Domain) by Ilya Muravyov.
 * Adapted for FreeArc-c:
 *   - Zero global mutable state (per-call heap BalzState -> CLS_THREAD_SAFE = 1)
 *   - Strict-aliasing & unaligned-access safe LE helpers (x86_64 <-> ARM64 parity)
 *   - Hardened bounds & EOF checks in range decoder and match copy
 *   - Hardened BLZ1 v1 framing with dual CRC-32 verified BEFORE decoding,
 *     256 KiB bounded reads, automatic REC_RAW fallback, exact -9 propagation.
 *
 * Stream format (BLZ1 v1):
 *   Stream Header (12 bytes):
 *     "BLZ1" (4) | version=1 (1) | flags=0 (1) | reserved=0 (2) | hdr_crc32 (4 LE)
 *   Records (20-byte header):
 *     kind (1): 0x00=RAW, 0x01=BALZ, 0xFF=END
 *     reserved (3): 0
 *     raw_len (4 LE), pay_len (4 LE), raw_crc32 (4 LE), pay_crc32 (4 LE)
 *   REC_BALZ payload:
 *     sub_flags (1: bit0=max, bit1=e8e9) | reserved (1: 0) | balz_stream[...]
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include "cls.h"

#ifdef _WIN32
#define CLS_EXPORT extern "C" __declspec(dllexport)
#else
#define CLS_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

constexpr uint8_t kMagic[4] = {'B', 'L', 'Z', '1'};
constexpr uint8_t kFormatVersion = 1u;
constexpr size_t kStreamHdrSize = 12u;
constexpr size_t kRecHdrSize = 20u;
constexpr uint8_t kRecRaw = 0x00u;
constexpr uint8_t kRecBalz = 0x01u;
constexpr uint8_t kRecEnd = 0xFFu;

constexpr uint8_t kFlagMax = 0x01u;
constexpr uint8_t kFlagE8E9 = 0x02u;

constexpr int kTabBits = 7;
constexpr int kTabSize = 1 << kTabBits;
constexpr int kTabMask = kTabSize - 1;
constexpr int kMinMatch = 3;
constexpr int kMaxMatch = 255 + kMinMatch;
constexpr int kBufBits = 25;
constexpr uint32_t kBufSize = 1u << kBufBits;  /* 32 MiB */
constexpr uint32_t kBufMask = kBufSize - 1u;
constexpr uint8_t kBalzMagic = 0xBAu;

constexpr uint32_t kMinChunkSize = 64u * 1024u;
constexpr uint32_t kDefaultChunkSize = kBufSize;
constexpr uint32_t kMaxChunkSize = kBufSize;
constexpr uint32_t kMinMaxOut = 1u * 1024u * 1024u;
constexpr uint32_t kMaxMaxOut = 512u * 1024u * 1024u;
constexpr size_t kIoQuantum = 256u * 1024u;

struct BalzOpts {
  int max_mode;
  int e8e9;
  uint32_t block_size;
  uint32_t maxout;
  int verify;
};

static void init_default_opts(BalzOpts* o) {
  o->max_mode = 0;
  o->e8e9 = 1;
  o->block_size = kDefaultChunkSize;
  o->maxout = 256u * 1024u * 1024u;
  o->verify = 1;
}

static inline uint16_t ld16le(const uint8_t* p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t ld32le(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline int32_t ld32sle(const uint8_t* p) {
  uint32_t u = ld32le(p);
  int32_t s;
  memcpy(&s, &u, sizeof(s));
  return s;
}

static inline void st32le(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static inline void st32sle(uint8_t* p, int32_t v) {
  uint32_t u;
  memcpy(&u, &v, sizeof(u));
  st32le(p, u);
}

struct Crc32IeeeTable {
  uint32_t t[256];
  Crc32IeeeTable() {
    for (uint32_t i = 0; i < 256u; i++) {
      uint32_t c = i;
      for (int b = 0; b < 8; b++)
        c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
      t[i] = c;
    }
  }
};
static const Crc32IeeeTable kCrc32IeeeTable;

static uint32_t crc32_ieee_update(uint32_t crc, const uint8_t* data, size_t len) {
  uint32_t c = ~crc;
  for (size_t i = 0; i < len; i++)
    c = kCrc32IeeeTable.t[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
  return ~c;
}

struct Counter {
  uint16_t p1;
  uint16_t p2;

  void reset() {
    p1 = 1u << 15;
    p2 = 1u << 15;
  }

  inline uint32_t P() const { return (uint32_t)p1 + (uint32_t)p2; }
  inline void Update0() {
    p1 = (uint16_t)(p1 - (p1 >> 3));
    p2 = (uint16_t)(p2 - (p2 >> 6));
  }
  inline void Update1() {
    p1 = (uint16_t)(p1 + ((uint16_t)(p1 ^ 0xFFFFu) >> 3));
    p2 = (uint16_t)(p2 + ((uint16_t)(p2 ^ 0xFFFFu) >> 6));
  }
};

struct BalzState {
  Counter counter1[256][512];
  Counter counter2[256][kTabSize];
  uint32_t tab[65536][kTabSize];
  int cnt[65536];
  uint32_t tab_gen[65536];
  uint32_t cur_gen;
  uint32_t code;
  uint32_t low;
  uint32_t high;
  bool io_err;

  void init_once() {
    memset(tab_gen, 0, sizeof(tab_gen));
    cur_gen = 0u;
  }

  inline void touch_bucket(uint16_t c2) {
    if (tab_gen[c2] != cur_gen) {
      tab_gen[c2] = cur_gen;
      cnt[c2] = 0;
      tab[c2][0] = 0u;
    }
  }

  void reset_models() {
    for (int i = 0; i < 256; i++) {
      for (int j = 0; j < 512; j++) counter1[i][j].reset();
      for (int j = 0; j < kTabSize; j++) counter2[i][j].reset();
    }
    cur_gen++;
    if (cur_gen == 0u) {
      memset(tab_gen, 0, sizeof(tab_gen));
      cur_gen = 1u;
    }
    code = 0u;
    low = 0u;
    high = 0xFFFFFFFFu;
    io_err = false;
  }

  inline void encode_bit(int bit, Counter& counter, std::vector<uint8_t>& out) {
    const uint32_t mid =
        low + (uint32_t)(((uint64_t)(high - low) * ((uint64_t)counter.P() << 15)) >> 32);
    if (bit) {
      high = mid;
      counter.Update1();
    } else {
      low = mid + 1u;
      counter.Update0();
    }
    while ((low ^ high) < (1u << 24)) {
      out.push_back((uint8_t)(low >> 24));
      low <<= 8;
      high = (high << 8) | 0xFFu;
    }
  }

  inline void flush(std::vector<uint8_t>& out) {
    for (int i = 0; i < 4; i++) {
      out.push_back((uint8_t)(low >> 24));
      low <<= 8;
    }
  }

  inline bool init_decoder(const uint8_t* in, size_t in_len, size_t& pos) {
    if (in_len - pos < 4u) {
      io_err = true;
      return false;
    }
    code = 0u;
    for (int i = 0; i < 4; i++) code = (code << 8) | in[pos++];
    return true;
  }

  inline int decode_bit(Counter& counter, const uint8_t* in, size_t in_len,
                        size_t& pos) {
    const uint32_t mid =
        low + (uint32_t)(((uint64_t)(high - low) * ((uint64_t)counter.P() << 15)) >> 32);
    const int bit = (code <= mid) ? 1 : 0;
    if (bit) {
      high = mid;
      counter.Update1();
    } else {
      low = mid + 1u;
      counter.Update0();
    }
    while ((low ^ high) < (1u << 24)) {
      if (pos >= in_len) {
        io_err = true;
        return 0;
      }
      code = (code << 8) | in[pos++];
      low <<= 8;
      high = (high << 8) | 0xFFu;
    }
    return bit;
  }

  inline void encode_sym(int t, int c1, std::vector<uint8_t>& out) {
    int ctx = 1;
    while (ctx < 512) {
      const int bit = ((t & 256) != 0) ? 1 : 0;
      t += t;
      encode_bit(bit, counter1[c1][ctx], out);
      ctx += ctx + bit;
    }
  }

  inline void encode_idx(int x, int c2, std::vector<uint8_t>& out) {
    int ctx = 1;
    while (ctx < kTabSize) {
      const int bit = ((x & (kTabSize >> 1)) != 0) ? 1 : 0;
      x += x;
      encode_bit(bit, counter2[c2][ctx], out);
      ctx += ctx + bit;
    }
  }

  inline int decode_sym(int c1, const uint8_t* in, size_t in_len, size_t& pos) {
    int ctx = 1;
    while (ctx < 512) {
      ctx += ctx + decode_bit(counter1[c1][ctx], in, in_len, pos);
      if (io_err) return -1;
    }
    return ctx - 512;
  }

  inline int decode_idx(int c2, const uint8_t* in, size_t in_len, size_t& pos) {
    int ctx = 1;
    while (ctx < kTabSize) {
      ctx += ctx + decode_bit(counter2[c2][ctx], in, in_len, pos);
      if (io_err) return -1;
    }
    return ctx - kTabSize;
  }
};

template <bool FWD>
static void e8e9_transform(uint8_t* buf, int n) {
  if (n <= 8) return;
  const int end = n - 8;
  int p = 0;
  while (p < end && ld32le(buf + p) != 0x4550u) p++;
  while (p < end) {
    if ((buf[p++] & 254u) == 0xE8u) {
      if (p + 4 > n) break;
      int32_t addr = ld32sle(buf + p);
      if (FWD) {
        if ((int64_t)addr >= -(int64_t)p && (int64_t)addr < (int64_t)(n - p))
          addr = (int32_t)((int64_t)addr + p);
        else if (addr > 0 && addr < n)
          addr = (int32_t)((int64_t)addr - n);
      } else {
        if (addr < 0) {
          if ((int64_t)addr + p >= 0) addr = (int32_t)((int64_t)addr + n);
        } else if (addr < n) {
          addr = (int32_t)((int64_t)addr - p);
        }
      }
      st32sle(buf + p, addr);
      p += 4;
    }
  }
}

static inline uint32_t get_hash(const uint8_t* buf, int p, int n) {
  uint32_t v = 0u;
  if (p + 4 <= n) {
    v = ld32le(buf + p) & 0xFFFFFFu;
  } else {
    for (int k = 0; k < 3 && p + k < n; k++)
      v |= (uint32_t)buf[p + k] << (k * 8);
  }
  return (v * 2654435769u) & ~kBufMask;
}

static inline int get_pts(int len, int x) {
  return (len >= kMinMatch) ? ((len << kTabBits) - x)
                            : (((kMinMatch - 1) << kTabBits) - 8);
}

static int get_pts_at(const BalzState& st, const uint8_t* buf, int p, int n) {
  if (p < 2 || p >= n) return get_pts(kMinMatch - 1, kTabSize);
  const uint16_t c2 = ld16le(buf + p - 2);
  if (st.tab_gen[c2] != st.cur_gen) return get_pts(kMinMatch - 1, kTabSize);
  const uint32_t hash = get_hash(buf, p, n);
  int len = kMinMatch - 1;
  int idx = kTabSize;
  int max_match = std::min(n - p, kMaxMatch);

  for (int x = 0; x < kTabSize; x++) {
    const uint32_t d = st.tab[c2][(st.cnt[c2] - x) & kTabMask];
    if (!d) break;
    if ((d & ~kBufMask) != hash) continue;
    const int s = (int)(d & kBufMask);
    if (s >= n || s + len >= n || p + len >= n) continue;
    if (buf[s + len] != buf[p + len] || buf[s] != buf[p]) continue;
    int l = 0;
    while (++l < max_match) {
      if (buf[s + l] != buf[p + l]) break;
    }
    if (l > len) {
      idx = x;
      len = l;
      if (l == max_match) break;
    }
  }
  return get_pts(len, idx);
}

static bool balz_compress_chunk(const uint8_t* raw, size_t raw_len,
                                const BalzOpts& opts, BalzState& st,
                                std::vector<uint8_t>& work_buf,
                                std::vector<uint8_t>& out) {
  out.clear();
  if (raw_len == 0u || raw_len > kBufSize) return false;
  const int n = (int)raw_len;

  st.reset_models();

  const uint8_t* buf = raw;
  if (opts.e8e9) {
    work_buf.assign(raw, raw + raw_len);
    e8e9_transform<true>(work_buf.data(), n);
    buf = work_buf.data();
  }

  uint8_t sub_flags = (opts.max_mode ? kFlagMax : 0u) |
                      (opts.e8e9 ? kFlagE8E9 : 0u);
  out.push_back(sub_flags);
  out.push_back(0u);
  out.push_back(kBalzMagic);

  int best_idx[kMaxMatch + 1];
  memset(best_idx, 0, sizeof(best_idx));

  int p = 0;
  while (p < 2 && p < n) st.encode_sym(buf[p++], 0, out);

  while (p < n) {
    const uint16_t c2 = ld16le(buf + p - 2);
    st.touch_bucket(c2);
    const uint32_t hash = get_hash(buf, p, n);
    int len = kMinMatch - 1;
    int idx = kTabSize;
    int max_match = std::min(n - p, kMaxMatch);

    for (int x = 0; x < kTabSize; x++) {
      const uint32_t d = st.tab[c2][(st.cnt[c2] - x) & kTabMask];
      if (!d) break;
      if ((d & ~kBufMask) != hash) continue;
      const int s = (int)(d & kBufMask);
      if (s >= p || s + len >= n || p + len >= n) continue;
      if (buf[s + len] != buf[p + len] || buf[s] != buf[p]) continue;
      int l = 0;
      while (++l < max_match) {
        if (buf[s + l] != buf[p + l]) break;
      }
      if (l > len) {
        for (int i = l; i > len; i--) best_idx[i] = x;
        idx = x;
        len = l;
        if (l == max_match) break;
      }
    }

    if (opts.max_mode && len >= kMinMatch) {
      int sum = get_pts(len, idx) + get_pts_at(st, buf, p + len, n);
      if (sum < get_pts(len + kMaxMatch, 0)) {
        const int lookahead = len;
        for (int i = 1; i < lookahead; i++) {
          const int tmp =
              get_pts(i, best_idx[i]) + get_pts_at(st, buf, p + i, n);
          if (tmp > sum) {
            sum = tmp;
            len = i;
          }
        }
        idx = best_idx[len];
      }
    }

    st.tab[c2][++st.cnt[c2] & kTabMask] = hash | (uint32_t)p;

    if (len >= kMinMatch) {
      st.encode_sym((256 - kMinMatch) + len, buf[p - 1], out);
      st.encode_idx(idx, buf[p - 2], out);
      p += len;
    } else {
      st.encode_sym(buf[p], buf[p - 1], out);
      p++;
    }

    if (out.size() >= raw_len) return false;
  }

  st.flush(out);
  return out.size() < raw_len;
}

static bool balz_decompress_chunk(const uint8_t* pay, size_t pay_len,
                                  size_t expected_raw_len, BalzState& st,
                                  std::vector<uint8_t>& out) {
  out.clear();
  if (expected_raw_len == 0u || expected_raw_len > kBufSize || pay_len < 7u)
    return false;
  const uint8_t sub_flags = pay[0];
  if ((sub_flags & ~(kFlagMax | kFlagE8E9)) != 0u || pay[1] != 0u ||
      pay[2] != kBalzMagic)
    return false;
  const bool use_e8e9 = (sub_flags & kFlagE8E9) != 0u;

  st.reset_models();

  size_t pos = 3u;
  if (!st.init_decoder(pay, pay_len, pos)) return false;

  out.resize(expected_raw_len);
  const int n = (int)expected_raw_len;
  int p = 0;

  while (p < 2 && p < n) {
    const int t = st.decode_sym(0, pay, pay_len, pos);
    if (st.io_err || t < 0 || t >= 256) return false;
    out[p++] = (uint8_t)t;
  }

  while (p < n) {
    const int tmp = p;
    const uint16_t c2 = ld16le(out.data() + p - 2);
    st.touch_bucket(c2);
    const int t = st.decode_sym(out[p - 1], pay, pay_len, pos);
    if (st.io_err || t < 0) return false;
    if (t >= 256) {
      const int extra = t - 256;
      const int match_len = extra + kMinMatch;
      const int idx = st.decode_idx(out[p - 2], pay, pay_len, pos);
      if (st.io_err || idx < 0 || idx >= kTabSize) return false;
      if (st.cnt[c2] == 0 || (st.cnt[c2] < kTabSize && idx >= st.cnt[c2]))
        return false;
      const uint32_t s_u = st.tab[c2][(st.cnt[c2] - idx) & kTabMask];
      const int s = (int)s_u;
      if (s < 0 || s >= tmp || p + match_len > n) return false;
      /* Byte-by-byte copy handles overlapping matches cleanly inside [0, n) */
      for (int k = 0; k < match_len; k++) out[p + k] = out[s + k];
      p += match_len;
    } else {
      out[p++] = (uint8_t)t;
    }
    st.tab[c2][++st.cnt[c2] & kTabMask] = (uint32_t)tmp;
  }

  if (pos != pay_len) return false;
  if (use_e8e9) e8e9_transform<false>(out.data(), n);
  return true;
}

static bool ascii_ieq(const char* a, const char* b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static bool parse_bool01(const char* s, int* out) {
  if (strcmp(s, "0") == 0 || ascii_ieq(s, "false")) { *out = 0; return true; }
  if (strcmp(s, "1") == 0 || ascii_ieq(s, "true")) { *out = 1; return true; }
  return false;
}

static bool parse_u64_size(const char* s, uint64_t* out) {
  if (!s || !*s) return false;
  uint64_t v = 0;
  size_t i = 0;
  while (s[i] >= '0' && s[i] <= '9') {
    uint64_t d = (uint64_t)(s[i] - '0');
    if (v > (UINT64_MAX - d) / 10u) return false;
    v = v * 10u + d;
    i++;
  }
  if (i == 0) return false;
  uint64_t mult = 1u;
  const char* suf = s + i;
  if (*suf == '\0') mult = 1u;
  else if (ascii_ieq(suf, "k") || ascii_ieq(suf, "kb")) mult = 1024u;
  else if (ascii_ieq(suf, "m") || ascii_ieq(suf, "mb")) mult = 1024u * 1024u;
  else if (ascii_ieq(suf, "g") || ascii_ieq(suf, "gb")) mult = 1024u * 1024u * 1024u;
  else return false;
  if (v > UINT64_MAX / mult) return false;
  *out = v * mult;
  return true;
}

static int parse_opts(const char* param, BalzOpts* opts) {
  init_default_opts(opts);
  if (!param || !*param) return CLS_OK;
  const char* p = param;
  while (*p) {
    if (*p == ':') return CLS_ERROR_INVALID_COMPRESSOR;
    const char* start = p;
    while (*p && *p != ':') p++;
    std::string tok(start, (size_t)(p - start));
    if (*p == ':') {
      p++;
      if (!*p) return CLS_ERROR_INVALID_COMPRESSOR;
    }
    size_t eq = tok.find('=');
    if (eq == std::string::npos) {
      if (ascii_ieq(tok.c_str(), "x") || ascii_ieq(tok.c_str(), "cx") ||
          ascii_ieq(tok.c_str(), "max")) {
        opts->max_mode = 1;
      } else if (ascii_ieq(tok.c_str(), "c") ||
                 ascii_ieq(tok.c_str(), "normal")) {
        opts->max_mode = 0;
      } else if (ascii_ieq(tok.c_str(), "e8e9")) {
        opts->e8e9 = 1;
      } else if (ascii_ieq(tok.c_str(), "noe8e9")) {
        opts->e8e9 = 0;
      } else {
        return CLS_ERROR_INVALID_COMPRESSOR;
      }
      continue;
    }
    if (eq == 0 || eq + 1 >= tok.size()) return CLS_ERROR_INVALID_COMPRESSOR;
    std::string key = tok.substr(0, eq);
    std::string val = tok.substr(eq + 1);
    uint64_t sz = 0;
    if (ascii_ieq(key.c_str(), "l") || ascii_ieq(key.c_str(), "level")) {
      if (val == "0") opts->max_mode = 0;
      else if (val == "1") opts->max_mode = 1;
      else return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "m") || ascii_ieq(key.c_str(), "mode")) {
      if (ascii_ieq(val.c_str(), "c") || ascii_ieq(val.c_str(), "normal") || val == "0")
        opts->max_mode = 0;
      else if (ascii_ieq(val.c_str(), "x") || ascii_ieq(val.c_str(), "cx") ||
               ascii_ieq(val.c_str(), "max") || val == "1")
        opts->max_mode = 1;
      else return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "e8e9")) {
      if (!parse_bool01(val.c_str(), &opts->e8e9)) return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "b") || ascii_ieq(key.c_str(), "block")) {
      if (!parse_u64_size(val.c_str(), &sz) || sz < kMinChunkSize || sz > kMaxChunkSize)
        return CLS_ERROR_INVALID_COMPRESSOR;
      opts->block_size = (uint32_t)sz;
    } else if (ascii_ieq(key.c_str(), "maxout")) {
      if (!parse_u64_size(val.c_str(), &sz) || sz < kMinMaxOut || sz > kMaxMaxOut)
        return CLS_ERROR_INVALID_COMPRESSOR;
      opts->maxout = (uint32_t)sz;
    } else if (ascii_ieq(key.c_str(), "verify")) {
      if (!parse_bool01(val.c_str(), &opts->verify)) return CLS_ERROR_INVALID_COMPRESSOR;
    } else {
      return CLS_ERROR_INVALID_COMPRESSOR;
    }
  }
  return CLS_OK;
}

static std::string format_size(uint32_t v) {
  if (v != 0 && (v % (1024u * 1024u)) == 0) return std::to_string(v / (1024u * 1024u)) + "m";
  if (v != 0 && (v % 1024u) == 0) return std::to_string(v / 1024u) + "k";
  return std::to_string(v);
}

static std::string format_canon(const BalzOpts& o) {
  return "l=" + std::to_string(o.max_mode) + ":e8e9=" + std::to_string(o.e8e9) +
         ":b=" + format_size(o.block_size) + ":maxout=" + format_size(o.maxout) +
         ":verify=" + std::to_string(o.verify);
}

static int cls_write_all(CLS_CALLBACK cb, void* inst, const uint8_t* data, size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = std::min<size_t>(len - off, (size_t)INT_MAX);
    int rc = cb(inst, CLS_FULL_WRITE, (void*)(data + off), (int)chunk);
    if (rc < 0) return rc;
    if (rc != (int)chunk) return CLS_ERROR_WRITE;
    off += chunk;
  }
  return CLS_OK;
}

static int cls_read_up_to(CLS_CALLBACK cb, void* inst, std::vector<uint8_t>& out, size_t max_len) {
  out.clear();
  std::vector<uint8_t> scratch(std::min<size_t>(max_len, kIoQuantum));
  while (out.size() < max_len) {
    size_t want = std::min<size_t>(max_len - out.size(), scratch.size());
    int rc = cb(inst, CLS_PARTIAL_READ, scratch.data(), (int)want);
    if (rc == CLS_ERROR_NOT_IMPLEMENTED) rc = cb(inst, CLS_FULL_READ, scratch.data(), (int)want);
    if (rc < 0) return rc;
    if (rc == 0) break;
    out.insert(out.end(), scratch.data(), scratch.data() + (size_t)rc);
  }
  return CLS_OK;
}

static int cls_read_exact(CLS_CALLBACK cb, void* inst, uint8_t* dst, size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t want = std::min<size_t>(len - off, (size_t)INT_MAX);
    int rc = cb(inst, CLS_PARTIAL_READ, dst + off, (int)want);
    if (rc == CLS_ERROR_NOT_IMPLEMENTED) rc = cb(inst, CLS_FULL_READ, dst + off, (int)want);
    if (rc < 0) return rc;
    if (rc == 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
    off += (size_t)rc;
  }
  return CLS_OK;
}

static int cls_read_exact_vec(CLS_CALLBACK cb, void* inst, std::vector<uint8_t>& out, size_t len) {
  out.clear();
  std::vector<uint8_t> scratch(std::min<size_t>(std::max<size_t>(len, 1u), kIoQuantum));
  while (out.size() < len) {
    size_t want = std::min<size_t>(len - out.size(), scratch.size());
    int rc = cb(inst, CLS_PARTIAL_READ, scratch.data(), (int)want);
    if (rc == CLS_ERROR_NOT_IMPLEMENTED) rc = cb(inst, CLS_FULL_READ, scratch.data(), (int)want);
    if (rc < 0) return rc;
    if (rc == 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
    out.insert(out.end(), scratch.data(), scratch.data() + (size_t)rc);
  }
  return CLS_OK;
}

static int emit_record(CLS_CALLBACK cb, void* inst, uint8_t kind,
                       uint32_t raw_len, const uint8_t* pay, uint32_t pay_len,
                       uint32_t raw_crc, uint32_t pay_crc) {
  uint8_t hdr[kRecHdrSize];
  memset(hdr, 0, sizeof(hdr));
  hdr[0] = kind;
  st32le(hdr + 4, raw_len);
  st32le(hdr + 8, pay_len);
  st32le(hdr + 12, raw_crc);
  st32le(hdr + 16, pay_crc);
  int rc = cls_write_all(cb, inst, hdr, sizeof(hdr));
  if (rc != CLS_OK) return rc;
  if (pay_len > 0 && pay) return cls_write_all(cb, inst, pay, pay_len);
  return CLS_OK;
}

static int do_compress(CLS_CALLBACK cb, void* inst, const BalzOpts& opts) {
  uint8_t shdr[kStreamHdrSize];
  memset(shdr, 0, sizeof(shdr));
  memcpy(shdr, kMagic, 4u);
  shdr[4] = kFormatVersion;
  st32le(shdr + 8, crc32_ieee_update(0u, shdr, 8u));
  int rc = cls_write_all(cb, inst, shdr, sizeof(shdr));
  if (rc != CLS_OK) return rc;

  std::vector<uint8_t> chunk, work_buf, pay;
  std::unique_ptr<BalzState> st;
  for (;;) {
    rc = cls_read_up_to(cb, inst, chunk, opts.block_size);
    if (rc != CLS_OK) return rc;
    if (chunk.empty()) break;
    if (!st) {
      st.reset(new (std::nothrow) BalzState);
      if (!st) return CLS_ERROR_NOT_ENOUGH_MEMORY;
      st->init_once();
    }
    uint32_t rlen = (uint32_t)chunk.size();
    uint32_t rcrc = crc32_ieee_update(0u, chunk.data(), chunk.size());
    if (balz_compress_chunk(chunk.data(), chunk.size(), opts, *st, work_buf, pay)) {
      uint32_t pcrc = crc32_ieee_update(0u, pay.data(), pay.size());
      rc = emit_record(cb, inst, kRecBalz, rlen, pay.data(), (uint32_t)pay.size(), rcrc, pcrc);
    } else {
      rc = emit_record(cb, inst, kRecRaw, rlen, chunk.data(), rlen, rcrc, rcrc);
    }
    if (rc != CLS_OK) return rc;
  }
  return emit_record(cb, inst, kRecEnd, 0u, NULL, 0u, 0u, 0u);
}

static int do_decompress(CLS_CALLBACK cb, void* inst, const BalzOpts& opts) {
  uint8_t shdr[kStreamHdrSize];
  int rc = cls_read_exact(cb, inst, shdr, sizeof(shdr));
  if (rc != CLS_OK) return rc;
  if (memcmp(shdr, kMagic, 4u) != 0 || shdr[4] != kFormatVersion ||
      shdr[5] != 0u || shdr[6] != 0u || shdr[7] != 0u ||
      ld32le(shdr + 8) != crc32_ieee_update(0u, shdr, 8u)) {
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }

  std::vector<uint8_t> pay, decoded;
  std::unique_ptr<BalzState> st;
  for (;;) {
    uint8_t rhdr[kRecHdrSize];
    rc = cls_read_exact(cb, inst, rhdr, sizeof(rhdr));
    if (rc != CLS_OK) return rc;
    uint8_t kind = rhdr[0];
    if (rhdr[1] != 0u || rhdr[2] != 0u || rhdr[3] != 0u)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    uint32_t rlen = ld32le(rhdr + 4);
    uint32_t plen = ld32le(rhdr + 8);
    uint32_t rcrc = ld32le(rhdr + 12);
    uint32_t pcrc = ld32le(rhdr + 16);

    if (kind == kRecEnd) {
      if (rlen != 0u || plen != 0u || rcrc != 0u || pcrc != 0u)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      uint8_t extra = 0;
      int tr = cb(inst, CLS_PARTIAL_READ, &extra, 1);
      if (tr == CLS_ERROR_NOT_IMPLEMENTED) tr = cb(inst, CLS_FULL_READ, &extra, 1);
      if (tr < 0) return tr;
      if (tr != 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
      return CLS_OK;
    } else if (kind == kRecRaw) {
      if (rlen != plen || rcrc != pcrc || rlen > opts.maxout)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      rc = cls_read_exact_vec(cb, inst, decoded, rlen);
      if (rc != CLS_OK) return rc;
      if (opts.verify && crc32_ieee_update(0u, decoded.data(), rlen) != rcrc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (rlen > 0u) {
        rc = cls_write_all(cb, inst, decoded.data(), rlen);
        if (rc != CLS_OK) return rc;
      }
    } else if (kind == kRecBalz) {
      if (rlen == 0u || rlen > kBufSize || rlen > opts.maxout || plen > opts.maxout || plen < 7u)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      rc = cls_read_exact_vec(cb, inst, pay, plen);
      if (rc != CLS_OK) return rc;
      if (crc32_ieee_update(0u, pay.data(), plen) != pcrc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (!st) {
        st.reset(new (std::nothrow) BalzState);
        if (!st) return CLS_ERROR_NOT_ENOUGH_MEMORY;
        st->init_once();
      }
      if (!balz_decompress_chunk(pay.data(), plen, rlen, *st, decoded))
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (opts.verify && crc32_ieee_update(0u, decoded.data(), rlen) != rcrc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      rc = cls_write_all(cb, inst, decoded.data(), rlen);
      if (rc != CLS_OK) return rc;
    } else {
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
  }
}

static int load_opts(CLS_CALLBACK cb, void* inst, BalzOpts* opts) {
  char param[CLS_MAX_PARAMSTR_SIZE];
  memset(param, 0, sizeof(param));
  int rc = cb(inst, CLS_GET_PARAMSTR, param, sizeof(param));
  if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
  return parse_opts(param, opts);
}

}  // namespace

CLS_EXPORT int __cdecl ClsMain(int operation, CLS_CALLBACK callback, void* instance) {
  if (!callback) return CLS_ERROR_GENERAL;
  try {
    switch (operation) {
      case CLS_INIT: {
        callback(instance, CLS_ID, (void*)"balz", 0);
        callback(instance, CLS_VERSION, (void*)"1.20-cls1", 0);
        callback(instance, CLS_THREAD_SAFE, NULL, 1);
        int sm = callback(
            instance, CLS_STREAM_MODE, NULL,
            CLS_MODE_STREAMING | CLS_MODE_BLOCK_SAFE | CLS_MODE_DETERMINISTIC);
        if (sm < 0 && sm != CLS_ERROR_NOT_IMPLEMENTED) return sm;
        return CLS_OK;
      }
      case CLS_DONE:
      case CLS_FLUSH:
        return CLS_OK;
      case CLS_PROBE:
        return CLS_ERROR_NOT_IMPLEMENTED;
      case CLS_PREPARE_METHOD: {
        BalzOpts opts;
        int rc = load_opts(callback, instance, &opts);
        if (rc != CLS_OK) return rc;
        std::string canon = format_canon(opts);
        int sp = callback(instance, CLS_SET_PARAMSTR, (void*)canon.c_str(), 0);
        if (sp < 0 && sp != CLS_ERROR_NOT_IMPLEMENTED) return sp;
        uint64_t comp_mem = (uint64_t)opts.block_size * 2ULL + (32ULL << 20);
        uint64_t dec_mem = (uint64_t)opts.block_size + (32ULL << 20);
        if (comp_mem > (uint64_t)INT_MAX) comp_mem = (uint64_t)INT_MAX;
        if (dec_mem > (uint64_t)INT_MAX) dec_mem = (uint64_t)INT_MAX;
        callback(instance, CLS_BLOCK, NULL, (int)opts.block_size);
        callback(instance, CLS_MEMORY, NULL, (int)comp_mem);
        callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, (int)dec_mem);
        callback(instance, CLS_EXPAND_DATA, NULL, 1);
        return CLS_OK;
      }
      case CLS_COMPRESS: {
        BalzOpts opts;
        int rc = load_opts(callback, instance, &opts);
        if (rc != CLS_OK) return rc;
        return do_compress(callback, instance, opts);
      }
      case CLS_DECOMPRESS: {
        BalzOpts opts;
        int rc = load_opts(callback, instance, &opts);
        if (rc != CLS_OK) return rc;
        return do_decompress(callback, instance, opts);
      }
      default:
        return CLS_ERROR_NOT_IMPLEMENTED;
    }
  } catch (const std::bad_alloc&) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    return CLS_ERROR_GENERAL;
  }
}

