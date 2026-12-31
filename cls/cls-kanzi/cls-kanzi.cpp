/*
 * cls-kanzi.cpp - 64-bit FreeArc CLS v0.10 streaming Kanzi plugin (Win64 & Linux)
 * Built on Frederic Langlet's kanzi-cpp v2.6.0 (Apache License 2.0).
 */

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <new>
#include <string>
#include <vector>

#include "cls.h"
#include "Context.hpp"
#include "Error.hpp"
#include "util/lean_streams.hpp"
#include "entropy/EntropyEncoderFactory.hpp"
#include "io/CompressedInputStream.hpp"
#include "io/CompressedOutputStream.hpp"
#include "io/IOException.hpp"
#include "transform/TransformFactory.hpp"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

namespace {

static const int DEFAULT_KANZI_LEVEL = 6;
static const int DEFAULT_KANZI_BLOCK_SIZE = 16 * 1024 * 1024;
static const int MAX_CLS_KANZI_BLOCK_SIZE = 512 * 1024 * 1024;

struct KanziOpts {
  int level;            /* 0..9 (default 6) */
  int block_size;       /* 1024..512 MiB, multiple of 16 (default 16 MiB) */
  int checksum;         /* 0, 32 (default), or 64 */
  int skip_blocks;      /* 0 (default) or 1 */
  char transform[128];  /* empty => preset for level */
  char entropy[64];     /* empty => preset for level */
};

class ClsInputBuf : public kanzi::streambuf {
  CLS_CALLBACK *cb_;
  void *inst_;
  std::vector<char> buf_;
  size_t bytes_read_;
  int error_code_;
  bool eof_;

public:
  ClsInputBuf(CLS_CALLBACK *cb, void *inst)
      : cb_(cb), inst_(inst), buf_(65536), bytes_read_(0), error_code_(0),
        eof_(false) {
    char *p = &buf_[0];
    setg(p, p, p);
  }

  size_t bytes_read() const { return bytes_read_; }
  int error_code() const { return error_code_; }
  bool has_trailing() {
    if (gptr() < egptr())
      return true;
    if (eof_ || error_code_ < 0)
      return false;
    return underflow() != traits_type::eof();
  }

protected:
  int_type underflow() override {
    if (gptr() < egptr())
      return traits_type::to_int_type(*gptr());
    if (eof_ || error_code_ < 0)
      return traits_type::eof();

    int r = cb_(inst_, CLS_PARTIAL_READ, &buf_[0], (int)buf_.size());
    if (r < 0) {
      error_code_ = r;
      return traits_type::eof();
    }
    if (r == 0) {
      eof_ = true;
      return traits_type::eof();
    }
    bytes_read_ += (size_t)r;
    char *p = &buf_[0];
    setg(p, p, p + r);
    return traits_type::to_int_type(*gptr());
  }

  kanzi::streamsize xsgetn(char *dst, kanzi::streamsize n) override {
    kanzi::streamsize total = 0;
    while (total < n) {
      if (gptr() < egptr()) {
        kanzi::streamsize avail = egptr() - gptr();
        kanzi::streamsize take = (n - total < avail) ? (n - total) : avail;
        memcpy(dst + total, gptr(), (size_t)take);
        gbump((int)take);
        total += take;
        continue;
      }
      if (eof_ || error_code_ < 0)
        break;
      kanzi::streamsize rem = n - total;
      if (rem >= (kanzi::streamsize)buf_.size()) {
        int ask = (rem > (kanzi::streamsize)1048576) ? 1048576 : (int)rem;
        int r = cb_(inst_, CLS_PARTIAL_READ, dst + total, ask);
        if (r < 0) {
          error_code_ = r;
          break;
        }
        if (r == 0) {
          eof_ = true;
          break;
        }
        bytes_read_ += (size_t)r;
        total += r;
      } else {
        if (underflow() == traits_type::eof())
          break;
      }
    }
    return total;
  }
};

class ClsOutputBuf : public kanzi::streambuf {
  CLS_CALLBACK *cb_;
  void *inst_;
  std::vector<char> buf_;
  int error_code_;

