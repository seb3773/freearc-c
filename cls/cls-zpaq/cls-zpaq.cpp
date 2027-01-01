/*
 * cls-zpaq.cpp - 64-bit FreeArc CLS v0.10 streaming ZPAQ plugin (Win64 & Linux)
 * Built on Matt Mahoney's libzpaq v7.12 (public domain).
 */

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>

#include "cls.h"
#include "libzpaq.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

namespace {

struct ZpaqLibException {
  int code;
  char msg[256];
};

struct ZpaqIoAbort {
  int code;
};

struct ZpaqOpts {
  int level;            /* 0..5 (default 3) */
  int block_exp;        /* 0..8 -> (1 << block_exp) MiB (default 4 = 16 MiB) */
  size_t block_bytes;   /* exact max block bytes */
  int sha1;             /* 1 (default) or 0 */
  char custom[128];     /* optional raw libzpaq method string, e.g. x4.3ci1 */
};

class ClsZpaqReader : public libzpaq::Reader {
  CLS_CALLBACK *cb_;
  void *inst_;
  unsigned char buf_[65536];
  int pos_;
  int len_;
  bool eof_;
  size_t bytes_read_;

  bool refill() {
    if (eof_)
      return false;
    int r = cb_(inst_, CLS_PARTIAL_READ, buf_, (int)sizeof(buf_));
    if (r < 0) {
      ZpaqIoAbort abort_ex;
      abort_ex.code = r;
      throw abort_ex;
    }
    if (r == 0) {
      eof_ = true;
      pos_ = 0;
      len_ = 0;
      return false;
    }
    bytes_read_ += (size_t)r;
    pos_ = 0;
    len_ = r;
    return true;
  }

public:
  ClsZpaqReader(CLS_CALLBACK *cb, void *inst)
      : cb_(cb), inst_(inst), pos_(0), len_(0), eof_(false), bytes_read_(0) {}

  size_t bytes_read() const { return bytes_read_; }
  size_t logical_pos() const { return bytes_read_ - (size_t)(len_ - pos_); }

  int get() override {
    if (pos_ >= len_ && !refill())
      return -1;
    return buf_[pos_++];
  }

  int read(char *out, int n) override {
    int total = 0;
    while (total < n) {
      if (pos_ < len_) {
        int avail = len_ - pos_;
        int take = (n - total < avail) ? (n - total) : avail;
        memcpy(out + total, buf_ + pos_, (size_t)take);
        pos_ += take;
        total += take;
      } else if (!refill()) {
        break;
      }
    }
    return total;
  }
};

class ClsZpaqWriter : public libzpaq::Writer {
  CLS_CALLBACK *cb_;
  void *inst_;
  unsigned char buf_[65536];
  size_t used_;
  uint64_t block_written_;
  uint64_t max_block_out_;
  int io_err_;

  void write_direct(const char *src, size_t n) {
    if (max_block_out_ > 0 && n > max_block_out_ - block_written_) {
      ZpaqIoAbort abort_ex;
      abort_ex.code = CLS_ERROR_BAD_COMPRESSED_DATA;
      throw abort_ex;
    }
    block_written_ += (uint64_t)n;
    size_t off = 0;
    while (off < n) {
      int chunk = (n - off > (size_t)1048576) ? 1048576 : (int)(n - off);
      int w = cb_(inst_, CLS_FULL_WRITE, (void *)(src + off), chunk);
      if (w != chunk) {
        io_err_ = (w < 0) ? w : CLS_ERROR_WRITE;
        ZpaqIoAbort abort_ex;
        abort_ex.code = io_err_;
        throw abort_ex;
      }
      off += (size_t)chunk;
    }
  }

public:
  ClsZpaqWriter(CLS_CALLBACK *cb, void *inst, uint64_t max_block_out = 0)
      : cb_(cb), inst_(inst), used_(0), block_written_(0),
        max_block_out_(max_block_out), io_err_(0) {}

  int io_err() const { return io_err_; }
  void reset_block_out() { block_written_ = 0; }

  void put(int c) override {
    buf_[used_++] = (unsigned char)c;
    if (used_ == sizeof(buf_))
      flush();
  }

