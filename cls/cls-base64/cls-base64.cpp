/*
 * cls-base64.cpp - 64-bit FreeArc CLS v0.10 streaming structural Base64
 * lossless pre-decoder & exact re-encoder for Win64 & Linux.
 *
 * Scans XML / JSON / HTML / MIME / savegame / binary streams for embedded Base64
 * runs (single-line or uniformly line-wrapped + indented, standard +/ or URL-safe
 * -_, padded or unpadded, JSON-escaped \/, and even non-canonical tail pad bits),
 * decodes them to raw binary with aklomp/libbase64 (AVX2/SSE/NEON64/plain),
 * and records compact formatting metadata for 100% bit-exact reconstruction.
 *
 * Unblocks downstream compressors (cls-reflate on Base64-wrapped zlib/gzip/PNG,
 * srep across mod-3 byte phase shifts, and lzma/ppmd/zstd/zpaq on structs).
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <memory>
#include <new>
#include <vector>

#include "cls.h"
#include "libbase64.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

namespace {

#define B64P_MAGIC_0 'B'
#define B64P_MAGIC_1 '6'
#define B64P_MAGIC_2 '4'
#define B64P_MAGIC_3 'P'
#define B64P_FMT_VER 1U

#define REC_LITERAL 0x00U
#define REC_BASE64  0x01U
#define REC_EOF     0xFFU

/* Metadata flags stored per REC_BASE64 record */
#define B64F_URLSAFE        (1U << 0)
#define B64F_PADDED         (1U << 1)
#define B64F_CRLF           (1U << 2)
#define B64F_JSON_ESC_SLASH (1U << 3)
#define B64F_HAS_TAIL_BITS  (1U << 4)
#define B64F_VALID_MASK     0x1FU

#define B64_MIN_BLK    (256U * 1024U)
#define B64_MAX_BLK    (64U * 1024U * 1024U)
#define B64_DEF_BLK    (8U * 1024U * 1024U)
#define B64_DEF_MINRUN 128U
#define B64_ABS_MINRUN 32U
#define B64_MAX_MINRUN 65536U
#define B64_MAX_INDENT 64U
#define B64_SPLIT_CLEAN (4U * 1024U * 1024U)

struct B64IoAbort {
  int code;
};

struct Base64Opts {
  uint32_t blk_size;
  uint32_t min_run;
  bool allow_url;
  bool allow_wrap;
  bool strict_mode;
};

/* Lookup tables initialized cleanly without static constructor races */
enum CharKind : uint8_t {
  CK_OTHER = 0,
  CK_ALNUM = 1 << 0,      /* A-Z a-z 0-9 */
  CK_STD_SYM = 1 << 1,    /* + / */
  CK_URL_SYM = 1 << 2,    /* - _ */
  CK_EQ = 1 << 3,         /* = */
  CK_B_BEFORE = 1 << 4,   /* delimiter allowed before run */
  CK_B_AFTER = 1 << 5     /* delimiter allowed after run */
};

struct LookupTables {
  uint8_t cls[256];
  uint8_t case_cls[256]; /* bit0=upper, bit1=lower, bit2=digit, bit3=hex */

  LookupTables() {
    memset(cls, 0, sizeof(cls));
    memset(case_cls, 0, sizeof(case_cls));

    for (int c = 'A'; c <= 'Z'; ++c) {
      cls[c] |= CK_ALNUM;
      case_cls[c] |= 1U;
      if (c <= 'F')
        case_cls[c] |= 8U;
    }
    for (int c = 'a'; c <= 'z'; ++c) {
      cls[c] |= CK_ALNUM;
      case_cls[c] |= 2U;
      if (c <= 'f')
        case_cls[c] |= 8U;
    }
    for (int c = '0'; c <= '9'; ++c) {
      cls[c] |= CK_ALNUM;
      case_cls[c] |= 4U | 8U;
    }
    cls[(unsigned char)'+'] |= CK_STD_SYM;
    cls[(unsigned char)'/'] |= CK_STD_SYM;
    cls[(unsigned char)'-'] |= CK_URL_SYM;
    cls[(unsigned char)'_'] |= CK_URL_SYM;
    cls[(unsigned char)'='] |= CK_EQ | CK_B_BEFORE;

    const char *bb = " \t\r\n\"'>,:;=([";
    for (const char *p = bb; *p; ++p)
      cls[(unsigned char)*p] |= CK_B_BEFORE;

    const char *ba = " \t\r\n\"'<,;}])";
    for (const char *p = ba; *p; ++p)
      cls[(unsigned char)*p] |= CK_B_AFTER;
  }
};

static const LookupTables g_lut;

inline uint32_t read_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

inline void write_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}

inline bool is_std_b64(uint8_t c) {
  return (g_lut.cls[c] & (CK_ALNUM | CK_STD_SYM)) != 0;
}