  bool write_all(const char *src, size_t n) {
    size_t off = 0;
    while (off < n) {
      int chunk = (n - off > (size_t)1048576) ? 1048576 : (int)(n - off);
      int w = cb_(inst_, CLS_FULL_WRITE, (void *)(src + off), chunk);
      if (w != chunk) {
        error_code_ = (w < 0) ? w : CLS_ERROR_WRITE;
        return false;
      }
      off += (size_t)chunk;
    }
    return true;
  }

  bool flush_buf() {
    std::ptrdiff_t n = pptr() - pbase();
    if (n <= 0)
      return error_code_ >= 0;
    char *p = &buf_[0];
    setp(p, p + buf_.size());
    return write_all(p, (size_t)n);
  }

public:
  ClsOutputBuf(CLS_CALLBACK *cb, void *inst)
      : cb_(cb), inst_(inst), buf_(65536), error_code_(0) {
    char *p = &buf_[0];
    setp(p, p + buf_.size());
  }

  int error_code() const { return error_code_; }

  bool finish() { return flush_buf() && error_code_ >= 0; }

protected:
  int_type overflow(int_type ch) override {
    if (error_code_ < 0 || !flush_buf())
      return traits_type::eof();
    if (!traits_type::eq_int_type(ch, traits_type::eof())) {
      *pptr() = traits_type::to_char_type(ch);
      pbump(1);
    }
    return traits_type::not_eof(ch);
  }

  int sync() override { return flush_buf() ? 0 : -1; }

  kanzi::streamsize xsputn(const char *src, kanzi::streamsize n) override {
    if (n <= 0)
      return 0;
    if (error_code_ < 0)
      return 0;
    kanzi::streamsize space = epptr() - pptr();
    if (n <= space) {
      memcpy(pptr(), src, (size_t)n);
      pbump((int)n);
      return n;
    }
    if (!flush_buf())
      return 0;
    if (n >= (kanzi::streamsize)buf_.size())
      return write_all(src, (size_t)n) ? n : 0;
    memcpy(pptr(), src, (size_t)n);
    pbump((int)n);
    return n;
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

int parse_block_size(const char *s, int *out_bytes) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s || v == 0ULL)
    return 0;

  unsigned long long bytes = 0ULL;
  if (*endp == '\0') {
    bytes = v;
  } else {
    char unit = (char)tolower((unsigned char)*endp);
    if (endp[1] != '\0' && tolower((unsigned char)endp[1]) != 'b')
      return 0;
    if (endp[1] != '\0' && endp[2] != '\0')
      return 0;
    if (unit == 'k') {
      if (v > (unsigned long long)MAX_CLS_KANZI_BLOCK_SIZE / 1024ULL)
        return 0;
      bytes = v * 1024ULL;
    } else if (unit == 'm') {
      if (v > (unsigned long long)MAX_CLS_KANZI_BLOCK_SIZE / 1048576ULL)
        return 0;
      bytes = v * 1048576ULL;
    } else if (unit == 'g') {
      if (v > 1ULL)
        return 0;
      bytes = v * 1073741824ULL;
    } else {
      return 0;
    }
  }

  if (bytes < 1024ULL || bytes > (unsigned long long)MAX_CLS_KANZI_BLOCK_SIZE)
    return 0;