  void write(const char *src, int n) override {
    if (n <= 0)
      return;
    if (used_ > 0 && used_ + (size_t)n <= sizeof(buf_)) {
      memcpy(buf_ + used_, src, (size_t)n);
      used_ += (size_t)n;
      return;
    }
    flush();
    if ((size_t)n >= sizeof(buf_)) {
      write_direct(src, (size_t)n);
    } else {
      memcpy(buf_, src, (size_t)n);
      used_ = (size_t)n;
    }
  }

  void flush() {
    if (used_ > 0) {
      size_t n = used_;
      used_ = 0;
      write_direct((const char *)buf_, n);
    }
  }
};

int parse_int_in_range(const char *s, int lo, int hi, int *out) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  long v = strtol(s, &endp, 10);
  if (endp == s || *endp != '\0' || v < lo || v > hi)
    return 0;
  *out = (int)v;
  return 1;
}

int parse_block_size(const char *s, int *out_exp, size_t *out_bytes) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s)
    return 0;

  size_t bytes = 0;
  if (*endp == '\0') {
    if (v <= 8ULL) {
      *out_exp = (int)v;
      *out_bytes = ((size_t)1048576 << (int)v) - 4096;
      return 1;
    }
    return 0;
  }

  char unit = (char)tolower((unsigned char)*endp);
  if ((unit == 'k' || unit == 'm') && endp[1] == '\0') {
    bytes = (size_t)v * (unit == 'k' ? (size_t)1024 : (size_t)1048576);
  } else if ((unit == 'k' || unit == 'm') &&
             tolower((unsigned char)endp[1]) == 'b' && endp[2] == '\0') {
    bytes = (size_t)v * (unit == 'k' ? (size_t)1024 : (size_t)1048576);
  } else {
    return 0;
  }

  if (bytes < 65536 || bytes > (size_t)256 * 1048576)
    return 0;

  /* Map byte target to block_exp 0..8 matching libzpaq block limits */
  int exp = 0;
  while (exp < 8 && (((size_t)1048576 << exp) - 4096) < bytes)
    exp++;
  *out_exp = exp;
  *out_bytes = (bytes <= ((size_t)1048576 << exp) - 4096)
                   ? bytes
                   : (((size_t)1048576 << exp) - 4096);
  return 1;
}

bool valid_zpaq_custom_method(const char *m) {
  if (!m || !*m)
    return false;
  if (strchr("012345xciawmst", m[0]) == NULL)
    return false;
  for (const char *p = m; *p; ++p) {
    unsigned char ch = (unsigned char)*p;
    if (!(isalnum(ch) || ch == '.' || ch == ','))
      return false;
  }
  /* CLS-P1-10: libzpaq compressBlock('x'...) expects args[0] in 0..8 and optional args[1] in 0..7 */
  if (m[0] == 'x') {
    const char *p = m + 1;
    if (*p && isdigit((unsigned char)*p)) {
      char *endp = NULL;
      long a0 = strtol(p, &endp, 10);
      if (a0 < 0 || a0 > 8)
        return false;
      p = endp;
      if (*p == '.') {
        ++p;
        if (!isdigit((unsigned char)*p))
          return false;
        long a1 = strtol(p, &endp, 10);
        if (a1 < 0 || a1 > 7)
          return false;
      }
    }
  }
  return true;
}