inline bool is_any_b64_data(uint8_t c) {
  return (g_lut.cls[c] & (CK_ALNUM | CK_STD_SYM | CK_URL_SYM)) != 0;
}

inline bool is_valid_b64_char_for(uint8_t c, bool url_safe) {
  if (g_lut.cls[c] & CK_ALNUM)
    return true;
  if (url_safe)
    return (g_lut.cls[c] & CK_URL_SYM) != 0;
  return (g_lut.cls[c] & CK_STD_SYM) != 0;
}

int parse_b64_size(const char *s, uint32_t *out) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s)
    return 0;

  uint64_t bytes = 0;
  if (*endp == '\0') {
    if (v < 1ULL || v > 64ULL)
      return 0;
    bytes = v * 1048576ULL;
  } else {
    char u0 = (char)tolower((unsigned char)endp[0]);
    char u1 = (char)tolower((unsigned char)endp[1]);
    uint64_t mul = 0;
    if ((u0 == 'k' || u0 == 'm') &&
        (endp[1] == '\0' || (u1 == 'b' && endp[2] == '\0'))) {
      mul = (u0 == 'k') ? 1024ULL : 1048576ULL;
    } else if (u0 == 'b' && endp[1] == '\0') {
      mul = 1ULL;
    }
    if (mul == 0 || v > (uint64_t)B64_MAX_BLK / mul + 1ULL)
      return 0;
    bytes = v * mul;
  }

  if (bytes < B64_MIN_BLK || bytes > B64_MAX_BLK)
    return 0;
  *out = (uint32_t)bytes;
  return 1;
}

int parse_b64_u32_range(const char *s, uint32_t lo, uint32_t hi,
                        uint32_t *out) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s || *endp != '\0' || v < lo || v > hi)
    return 0;
  *out = (uint32_t)v;
  return 1;
}

int parse_b64_opts(const char *param_str, Base64Opts *opts) {
  opts->blk_size = B64_DEF_BLK;
  opts->min_run = B64_DEF_MINRUN;
  opts->allow_url = true;
  opts->allow_wrap = true;
  opts->strict_mode = true;

  if (!param_str || !*param_str)
    return 1;

  char copy[512];
  size_t plen = strlen(param_str);
  if (plen >= sizeof(copy))
    return 0;
  memcpy(copy, param_str, plen + 1);

  char *p = copy;
  while (*p) {
    while (*p == ':' || *p == ' ' || *p == '\t' || *p == ',')
      p++;
    if (!*p)
      break;
    char *tok = p;
    while (*p && *p != ':' && *p != ' ' && *p != '\t' && *p != ',')
      p++;
    if (*p)
      *p++ = '\0';

    if (tok[0] == '-')
      tok++;

    for (char *q = tok; *q; ++q)
      *q = (char)tolower((unsigned char)*q);

    if (strncmp(tok, "b=", 2) == 0) {
      if (!parse_b64_size(tok + 2, &opts->blk_size))
        return 0;
    } else if (tok[0] == 'b' && isdigit((unsigned char)tok[1])) {
      if (!parse_b64_size(tok + 1, &opts->blk_size))
        return 0;
    } else if (strncmp(tok, "min=", 4) == 0) {
      if (!parse_b64_u32_range(tok + 4, B64_ABS_MINRUN, B64_MAX_MINRUN,
                               &opts->min_run))
        return 0;
    } else if (strncmp(tok, "m=", 2) == 0) {
      if (!parse_b64_u32_range(tok + 2, B64_ABS_MINRUN, B64_MAX_MINRUN,
                               &opts->min_run))
        return 0;
    } else if (strcmp(tok, "url") == 0) {
      opts->allow_url = true;
    } else if (strcmp(tok, "nourl") == 0) {
      opts->allow_url = false;
    } else if (strcmp(tok, "wrap") == 0) {
      opts->allow_wrap = true;
    } else if (strcmp(tok, "nowrap") == 0) {
      opts->allow_wrap = false;
    } else if (strcmp(tok, "strict") == 0) {
      opts->strict_mode = true;
    } else if (strcmp(tok, "relaxed") == 0) {
      opts->strict_mode = false;
    } else {
      return 0;
    }
  }
  return 1;
}

class ClsIo {
  CLS_CALLBACK *cb_;
  void *inst_;
  uint8_t out_buf_[65536];
  size_t out_used_;

  static void write_raw(CLS_CALLBACK *cb, void *inst, const uint8_t *src,
                        size_t len) {
    size_t off = 0;
    while (off < len) {
      int chunk = (len - off > 1048576u) ? 1048576 : (int)(len - off);
      int w = cb(inst, CLS_FULL_WRITE, (void *)(src + off), chunk);
      if (w != chunk) {
        B64IoAbort ab;
        ab.code = (w < 0) ? w : CLS_ERROR_WRITE;
        throw ab;
      }
      off += (size_t)chunk;
    }
  }

public:
  ClsIo(CLS_CALLBACK *cb, void *inst) : cb_(cb), inst_(inst), out_used_(0) {}