  int aligned = (int)(bytes & ~15ULL);
  if (aligned < 1024)
    aligned = 1024;
  *out_bytes = aligned;
  return 1;
}

bool valid_token_chars(const char *s) {
  if (!s || !*s)
    return false;
  for (const char *p = s; *p; ++p) {
    unsigned char ch = (unsigned char)*p;
    if (!(isalnum(ch) || ch == '+' || ch == ',' || ch == '.' || ch == '_' ||
          ch == '-'))
      return false;
  }
  return true;
}

void preset_for_level(int level, const char **out_transform,
                      const char **out_entropy) {
  switch (level) {
  case 0:
    *out_transform = "NONE";
    *out_entropy = "NONE";
    break;
  case 1:
    *out_transform = "LZX";
    *out_entropy = "NONE";
    break;
  case 2:
    *out_transform = "DNA+LZ";
    *out_entropy = "HUFFMAN";
    break;
  case 3:
    *out_transform = "TEXT+UTF+PACK+MM+LZX";
    *out_entropy = "HUFFMAN";
    break;
  case 4:
    *out_transform = "TEXT+UTF+EXE+PACK+MM+ROLZ";
    *out_entropy = "NONE";
    break;
  case 5:
    *out_transform = "TEXT+UTF+BWT+RANK+ZRLT";
    *out_entropy = "ANS0";
    break;
  case 6:
    *out_transform = "TEXT+UTF+BWT+SRT+ZRLT";
    *out_entropy = "FPAQ";
    break;
  case 7:
    *out_transform = "LZP+TEXT+UTF+BWT+LZP";
    *out_entropy = "CM";
    break;
  case 8:
    *out_transform = "EXE+RLT+TEXT+UTF+DNA";
    *out_entropy = "TPAQ";
    break;
  case 9:
  default:
    *out_transform = "EXE+RLT+TEXT+UTF+DNA";
    *out_entropy = "TPAQX";
    break;
  }
}

void resolve_methods(const KanziOpts &opts, std::string &transform_out,
                     std::string &entropy_out) {
  const char *def_t = NULL;
  const char *def_e = NULL;
  preset_for_level(opts.level, &def_t, &def_e);
  transform_out = opts.transform[0] ? opts.transform : def_t;
  entropy_out = opts.entropy[0] ? opts.entropy : def_e;
  for (size_t i = 0; i < transform_out.size(); i++) {
    char c = transform_out[i];
    transform_out[i] = (c == ',' || c == '.') ? '+' : (char)toupper((unsigned char)c);
  }
  for (size_t i = 0; i < entropy_out.size(); i++)
    entropy_out[i] = (char)toupper((unsigned char)entropy_out[i]);
}

bool validate_methods(const KanziOpts &opts) {
  std::string t, e;
  resolve_methods(opts, t, e);
  try {
    (void)kanzi::TransformFactory<kanzi::byte>::getType(t.c_str());
    (void)kanzi::EntropyEncoderFactory::getType(e.c_str());
    return true;
  } catch (...) {
    return false;
  }
}

int parse_kanzi_opts(const char *param_str, KanziOpts *opts) {
  opts->level = DEFAULT_KANZI_LEVEL;
  opts->block_size = DEFAULT_KANZI_BLOCK_SIZE;
  opts->checksum = 32;
  opts->skip_blocks = 0;
  opts->transform[0] = '\0';
  opts->entropy[0] = '\0';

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
      if (!parse_int_in_range(tok + 2, 0, 9, &opts->level))
        return 0;
    } else if (tok[0] == 'l' && isdigit((unsigned char)tok[1]) &&
               tok[2] == '\0') {
      if (!parse_int_in_range(tok + 1, 0, 9, &opts->level))
        return 0;
    } else if (isdigit((unsigned char)tok[0]) && tok[1] == '\0') {
      if (!parse_int_in_range(tok, 0, 9, &opts->level))
        return 0;
    } else if (strncmp(tok, "b=", 2) == 0) {
      if (!parse_block_size(tok + 2, &opts->block_size))
        return 0;
    } else if (tok[0] == 'b' && isdigit((unsigned char)tok[1])) {
      if (!parse_block_size(tok + 1, &opts->block_size))
        return 0;
    } else if (strncmp(tok, "t=", 2) == 0) {
      const char *val = tok + 2;
      if (!valid_token_chars(val) || strlen(val) >= sizeof(opts->transform))
        return 0;
      strcpy(opts->transform, val);
    } else if (strncmp(tok, "e=", 2) == 0) {
      const char *val = tok + 2;
      if (!valid_token_chars(val) || strlen(val) >= sizeof(opts->entropy))
        return 0;
      strcpy(opts->entropy, val);
    } else if (strncmp(tok, "check=", 6) == 0 ||
               strncmp(tok, "checksum=", 9) == 0) {
      const char *val = (tok[1] == 'h' && tok[5] == '=') ? tok + 6 : tok + 9;
      int cs = 0;
      if (!parse_int_in_range(val, 0, 64, &cs) ||
          (cs != 0 && cs != 32 && cs != 64))
        return 0;
      opts->checksum = cs;
    } else if (strcmp(tok, "nocheck") == 0) {
      opts->checksum = 0;
    } else if (strcmp(tok, "xxhash32") == 0) {
      opts->checksum = 32;
    } else if (strcmp(tok, "xxhash64") == 0) {
      opts->checksum = 64;
    } else if (strcmp(tok, "skip") == 0 || strcmp(tok, "skip=1") == 0) {
      opts->skip_blocks = 1;
    } else if (strcmp(tok, "noskip") == 0 || strcmp(tok, "skip=0") == 0) {
      opts->skip_blocks = 0;
    } else {
      return 0;
    }
  }

  return validate_methods(*opts) ? 1 : 0;
}