int parse_zpaq_opts(const char *param_str, ZpaqOpts *opts) {
  opts->level = 3;
  opts->block_exp = 4; /* 16 MiB default */
  opts->block_bytes = ((size_t)1048576 << 4) - 4096;
  opts->sha1 = 1;
  opts->custom[0] = '\0';

  if (!param_str || !*param_str)
    return 1;

  char copy[512];
  size_t plen = strlen(param_str);
  if (plen >= sizeof(copy))
    return 0;
  memcpy(copy, param_str, plen + 1);

  char *p = copy;
  while (*p) {
    while (*p == ':' || *p == ' ' || *p == '\t')
      p++;
    if (!*p)
      break;
    char *tok = p;
    while (*p && *p != ':' && *p != ' ' && *p != '\t')
      p++;
    if (*p)
      *p++ = '\0';

    if (tok[0] == '-')
      tok++;

    if (strncmp(tok, "l=", 2) == 0) {
      if (!parse_int_in_range(tok + 2, 0, 5, &opts->level))
        return 0;
    } else if (tok[0] == 'l' && isdigit((unsigned char)tok[1])) {
      if (!parse_int_in_range(tok + 1, 0, 5, &opts->level))
        return 0;
    } else if (isdigit((unsigned char)tok[0])) {
      if (!parse_int_in_range(tok, 0, 5, &opts->level))
        return 0;
    } else if (strncmp(tok, "b=", 2) == 0) {
      if (!parse_block_size(tok + 2, &opts->block_exp, &opts->block_bytes))
        return 0;
    } else if (tok[0] == 'b' && isdigit((unsigned char)tok[1])) {
      if (!parse_block_size(tok + 1, &opts->block_exp, &opts->block_bytes))
        return 0;
    } else if (strcmp(tok, "nosha1") == 0 || strcmp(tok, "sha1=0") == 0) {
      opts->sha1 = 0;
    } else if (strcmp(tok, "sha1") == 0 || strcmp(tok, "sha1=1") == 0) {
      opts->sha1 = 1;
    } else if (strncmp(tok, "x=", 2) == 0 || strncmp(tok, "m=", 2) == 0) {
      const char *m = tok + 2;
      if (!valid_zpaq_custom_method(m) || strlen(m) >= sizeof(opts->custom))
        return 0;
      strcpy(opts->custom, m);
    } else {
      return 0;
    }
  }
  return 1;
}

void build_method_str(const ZpaqOpts &opts, char *out, size_t cap) {
  if (opts.custom[0] != '\0') {
    snprintf(out, cap, "%s", opts.custom);
  } else {
    snprintf(out, cap, "%d%d", opts.level, opts.block_exp);
  }
}

uint32_t estimate_zpaq_mem(const ZpaqOpts &opts) {
  /* Approximate peak per-stream memory for ZPAQ levels 0..5 at block_bytes */
  size_t blk = opts.block_bytes + 4096;
  size_t mult = 2;
  if (opts.level == 1)
    mult = 2;
  else if (opts.level == 2)
    mult = 5;
  else if (opts.level == 3)
    mult = 6;
  else if (opts.level >= 4)
    mult = 9;
  uint64_t est = (uint64_t)blk * (uint64_t)mult;
  if (est > (uint64_t)0x7fffffffU)
    est = (uint64_t)0x7fffffffU;
  return (uint32_t)est;
}

int cls_zpaq_compress(CLS_CALLBACK *callback, void *instance) {
  char param_str[CLS_MAX_PARAMSTR_SIZE] = "";
  int prc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
  if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
    return prc;

  ZpaqOpts opts;
  if (!parse_zpaq_opts(param_str, &opts))
    return CLS_ERROR_INVALID_COMPRESSOR;

  char method_str[128];
  build_method_str(opts, method_str, sizeof(method_str));

  ClsZpaqWriter writer(callback, instance);
  try {
    ClsZpaqReader reader(callback, instance);

    char chunk[65536];
    libzpaq::StringBuffer sb;
    bool more = true;
    bool wrote_block = false;

    while (more) {
      sb.resize(0);
      size_t cur = 0;
      while (cur < opts.block_bytes) {
        size_t want = opts.block_bytes - cur;
        if (want > sizeof(chunk))
          want = sizeof(chunk);
        int got = reader.read(chunk, (int)want);
        if (got <= 0) {
          more = false;
          break;
        }
        sb.write(chunk, got);
        cur += (size_t)got;
      }
      if (sb.size() > 0) {
        libzpaq::compressBlock(&sb, &writer, method_str, NULL, NULL,
                               opts.sha1 != 0);
        wrote_block = true;
      }
    }
    if (!wrote_block) {
      sb.resize(0);
      libzpaq::compressBlock(&sb, &writer, method_str, NULL, NULL,
                             opts.sha1 != 0);
    }
    writer.flush();
    return writer.io_err() != 0 ? writer.io_err() : CLS_OK;
  } catch (const ZpaqIoAbort &abort_ex) {
    return abort_ex.code;
  } catch (const ZpaqLibException &lib_ex) {
    if (writer.io_err() != 0)
      return writer.io_err();
    return (lib_ex.code == CLS_ERROR_NOT_ENOUGH_MEMORY)
               ? CLS_ERROR_NOT_ENOUGH_MEMORY
               : CLS_ERROR_INVALID_COMPRESSOR;
  } catch (const std::bad_alloc &) {
    if (writer.io_err() != 0)
      return writer.io_err();
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    if (writer.io_err() != 0)
      return writer.io_err();
    return CLS_ERROR_GENERAL;
  }
}