  void write_bytes(const uint8_t *src, size_t n) {
    if (n == 0)
      return;
    if (out_used_ > 0 && out_used_ + n <= sizeof(out_buf_)) {
      memcpy(out_buf_ + out_used_, src, n);
      out_used_ += n;
      return;
    }
    flush();
    if (n >= sizeof(out_buf_)) {
      write_raw(cb_, inst_, src, n);
    } else {
      memcpy(out_buf_, src, n);
      out_used_ = n;
    }
  }

  void write_u8(uint8_t v) { write_bytes(&v, 1); }

  void write_u32(uint32_t v) {
    uint8_t b[4];
    write_le32(b, v);
    write_bytes(b, 4);
  }

  void flush() {
    if (out_used_ > 0) {
      size_t n = out_used_;
      out_used_ = 0;
      write_raw(cb_, inst_, out_buf_, n);
    }
  }

  size_t read_partial(uint8_t *dst, size_t max_bytes) {
    int want = (max_bytes > 1048576u) ? 1048576 : (int)max_bytes;
    int r = cb_(inst_, CLS_PARTIAL_READ, dst, want);
    if (r < 0) {
      B64IoAbort ab;
      ab.code = r;
      throw ab;
    }
    return (size_t)r;
  }

  size_t read_exact(uint8_t *dst, size_t need) {
    size_t got = 0;
    while (got < need) {
      size_t r = read_partial(dst + got, need - got);
      if (r == 0)
        break;
      got += r;
    }
    return got;
  }

  void read_required(uint8_t *dst, size_t need) {
    if (read_exact(dst, need) != need) {
      B64IoAbort ab;
      ab.code = CLS_ERROR_BAD_COMPRESSED_DATA;
      throw ab;
    }
  }

  uint8_t read_u8_req() {
    uint8_t b = 0;
    read_required(&b, 1);
    return b;
  }

  uint32_t read_u32_req() {
    uint8_t b[4];
    read_required(b, 4);
    return read_le32(b);
  }
};

/*
 * Check whether cleaned Base64 data (excluding trailing '=') looks like real
 * Base64 rather than smooth ASCII-range pixels (e.g. kodim03.rgb24), hex
 * hashes, repeated URL paths (/www/www/...), or plain lowercase prose.
 */
bool is_likely_base64_payload(const uint8_t *clean, size_t len, bool strict) {
  while (len > 0 && clean[len - 1] == '=')
    --len;
  if (len == 0)
    return false;

  uint64_t seen_lo = 0, seen_hi = 0;
  uint8_t class_mask = 0;
  bool all_hex = true;
  uint8_t first = clean[0];
  size_t same_as_first = 0;
  size_t slash_or_sym = 0;

  for (size_t i = 0; i < len; ++i) {
    uint8_t c = clean[i];
    if (c < 64)
      seen_lo |= (1ULL << c);
    else if (c < 128)
      seen_hi |= (1ULL << (c - 64));

    uint8_t cc = g_lut.case_cls[c];
    class_mask |= (cc & 7U);
    if ((cc & 8U) == 0)
      all_hex = false;
    if (c == first)
      ++same_as_first;
    if (c == '/' || c == '\\')
      ++slash_or_sym;
  }

  if (all_hex)
    return false;

  /* Count distinct characters across 0..127 using 64-bit popcount */
  unsigned distinct = 0;
  for (uint64_t v = seen_lo; v; v &= (v - 1))
    ++distinct;
  for (uint64_t v = seen_hi; v; v &= (v - 1))
    ++distinct;

  unsigned n_classes = ((class_mask & 1U) != 0) + ((class_mask & 2U) != 0) +
                       ((class_mask & 4U) != 0);

  if (strict) {
    /*
     * Strict guard against smooth RGB/ASCII pixel gradients (1 case only),
     * repetitive words/paths (/www/www/...), and short tokens.
     */
    if (n_classes < 2)
      return false;
    if (distinct < 16)
      return false;
    if (n_classes == 2 && distinct < 20)
      return false;
    if (same_as_first * 2 > len)
      return false;
    if (slash_or_sym * 6 > len)
      return false;
  } else {
    if (distinct < 8)
      return false;
    if (slash_or_sym * 4 > len)
      return false;
  }
  return true;
}

/* Convert URL-safe '-_' -> '+/' in place inside clean scratch buffer. */
void normalize_urlsafe_to_std(uint8_t *buf, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    if (buf[i] == '-')
      buf[i] = '+';
    else if (buf[i] == '_')
      buf[i] = '/';
  }
}

/*
 * Fast direct Base64 text reconstruction helper used both by cls_b64_decompress
 * AND by the compressor's mandatory 100%-lossless self-verification check.
 */