uint32_t estimate_kanzi_mem(const KanziOpts &opts) {
  std::string t, e;
  resolve_methods(opts, t, e);

  /* Base stream + transform working buffers for 1 job */
  uint64_t b = (uint64_t)opts.block_size;
  uint64_t est = 3ULL * b + (64ULL << 20);
  if (t.find("BWT") != std::string::npos)
    est = 5ULL * b + (16ULL << 20);

  if (e == "TPAQ" || e == "TPAQX") {
    uint64_t states = (b >= (32ULL << 20))   ? (1ULL << 28)
                      : (b >= (16ULL << 20)) ? (1ULL << 27)
                      : (b >= (4ULL << 20))  ? (1ULL << 26)
                      : (b >= (1ULL << 20))  ? (1ULL << 24)
                                             : (1ULL << 22);
    uint64_t buf = (b < (64ULL << 20)) ? b : (64ULL << 20);
    uint64_t mx = (b < (1ULL << 26)) ? (b * 16ULL) : (1ULL << 30);
    uint64_t hashes = ((16ULL << 20) < mx) ? (16ULL << 20) : mx;
    if (e == "TPAQX") {
      states <<= 2;
      hashes <<= 2;
      if (hashes > (1ULL << 30))
        hashes = (1ULL << 30);
    }
    uint64_t tpaq =
        states + (16ULL << 20) + buf + hashes * 4ULL + (16ULL << 20);
    est = 2ULL * b + tpaq;
  }

  if (est < (16ULL << 20))
    est = (16ULL << 20);
  if (est > (uint64_t)0x7fffffffU)
    est = (uint64_t)0x7fffffffU;
  return (uint32_t)est;
}

int cls_kanzi_compress(CLS_CALLBACK *callback, void *instance) {
  char param_str[CLS_MAX_PARAMSTR_SIZE] = "";
  int prc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
  if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
    return prc;

  KanziOpts opts;
  if (!parse_kanzi_opts(param_str, &opts))
    return CLS_ERROR_INVALID_COMPRESSOR;

  std::string transform, entropy;
  resolve_methods(opts, transform, entropy);

  ClsOutputBuf out_buf(callback, instance);
  ClsInputBuf in_buf(callback, instance);

  try {
    kanzi::ostream os(&out_buf);
    kanzi::istream is(&in_buf);

    kanzi::Context ctx;
    ctx.putInt("blockSize", opts.block_size);
    ctx.putInt("checksum", opts.checksum);
    ctx.putString("entropy", entropy);
    ctx.putString("transform", transform);
    ctx.putInt("jobs", 1);
    ctx.putInt("skipBlocks", opts.skip_blocks);

    kanzi::CompressedOutputStream cos(os, ctx, false);

    std::vector<char> chunk(65536);
    for (;;) {
      is.read(&chunk[0], (kanzi::streamsize)chunk.size());
      if (in_buf.error_code() < 0)
        return in_buf.error_code();
      kanzi::streamsize got = is.gcount();
      if (got <= 0)
        break;
      cos.write(&chunk[0], got);
      if (out_buf.error_code() < 0)
        return out_buf.error_code();
    }

    cos.close();
    if (!out_buf.finish())
      return (out_buf.error_code() < 0) ? out_buf.error_code()
                                        : CLS_ERROR_WRITE;
    return CLS_OK;
  } catch (const std::bad_alloc &) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (const kanzi::IOException &ex) {
    if (in_buf.error_code() < 0)
      return in_buf.error_code();
    if (out_buf.error_code() < 0)
      return out_buf.error_code();
    if (ex.error() == kanzi::Error::ERR_WRITE_FILE)
      return CLS_ERROR_WRITE;
    if (ex.error() == kanzi::Error::ERR_INVALID_PARAM ||
        ex.error() == kanzi::Error::ERR_INVALID_CODEC ||
        ex.error() == kanzi::Error::ERR_BLOCK_SIZE)
      return CLS_ERROR_INVALID_COMPRESSOR;
    return CLS_ERROR_GENERAL;
  } catch (const std::invalid_argument &) {
    return CLS_ERROR_INVALID_COMPRESSOR;
  } catch (...) {
    if (in_buf.error_code() < 0)
      return in_buf.error_code();
    if (out_buf.error_code() < 0)
      return out_buf.error_code();
    return CLS_ERROR_GENERAL;
  }
}