int cls_zpaq_decompress(CLS_CALLBACK *callback, void *instance) {
  const uint64_t kMaxBlockOut = (256ULL << 20) + (1ULL << 20);
  const double kMaxBlockMem = (double)(512ULL << 20);
  ClsZpaqWriter writer(callback, instance, kMaxBlockOut);
  try {
    ClsZpaqReader reader(callback, instance);
    /* Bound each decoded ZPAQ block to 256 MiB + 1 MiB to block decompression bombs
     * (multi-block archives of any total size remain supported). */
    libzpaq::Decompresser d;
    d.setInput(&reader);
    bool found_block = false;
    size_t last_end = 0;
    double block_mem = 0.0;
    while (d.findBlock(&block_mem)) {
      if (block_mem > kMaxBlockMem)
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      found_block = true;
      writer.reset_block_out();
      bool found_seg = false;
      while (d.findFilename()) {
        found_seg = true;
        libzpaq::SHA1 sha1;
        char sha1out[21];
        memset(sha1out, 0, sizeof(sha1out));
        d.readComment();
        d.setOutput(&writer);
        d.setSHA1(&sha1);
        d.decompress();
        d.readSegmentEnd(sha1out);
        const char *digest = sha1.result();
        if (sha1out[0] == 1 && memcmp(digest, sha1out + 1, 20) != 0)
          return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      if (!found_seg)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      last_end = reader.logical_pos() - (size_t)d.buffered();
    }
    if (!found_block)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    if ((reader.logical_pos() - (size_t)d.buffered()) != last_end)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    writer.flush();
    return writer.io_err() != 0 ? writer.io_err() : CLS_OK;
  } catch (const ZpaqIoAbort &abort_ex) {
    return abort_ex.code;
  } catch (const ZpaqLibException &lib_ex) {
    /* libzpaq's x86_64 JIT flush1() catches ZpaqIoAbort and returns 3,
     * which surfaces here as ZpaqLibException; preserve the original I/O error. */
    if (writer.io_err() != 0)
      return writer.io_err();
    return (lib_ex.code == CLS_ERROR_NOT_ENOUGH_MEMORY)
               ? CLS_ERROR_NOT_ENOUGH_MEMORY
               : CLS_ERROR_BAD_COMPRESSED_DATA;
  } catch (const std::bad_alloc &) {
    if (writer.io_err() != 0)
      return writer.io_err();
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    if (writer.io_err() != 0)
      return writer.io_err();
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }
}

} /* namespace */

void libzpaq::error(const char *msg) {
  ZpaqLibException ex;
  ex.code = (msg && (strstr(msg, "Out of memory") || strstr(msg, "allocx failed")))
                ? CLS_ERROR_NOT_ENOUGH_MEMORY
                : CLS_ERROR_BAD_COMPRESSED_DATA;
  snprintf(ex.msg, sizeof(ex.msg), "%s", msg ? msg : "libzpaq error");
  throw ex;
}

extern "C" CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback,
                                          void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"cls.zpaq.libzpaq712", 0);
    callback(instance, CLS_VERSION, (void *)"7.12.0", 0);
    (void)callback(instance, CLS_DESC, (void *)"ZPAQ journaling/context-mixing compressor", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mzpaq[:l=0..5][:b=size][:x=method][:sha1|nosha1]  (default l=3, b=16m)", 0);
    callback(instance, CLS_THREAD_SAFE, NULL, 1);
    return CLS_OK;

  case CLS_DONE:
  case CLS_FLUSH:
    return CLS_OK;

  case CLS_PREPARE_METHOD: {
    char param_str[CLS_MAX_PARAMSTR_SIZE] = "";
    int rc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;

    ZpaqOpts opts;
    if (!parse_zpaq_opts(param_str, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;

    /* Validate custom method syntax early via compressBlock dry run? Done cleanly on valid prefix */
    int mem = (int)estimate_zpaq_mem(opts);
    callback(instance, CLS_MEMORY, NULL, mem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, mem);
    return CLS_OK;
  }

  case CLS_COMPRESS:
    return cls_zpaq_compress(callback, instance);

  case CLS_DECOMPRESS:
    return cls_zpaq_decompress(callback, instance);

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