void reconstruct_b64_slice(const uint8_t *raw, size_t raw_len, uint8_t flags,
                           uint8_t wrap_width, const uint8_t *indent,
                           uint8_t indent_len, uint8_t tail_char,
                           std::vector<uint8_t> &clean_tmp,
                           std::vector<uint8_t> &out_tmp) {
  size_t full_b64_len = ((raw_len + 2U) / 3U) * 4U;
  clean_tmp.resize(full_b64_len + 4U);

  size_t enc_len = 0;
  base64_encode((const char *)raw, raw_len, (char *)&clean_tmp[0], &enc_len, 0);

  if ((flags & B64F_URLSAFE) != 0) {
    for (size_t i = 0; i < enc_len; ++i) {
      if (clean_tmp[i] == '+')
        clean_tmp[i] = '-';
      else if (clean_tmp[i] == '/')
        clean_tmp[i] = '_';
    }
  }

  size_t eq_len = 0;
  while (enc_len > eq_len && clean_tmp[enc_len - 1U - eq_len] == '=')
    ++eq_len;

  if ((flags & B64F_HAS_TAIL_BITS) != 0 && enc_len > eq_len) {
    clean_tmp[enc_len - 1U - eq_len] = tail_char;
  }

  if ((flags & B64F_PADDED) == 0 && (raw_len % 3U) != 0) {
    enc_len -= eq_len;
  }

  out_tmp.clear();
  if ((flags & B64F_JSON_ESC_SLASH) != 0) {
    out_tmp.reserve(enc_len + enc_len / 16U + 8U);
    for (size_t i = 0; i < enc_len; ++i) {
      uint8_t c = clean_tmp[i];
      if (c == '/') {
        out_tmp.push_back('\\');
        out_tmp.push_back('/');
      } else {
        out_tmp.push_back(c);
      }
    }
    return;
  }

  if (wrap_width > 0) {
    const uint8_t eol_len = (flags & B64F_CRLF) ? 2U : 1U;
    size_t n_wraps = (enc_len > 0) ? ((enc_len - 1U) / wrap_width) : 0U;
    out_tmp.reserve(enc_len + n_wraps * ((size_t)eol_len + indent_len));
    for (size_t off = 0; off < enc_len; off += wrap_width) {
      if (off > 0) {
        if ((flags & B64F_CRLF) != 0)
          out_tmp.push_back('\r');
        out_tmp.push_back('\n');
        if (indent_len > 0)
          out_tmp.insert(out_tmp.end(), indent, indent + indent_len);
      }
      size_t take = std::min((size_t)wrap_width, enc_len - off);
      out_tmp.insert(out_tmp.end(), &clean_tmp[off], &clean_tmp[off] + take);
    }
    return;
  }

  out_tmp.assign(&clean_tmp[0], &clean_tmp[0] + enc_len);
}

struct ParsedB64 {
  size_t end_pos;
  bool incomplete_at_eof; /* hit buffer end without closing boundary when !eof */
  bool did_split;         /* stopped early at clean checkpoint on huge single-line blob */
  uint8_t flags;
  uint8_t wrap_width;
  uint8_t indent_len;
  uint8_t indent[B64_MAX_INDENT];
  uint8_t tail_char;
  std::vector<uint8_t> raw;
};