int cls_kanzi_decompress(CLS_CALLBACK *callback, void *instance) {
  ClsInputBuf in_buf(callback, instance);
  ClsOutputBuf out_buf(callback, instance);

  try {
    kanzi::istream is(&in_buf);
    kanzi::Context ctx;
    ctx.putInt("jobs", 1);
    kanzi::CompressedInputStream cis(is, ctx, false);

    std::vector<char> chunk(65536);
    for (;;) {
      cis.read(&chunk[0], (kanzi::streamsize)chunk.size());
      if (in_buf.error_code() < 0)
        return in_buf.error_code();
      kanzi::streamsize got = cis.gcount();
      if (got > 0) {
        if (out_buf.sputn(&chunk[0], got) != got || out_buf.error_code() < 0)
          return (out_buf.error_code() < 0) ? out_buf.error_code()
                                            : CLS_ERROR_WRITE;
      }
      if (cis.eof())
        break;
      if (cis.fail())
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (got == 0)
        break;
    }

    kanzi::uint64 consumed = cis.getRead();
    cis.close();
    if (in_buf.error_code() < 0)
      return in_buf.error_code();
    if (consumed < (kanzi::uint64)in_buf.bytes_read() || in_buf.has_trailing())
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (in_buf.error_code() < 0)
      return in_buf.error_code();
    if (!out_buf.finish())
      return (out_buf.error_code() < 0) ? out_buf.error_code()
                                        : CLS_ERROR_WRITE;
    return CLS_OK;
  } catch (const std::bad_alloc &) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (const kanzi::IOException &) {
    if (in_buf.error_code() < 0)
      return in_buf.error_code();
    if (out_buf.error_code() < 0)
      return out_buf.error_code();
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  } catch (...) {
    if (in_buf.error_code() < 0)
      return in_buf.error_code();
    if (out_buf.error_code() < 0)
      return out_buf.error_code();
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }
}

} /* namespace */

extern "C" CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback,
                                          void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  try {
    switch (op) {
    case CLS_INIT:
      callback(instance, CLS_ID, (void *)"cls.kanzi.v260", 0);
      callback(instance, CLS_VERSION, (void *)"2.6.0", 0);
      (void)callback(instance, CLS_DESC, (void *)"Kanzi modular transform + entropy compressor", 0);
      (void)callback(instance, CLS_HELP, (void *)"Usage: -mkanzi[:l=0..9][:t=transforms][:e=entropy][:b=size]", 0);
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

      KanziOpts opts;
      if (!parse_kanzi_opts(param_str, &opts))
        return CLS_ERROR_INVALID_COMPRESSOR;

      int mem = (int)estimate_kanzi_mem(opts);
      callback(instance, CLS_MEMORY, NULL, mem);
      callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, mem);
      return CLS_OK;
    }

    case CLS_COMPRESS:
      return cls_kanzi_compress(callback, instance);

    case CLS_DECOMPRESS:
      return cls_kanzi_decompress(callback, instance);

    default:
      return CLS_ERROR_NOT_IMPLEMENTED;
    }
  } catch (const std::bad_alloc &) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (const std::invalid_argument &) {
    return CLS_ERROR_INVALID_COMPRESSOR;
  } catch (...) {
    return CLS_ERROR_GENERAL;
  }
}
