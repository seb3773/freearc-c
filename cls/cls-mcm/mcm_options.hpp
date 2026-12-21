// mcm_options.hpp - cls-mcm option model, strict parser, canonical form and
// memory estimates. Header-only helper for cls-mcm.cpp.
#ifndef MCM_OPTIONS_HPP_
#define MCM_OPTIONS_HPP_

#include <algorithm>
#include <climits>
#include <cstdint>
#include <string>

#include "mcm/CM.hpp"
#include "mcm/Util.hpp"
#include "mcm1_rules.h"

namespace mcm_cls {

enum ModeId {
  kModeT = MCM1_MODE_T,
  kModeF = MCM1_MODE_F,
  kModeM = MCM1_MODE_M,
  kModeH = MCM1_MODE_H,
  kModeX = MCM1_MODE_X,
  kModeS = MCM1_MODE_S,
};

struct Options {
  int mode = kModeM;
  int mem_level = 6;
  uint64_t block_size = 64ULL * MB;
  uint64_t maxout = 256ULL * MB;
  int lzp = -1;   // -1 auto, 0 off, 1 on
  int filt = -1;  // -1 auto, 0 off, 1 on
  int verify = 1; // 0/1
};

static char ascii_lower(char c) {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

static std::string lower_range(const char* p, size_t n) {
  std::string r(p, n);
  for (size_t i = 0; i < r.size(); ++i) r[i] = ascii_lower(r[i]);
  return r;
}

static std::string lower_str(const std::string& s) {
  return lower_range(s.data(), s.size());
}

static void append_u64(std::string& out, uint64_t v) {
  char buf[24];
  int n = 0;
  if (v == 0) {
    out.push_back('0');
    return;
  }
  while (v != 0 && n < 24) {
    buf[n++] = static_cast<char>('0' + (v % 10));
    v /= 10;
  }
  while (n > 0) out.push_back(buf[--n]);
}

static bool parse_dec_n(const char* p, size_t n, uint64_t& out) {
  if (n == 0 || n > 18) return false;
  if (n > 1 && p[0] == '0') return false;
  uint64_t v = 0;
  for (size_t i = 0; i < n; ++i) {
    const char c = p[i];
    if (c < '0' || c > '9') return false;
    v = v * 10 + static_cast<uint64_t>(c - '0');
  }
  out = v;
  return true;
}

static bool parse_dec(const std::string& s, uint64_t& out) {
  return parse_dec_n(s.data(), s.size(), out);
}

static bool parse_size(const std::string& s, uint64_t min_v, uint64_t max_v, uint64_t& out) {
  if (s.size() < 2) return false;
  const char suf = s[s.size() - 1];
  uint64_t mult = 0;
  if (suf == 'k') mult = 1024ULL;
  else if (suf == 'm') mult = 1024ULL * 1024ULL;
  else if (suf == 'g') mult = 1024ULL * 1024ULL * 1024ULL;
  else return false;
  uint64_t num = 0;
  if (!parse_dec_n(s.data(), s.size() - 1, num)) return false;
  if (num > (1ULL << 40)) return false;
  const uint64_t v = num * mult;
  if (v < min_v || v > max_v) return false;
  out = v;
  return true;
}

static bool parse_mode_char(char c, int& mode) {
  switch (c) {
    case 't': mode = kModeT; return true;
    case 'f': mode = kModeF; return true;
    case 'm': mode = kModeM; return true;
    case 'h': mode = kModeH; return true;
    case 'x': mode = kModeX; return true;
    case 's': mode = kModeS; return true;
    default: return false;
  }
}

static bool parse_mode_token(const std::string& v, int& mode) {
  if (v.size() != 1) return false;
  return parse_mode_char(v[0], mode);
}

static bool parse_tristate(const std::string& v, int& out) {
  if (v == "auto") { out = -1; return true; }
  if (v == "0") { out = 0; return true; }
  if (v == "1") { out = 1; return true; }
  return false;
}

static bool parse_token(const char* p, size_t len, Options& o) {
  size_t eq = len;
  for (size_t i = 0; i < len; ++i) {
    if (p[i] == '=') { eq = i; break; }
  }
  if (eq == len) {
    if (len != 1) return false;
    return parse_mode_char(p[0], o.mode);
  }
  if (eq == 0 || eq + 1 >= len) return false;
  const std::string key = lower_range(p, eq);
  const std::string val = lower_range(p + eq + 1, len - eq - 1);
  if (val.find('=') != std::string::npos) return false;
  if (key == "mode") {
    return parse_mode_token(val, o.mode);
  } else if (key == "l" || key == "mem") {
    uint64_t v = 0;
    if (!parse_dec(val, v) || v > MCM1_MEM_LEVEL_MAX) return false;
    o.mem_level = static_cast<int>(v);
    return true;
  } else if (key == "b") {
    return parse_size(val, 64ULL * 1024ULL, 256ULL * MB, o.block_size);
  } else if (key == "maxout") {
    return parse_size(val, 1ULL * MB, 512ULL * MB, o.maxout);
  } else if (key == "lzp") {
    return parse_tristate(val, o.lzp);
  } else if (key == "filt") {
    return parse_tristate(val, o.filt);
  } else if (key == "verify") {
    if (val == "0") { o.verify = 0; return true; }
    if (val == "1") { o.verify = 1; return true; }
    return false;
  }
  return false;
}

static bool parse_params(const char* params, Options& o) {
  o = Options();
  if (params == nullptr) return true;
  // Keys, values and bare mode tokens are case-insensitive.
  const std::string s = lower_str(params);
  if (s.empty()) return true;
  size_t start = 0;
  for (;;) {
    const size_t colon = s.find(':', start);
    const size_t end = (colon == std::string::npos) ? s.size() : colon;
    if (end == start) return false; // empty token (leading/trailing/double ':')
    if (!parse_token(s.data() + start, end - start, o)) return false;
    if (colon == std::string::npos) break;
    start = colon + 1;
    if (start == s.size()) return false;
  }
  return true;
}

static std::string fmt_size(uint64_t bytes) {
  std::string r;
  if (bytes % (1024ULL * 1024ULL) == 0) {
    append_u64(r, bytes / (1024ULL * 1024ULL));
    r.push_back('m');
  } else {
    append_u64(r, bytes / 1024ULL);
    r.push_back('k');
  }
  return r;
}

static std::string canonical_params(const Options& o) {
  static const char kModeChars[6] = {'t', 'f', 'm', 'h', 'x', 's'};
  std::string r = "mode=";
  r.push_back(kModeChars[o.mode]);
  r += ":l=";
  append_u64(r, static_cast<uint64_t>(o.mem_level));
  r += ":b=";
  r += fmt_size(o.block_size);
  r += ":maxout=";
  r += fmt_size(o.maxout);
  r += ":lzp=";
  r += (o.lzp < 0) ? "auto" : (o.lzp ? "1" : "0");
  r += ":filt=";
  r += (o.filt < 0) ? "auto" : (o.filt ? "1" : "0");
  r += ":verify=";
  r += o.verify ? "1" : "0";
  return r;
}

// ---------------------------------------------------------------------------
// Memory estimates (bytes, clamped to INT_MAX when reported)
// ---------------------------------------------------------------------------
static uint64_t estimate_tables(int mode, int mem_level) {
  static const int kInputs[6] = {3, 4, 6, 10, 13, 6};
  return cm::EstimateCMTablesBytes(kInputs[mode], mode == kModeX,
                                   static_cast<uint32_t>(mem_level));
}

static uint64_t clamp_int_max(uint64_t v) {
  return v > static_cast<uint64_t>(INT_MAX) ? static_cast<uint64_t>(INT_MAX) : v;
}

// Worst-case chunk buffers during compression:
//   raw chunk (chunk) + IO quantum + worst filtered stream
//   (mcm1_max_filtered_len(chunk)) + payload buffer (chunk - 1).
// 48 MiB fixed headroom covers the 8 MiB dictionary word arena, the word
// list built from it, temporary analyzer/dictionary maps, Detector state,
// filter buffers and the CM object itself.
static const uint64_t kCompressFixedOverhead = 48ULL * MB;
// Decompression holds the bounded payload buffer (<= maxout), one IO quantum
// buffer and the filter/CM object overhead.
static const uint64_t kDecompressFixedOverhead = 8ULL * MB;

static uint64_t estimate_compress_mem(const Options& o) {
  const uint64_t chunk = std::min(o.block_size, o.maxout);
  const uint64_t filtered = mcm1_max_filtered_len(chunk);
  const uint64_t buffers =
      2ULL * chunk + filtered + static_cast<uint64_t>(MCM1_IO_QUANTUM);
  return clamp_int_max(estimate_tables(o.mode, o.mem_level) + buffers +
                       kCompressFixedOverhead);
}

static uint64_t estimate_decompress_mem(const Options& o) {
  return clamp_int_max(estimate_tables(o.mode, o.mem_level) + o.maxout +
                       kDecompressFixedOverhead);
}

} // namespace mcm_cls

#endif