bool try_parse_b64_run(const uint8_t *data, size_t n, size_t start,
                       bool stream_eof, const Base64Opts &opts,
                       bool is_split_cont, uint8_t cont_flags,
                       ParsedB64 &res, std::vector<uint8_t> &clean_buf,
                       std::vector<uint8_t> &ver_clean,
                       std::vector<uint8_t> &ver_out) {
  res.incomplete_at_eof = false;
  res.did_split = false;
  if (!is_split_cont && start > 0 &&
      (g_lut.cls[data[start - 1]] & CK_B_BEFORE) == 0) {
    return false;
  }

  const size_t split_target =
      std::max<size_t>(65536U, std::min<size_t>(B64_SPLIT_CLEAN, opts.blk_size / 3U)) &
      ~(size_t)3U;

  bool url_seen = is_split_cont ? ((cont_flags & B64F_URLSAFE) != 0) : false;
  bool std_seen = is_split_cont ? ((cont_flags & B64F_URLSAFE) == 0) : false;
  bool json_esc =
      is_split_cont ? ((cont_flags & B64F_JSON_ESC_SLASH) != 0) : false;

  uint8_t wrap_width = 0;
  bool has_wrap = false;
  bool is_crlf = false;
  uint8_t indent_len = 0;
  uint8_t indent[B64_MAX_INDENT];
  uint32_t eq_count = 0;
  size_t cur_line_clean = 0;
  size_t cur_line_clean_start = 0;
  size_t last_safe_wrap_pos = 0;
  size_t last_safe_wrap_clean = 0;
  size_t last_safe_split_pos = 0;

  clean_buf.clear();
  size_t pos = start;
  bool hit_buf_end = false;

  while (pos < n) {
    /* Stop cleanly at split checkpoint if a huge single blob fills memory */
    if (!has_wrap && clean_buf.size() >= split_target &&
        (clean_buf.size() & 3U) == 0 && (pos + 256U) <= n &&
        (is_any_b64_data(data[pos]) || data[pos] == '\\')) {
      last_safe_split_pos = pos;
      break;
    }
    if (has_wrap && wrap_width > 0 && cur_line_clean == 0 &&
        clean_buf.size() >= split_target && (clean_buf.size() & 3U) == 0 &&
        last_safe_wrap_pos > start && (pos + 256U) <= n) {
      pos = last_safe_wrap_pos;
      clean_buf.resize(last_safe_wrap_clean);
      break;
    }

    uint8_t b = data[pos];
    if (g_lut.cls[b] & CK_ALNUM) {
      clean_buf.push_back(b);
      ++cur_line_clean;
      ++pos;
    } else if (g_lut.cls[b] & CK_STD_SYM) {
      if (url_seen)
        break;
      std_seen = true;
      clean_buf.push_back(b);
      ++cur_line_clean;
      ++pos;
    } else if (g_lut.cls[b] & CK_URL_SYM) {
      if (!opts.allow_url || std_seen)
        break;
      url_seen = true;
      clean_buf.push_back(b);
      ++cur_line_clean;
      ++pos;
    } else if (b == '\\' && !url_seen && !has_wrap) {
      if (pos + 1 >= n) {
        if (!stream_eof)
          hit_buf_end = true;
        break;
      }
      if (data[pos + 1] != '/')
        break;
      json_esc = true;
      std_seen = true;
      clean_buf.push_back('/');
      ++cur_line_clean;
      pos += 2;
    } else if (b == '=') {
      size_t eqp = pos;
      while (eqp < n && data[eqp] == '=' && eq_count < 2) {
        clean_buf.push_back('=');
        ++cur_line_clean;
        ++eq_count;
        ++eqp;
      }
      if (eqp == n && !stream_eof && eq_count < 2) {
        hit_buf_end = true;
        break;
      }
      pos = eqp;
      break;
    } else if (opts.allow_wrap && !json_esc && !is_split_cont &&
               (b == '\n' || b == '\r')) {
      /*
       * Potential line-wrapped Base64 (e.g. 64 or 76 chars + LF/CRLF + indent).
       * Require line length >= 16 and uniform length/EOL/indent across lines.
       */
      if (cur_line_clean < 16 || cur_line_clean > 255)
        break;

      bool line_crlf = false;
      size_t eol_len = 0;
      if (b == '\r') {
        if (pos + 1 >= n) {
          if (!stream_eof)
            hit_buf_end = true;
          break;
        }
        if (data[pos + 1] != '\n')
          break;
        line_crlf = true;
        eol_len = 2;
      } else {
        line_crlf = false;
        eol_len = 1;
      }

      if (!has_wrap) {
        if (cur_line_clean < 16 || cur_line_clean > 255)
          break;
      } else {
        if (cur_line_clean != wrap_width || line_crlf != is_crlf)
          break;
      }

      size_t next_pos = pos + eol_len;
      size_t ind_start = next_pos;
      while (next_pos < n && (data[next_pos] == ' ' || data[next_pos] == '\t'))
        ++next_pos;
      if (next_pos == n && !stream_eof) {
        hit_buf_end = true;
        break;
      }
      size_t cur_ind_len = next_pos - ind_start;
      if (cur_ind_len > B64_MAX_INDENT)
        break;

      if (!has_wrap) {
        wrap_width = (uint8_t)cur_line_clean;
        is_crlf = line_crlf;
        indent_len = (uint8_t)cur_ind_len;
        if (indent_len > 0)
          memcpy(indent, data + ind_start, indent_len);
      } else {
        if (cur_ind_len != indent_len ||
            (indent_len > 0 && memcmp(indent, data + ind_start, indent_len) != 0)) {
          break;
        }
      }

      if (next_pos >= n)
        break;
      uint8_t nb = data[next_pos];
      bool next_is_b64 = (g_lut.cls[nb] & CK_ALNUM) != 0 ||
                         (!url_seen && (g_lut.cls[nb] & CK_STD_SYM) != 0) ||
                         (opts.allow_url && !std_seen &&
                          (g_lut.cls[nb] & CK_URL_SYM) != 0);
      if (!next_is_b64)
        break;

      has_wrap = true;
      if ((clean_buf.size() & 3U) == 0) {
        last_safe_wrap_pos = pos;
        last_safe_wrap_clean = clean_buf.size();
      }
      cur_line_clean = 0;
      cur_line_clean_start = clean_buf.size();
      pos = next_pos;
    } else {
      break;
    }
  }

  (void)cur_line_clean_start;

  if (pos >= n && !stream_eof) {
    hit_buf_end = true;
  }
  if (hit_buf_end) {
    res.incomplete_at_eof = true;
    return false;
  }

  size_t clean_len = clean_buf.size();
  size_t min_needed = is_split_cont ? 4U : opts.min_run;
  if (clean_len < min_needed)
    return false;

  bool closed_cleanly = (pos == n) || ((g_lut.cls[data[pos]] & CK_B_AFTER) != 0);
  if (last_safe_split_pos == 0 && !closed_cleanly)
    return false;

  if (eq_count > 0) {
    if ((clean_len & 3U) != 0)
      return false;
  } else {
    if ((clean_len & 3U) == 1U)
      return false;
  }

  if (!is_split_cont &&
      !is_likely_base64_payload(&clean_buf[0], clean_len, opts.strict_mode)) {
    return false;
  }

  /* Prepare padded std Base64 copy in ver_clean to decode via libbase64 */
  size_t pad_needed = (4U - (clean_len & 3U)) & 3U;
  ver_clean.resize(clean_len + pad_needed);
  memcpy(&ver_clean[0], &clean_buf[0], clean_len);
  for (size_t k = 0; k < pad_needed; ++k)
    ver_clean[clean_len + k] = '=';
  if (url_seen)
    normalize_urlsafe_to_std(&ver_clean[0], ver_clean.size());

  size_t max_dec = ((ver_clean.size() + 3U) / 4U) * 3U + 4U;
  res.raw.resize(max_dec);
  size_t raw_len = 0;
  int dec_ok = base64_decode((const char *)&ver_clean[0], ver_clean.size(),
                             (char *)&res.raw[0], &raw_len, 0);
  if (dec_ok != 1 || raw_len == 0 || raw_len > B64_MAX_BLK)
    return false;
  res.raw.resize(raw_len);

  /* Detect non-zero unused low bits in final padded Base64 digit */
  uint8_t flags = 0;
  if (url_seen)
    flags |= B64F_URLSAFE;
  if (eq_count > 0 || (raw_len % 3U) == 0)
    flags |= B64F_PADDED;
  if (has_wrap && is_crlf)
    flags |= B64F_CRLF;
  if (json_esc)
    flags |= B64F_JSON_ESC_SLASH;

  uint8_t tail_char = 0;
  if ((raw_len % 3U) != 0) {
    /* Re-encode to check canonical trailing character */
    ver_out.resize(((raw_len + 2U) / 3U) * 4U + 4U);
    size_t re_len = 0;
    base64_encode((const char *)&res.raw[0], raw_len, (char *)&ver_out[0],
                  &re_len, 0);
    size_t canon_eq = 0;
    while (canon_eq < re_len && ver_out[re_len - 1U - canon_eq] == '=')
      ++canon_eq;
    size_t last_idx = re_len - 1U - canon_eq;
    uint8_t canon_c = ver_out[last_idx];
    if (url_seen) {
      if (canon_c == '+')
        canon_c = '-';
      else if (canon_c == '/')
        canon_c = '_';
    }
    if (last_idx < clean_len && clean_buf[last_idx] != canon_c) {
      flags |= B64F_HAS_TAIL_BITS;
      tail_char = clean_buf[last_idx];
    }
  }

  /* Mandatory strict round-trip verification against original slice */
  reconstruct_b64_slice(&res.raw[0], raw_len, flags, has_wrap ? wrap_width : 0,
                        indent, has_wrap ? indent_len : 0, tail_char, ver_clean,
                        ver_out);
  size_t orig_len = pos - start;
  if (ver_out.size() != orig_len ||
      memcmp(&ver_out[0], data + start, orig_len) != 0) {
    return false;
  }

  res.end_pos = pos;
  res.did_split = (last_safe_split_pos != 0);
  res.flags = flags;
  res.wrap_width = has_wrap ? wrap_width : 0;
  res.indent_len = has_wrap ? indent_len : 0;
  if (res.indent_len > 0)
    memcpy(res.indent, indent, res.indent_len);
  res.tail_char = tail_char;
  return true;
}

int cls_b64_compress(CLS_CALLBACK *callback, void *instance) {
  try {
    char param_str[CLS_MAX_PARAMSTR_SIZE] = "";
    int rc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;

    Base64Opts opts;
    if (!parse_b64_opts(param_str, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;

    ClsIo io(callback, instance);
    uint8_t hdr[5] = {B64P_MAGIC_0, B64P_MAGIC_1, B64P_MAGIC_2, B64P_MAGIC_3,
                      B64P_FMT_VER};
    io.write_bytes(hdr, sizeof(hdr));

    std::unique_ptr<uint8_t[]> buf(new uint8_t[opts.blk_size]);
    size_t used = 0;
    bool eof = false;

    std::vector<uint8_t> lit;
    lit.reserve(65536);

    ParsedB64 parsed;
    std::vector<uint8_t> clean_buf;
    std::vector<uint8_t> ver_clean;
    std::vector<uint8_t> ver_out;

    /* Tracks continuation after splitting a huge single-line Base64 blob (> 4 MiB) */
    bool cont_singleline = false;
    uint8_t cont_flags = 0;

    auto flush_lit = [&]() {
      if (!lit.empty()) {
        io.write_u8(REC_LITERAL);
        io.write_u32((uint32_t)lit.size());
        io.write_bytes(&lit[0], lit.size());
        lit.clear();
      }
    };

    for (;;) {
      if (!eof && used < opts.blk_size) {
        size_t got = io.read_exact(&buf[0] + used, opts.blk_size - used);
        used += got;
        if (used < opts.blk_size)
          eof = true;
      }
      if (used == 0 && eof)
        break;

      /*
       * Reserve a safe tail guard when !eof so runs starting near the end of
       * the buffer carry cleanly into the next full window without splitting.
       */
      size_t guard = std::min<size_t>(opts.blk_size / 2U, (size_t)opts.min_run * 8U + 16384U);
      size_t safe_end = eof ? used : (used > guard ? used - guard : 0);

      size_t i = 0;
      while (i < safe_end) {
        if (cont_singleline) {
          bool ok = try_parse_b64_run(&buf[0], used, i, eof, opts, true,
                                      cont_flags, parsed, clean_buf, ver_clean,
                                      ver_out);
          if (!ok && parsed.incomplete_at_eof) {
            break;
          }
          cont_singleline = false;
          if (ok) {
            flush_lit();
            io.write_u8(REC_BASE64);
            io.write_u8(parsed.flags);
            io.write_u8(parsed.wrap_width);
            io.write_u8(parsed.indent_len);
            if (parsed.indent_len > 0)
              io.write_bytes(parsed.indent, parsed.indent_len);
            if ((parsed.flags & B64F_HAS_TAIL_BITS) != 0)
              io.write_u8(parsed.tail_char);
            io.write_u32((uint32_t)parsed.raw.size());
            io.write_bytes(&parsed.raw[0], parsed.raw.size());

            i = parsed.end_pos;
            if (parsed.did_split && i < used && parsed.wrap_width == 0) {
              cont_singleline = true;
              cont_flags = parsed.flags;
            }
            continue;
          }
        }

        uint8_t b = buf[i];
        if (!is_any_b64_data(b) ||
            (i > 0 && (g_lut.cls[buf[i - 1]] & CK_B_BEFORE) == 0)) {
          lit.push_back(b);
          if (lit.size() >= opts.blk_size)
            flush_lit();
          ++i;
          continue;
        }

        /* Quick lookahead before running full parser */
        size_t q = i + 1;
        size_t max_q = std::min(used, i + 16U);
        while (q < max_q && is_any_b64_data(buf[q]))
          ++q;
        if (q - i < 16U) {
          /* Unless JSON \/ escapes appear inside first 16 bytes */
          if (!(buf[q < used ? q : i] == '\\' && q + 1 < used &&
                buf[q + 1] == '/')) {
            lit.insert(lit.end(), &buf[i], &buf[q]);
            if (lit.size() >= opts.blk_size)
              flush_lit();
            i = q;
            continue;
          }
        }

        bool ok = try_parse_b64_run(&buf[0], used, i, eof, opts, false, 0,
                                    parsed, clean_buf, ver_clean, ver_out);
        if (!ok && parsed.incomplete_at_eof) {
          /* Only wait for more data if buffer isn't already completely packed at i==0 */
          if (i > 0)
            break;
        }

        if (ok) {
          flush_lit();
          io.write_u8(REC_BASE64);
          io.write_u8(parsed.flags);
          io.write_u8(parsed.wrap_width);
          io.write_u8(parsed.indent_len);
          if (parsed.indent_len > 0)
            io.write_bytes(parsed.indent, parsed.indent_len);
          if ((parsed.flags & B64F_HAS_TAIL_BITS) != 0)
            io.write_u8(parsed.tail_char);
          io.write_u32((uint32_t)parsed.raw.size());
          io.write_bytes(&parsed.raw[0], parsed.raw.size());

          i = parsed.end_pos;
          if (parsed.did_split && i < used && parsed.wrap_width == 0) {
            cont_singleline = true;
            cont_flags = parsed.flags;
          }
          continue;
        }

        /* Skip past candidate token up to non-Base64 separator */
        size_t skip_end = i + 1;
        while (skip_end < safe_end &&
               (is_any_b64_data(buf[skip_end]) || buf[skip_end] == '\\' ||
                buf[skip_end] == '=')) {
          ++skip_end;
        }
        lit.insert(lit.end(), &buf[i], &buf[skip_end]);
        if (lit.size() >= opts.blk_size)
          flush_lit();
        i = skip_end;
      }

      if (eof && i >= used)
        break;

      if (i > 0) {
        size_t rem = used - i;
        if (rem > 0)
          memmove(&buf[0], &buf[0] + i, rem);
        used = rem;
      }
      if (lit.size() >= opts.blk_size)
        flush_lit();
    }

    flush_lit();
    io.write_u8(REC_EOF);
    io.flush();
    return CLS_OK;
  } catch (const B64IoAbort &ab) {
    return ab.code;
  } catch (const std::bad_alloc &) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    return CLS_ERROR_GENERAL;
  }
}

int cls_b64_decompress(CLS_CALLBACK *callback, void *instance) {
  try {
    ClsIo io(callback, instance);

    uint8_t hdr[5];
    io.read_required(hdr, sizeof(hdr));
    if (hdr[0] != B64P_MAGIC_0 || hdr[1] != B64P_MAGIC_1 ||
        hdr[2] != B64P_MAGIC_2 || hdr[3] != B64P_MAGIC_3 ||
        hdr[4] != B64P_FMT_VER) {
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }

    std::vector<uint8_t> raw;
    std::vector<uint8_t> clean_tmp;
    std::vector<uint8_t> out_tmp;
    uint8_t indent[B64_MAX_INDENT];

    for (;;) {
      uint8_t rec = io.read_u8_req();
      if (rec == REC_EOF) {
        uint8_t extra = 0;
        int er = (*callback)(instance, CLS_PARTIAL_READ, &extra, 1);
        if (er < 0)
          return er;
        if (er > 0)
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        io.flush();
        return CLS_OK;
      }

      if (rec == REC_LITERAL) {
        uint32_t len = io.read_u32_req();
        if (len > B64_MAX_BLK)
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        if (len > 0) {
          raw.resize(len);
          io.read_required(&raw[0], len);
          io.write_bytes(&raw[0], len);
        }
      } else if (rec == REC_BASE64) {
        uint8_t flags = io.read_u8_req();
        uint8_t wrap_width = io.read_u8_req();
        uint8_t indent_len = io.read_u8_req();

        if ((flags & ~B64F_VALID_MASK) != 0)
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        if ((flags & B64F_URLSAFE) != 0 && (flags & B64F_JSON_ESC_SLASH) != 0)
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        if (wrap_width > 0 && ((flags & B64F_JSON_ESC_SLASH) != 0 || wrap_width < 16U))
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        if (wrap_width == 0 && ((flags & B64F_CRLF) != 0 || indent_len > 0))
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        if (indent_len > B64_MAX_INDENT)
          return CLS_ERROR_BAD_COMPRESSED_DATA;

        if (indent_len > 0)
          io.read_required(indent, indent_len);

        uint8_t tail_char = 0;
        if ((flags & B64F_HAS_TAIL_BITS) != 0) {
          tail_char = io.read_u8_req();
          if (!is_valid_b64_char_for(tail_char, (flags & B64F_URLSAFE) != 0))
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        }

        uint32_t raw_len = io.read_u32_req();
        if (raw_len == 0 || raw_len > B64_MAX_BLK)
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        if ((flags & B64F_HAS_TAIL_BITS) != 0 && (raw_len % 3U) == 0)
          return CLS_ERROR_BAD_COMPRESSED_DATA;

        raw.resize(raw_len);
        io.read_required(&raw[0], raw_len);

        reconstruct_b64_slice(&raw[0], raw_len, flags, wrap_width, indent,
                              indent_len, tail_char, clean_tmp, out_tmp);
        if (!out_tmp.empty())
          io.write_bytes(&out_tmp[0], out_tmp.size());
      } else {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
    }
  } catch (const B64IoAbort &ab) {
    return ab.code;
  } catch (const std::bad_alloc &) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }
}

} /* namespace */

extern "C" CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback,
                                          void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT: {
    /*
     * Warm up libbase64 runtime CPUID dispatch once during CLS_INIT before any
     * multi-threaded 4x4:base64 workers execute concurrently.
     */
    struct base64_state st;
    base64_stream_encode_init(&st, 0);
    callback(instance, CLS_ID, (void *)"cls.base64.10", 0);
    callback(instance, CLS_VERSION, (void *)"1.0.0", 0);
    (void)callback(instance, CLS_DESC, (void *)"Lossless inline Base64 stream decoder/restorer", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mbase64[:b=256k..64m][:min=32..65536]  (default b=8m, min=128)", 0);
    callback(instance, CLS_THREAD_SAFE, NULL, 1);
    return CLS_OK;
  }

  case CLS_DONE:
  case CLS_FLUSH:
    return CLS_OK;

  case CLS_PREPARE_METHOD: {
    char param_str[CLS_MAX_PARAMSTR_SIZE] = "";
    int rc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;

    Base64Opts opts;
    if (!parse_b64_opts(param_str, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;

    uint64_t mem = (uint64_t)opts.blk_size * 2ULL + (8ULL << 20);
    if (mem > (uint64_t)INT_MAX)
      mem = (uint64_t)INT_MAX;
    callback(instance, CLS_MEMORY, NULL, (int)mem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, (int)(16ULL << 20));
    return CLS_OK;
  }

  case CLS_COMPRESS:
    return cls_b64_compress(callback, instance);

  case CLS_DECOMPRESS:
    return cls_b64_decompress(callback, instance);

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
