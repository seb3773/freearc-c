/*
 * cls-bsc.cpp - 64-bit FreeArc CLS v0.10 streaming libbsc plugin (Windows x64 & Linux)
 * Built on inikep/libbsc v3.4.1 (BWT / Sort Transform ST3..ST8 + LZP + QLFC, Apache-2.0).
 */

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <limits>
#include <new>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

#include "cls.h"
#include "filters.h"
#include "libbsc.h"
#include "platform/platform.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

namespace {

constexpr uint32_t kDefaultBlockBytes = 25u * 1024u * 1024u;
constexpr uint32_t kMinBlockBytes = 64u * 1024u;
constexpr uint32_t kMaxBlockBytes = 128u * 1024u * 1024u;
constexpr uint32_t kMaxStoredCap = kMaxBlockBytes + LIBBSC_HEADER_SIZE;
constexpr size_t kIoChunk = 256u * 1024u;

constexpr uint8_t kMagic[4] = {'B', 'S', 'C', '1'};
constexpr uint8_t kVersion = 1;
constexpr uint32_t kCtxAutodetect = 3;

struct BscOpts {
  uint32_t block_bytes;
  int sorter;
  int coder;
  int contexts;
  int lzp_enabled;
  int lzp_hash_size;
  int lzp_min_len;
  int enable_reorder;
  int enable_seg;
};

static int g_bsc_init_done = 0;
static int g_bsc_init_rc = LIBBSC_NO_ERROR;
#ifdef _WIN32
static volatile LONG g_bsc_init_lock = 0;
#else
static pthread_mutex_t g_bsc_init_lock = PTHREAD_MUTEX_INITIALIZER;
#endif

static int ensure_bsc_init() {
#ifdef _WIN32
  while (InterlockedCompareExchange(&g_bsc_init_lock, 1, 0) != 0)
    Sleep(0);
#else
  pthread_mutex_lock(&g_bsc_init_lock);
#endif
  if (!g_bsc_init_done) {
    g_bsc_init_rc = bsc_init(LIBBSC_FEATURE_FASTMODE);
    (void)bsc_get_cpu_features();
    g_bsc_init_done = 1;
  }
#ifdef _WIN32
  InterlockedExchange(&g_bsc_init_lock, 0);
#else
  pthread_mutex_unlock(&g_bsc_init_lock);
#endif
  return g_bsc_init_rc;
}

static inline void put_le16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void put_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline uint16_t get_le16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t get_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static bool parse_int_range(const char *s, int lo, int hi, int *out) {
  if (!s || !*s)
    return false;
  char *endp = nullptr;
  long v = strtol(s, &endp, 10);
  if (endp == s || *endp != '\0' || v < lo || v > hi)
    return false;
  *out = (int)v;
  return true;
}

static bool parse_block_size(const char *s, uint32_t *out) {
  if (!s || !*s)
    return false;
  char *endp = nullptr;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s)
    return false;
  while (*endp == ' ')
    endp++;
  if (*endp == '\0') {
    /* Bare small numbers (1..128) match bsc CLI -b<MB>; larger values are raw bytes. */
    if (v <= 128ULL)
      v *= 1024ULL * 1024ULL;
  } else if (*endp == 'k' || *endp == 'K') {
    if (endp[1] != '\0' || v > kMaxBlockBytes / 1024ULL)
      return false;
    v *= 1024ULL;
  } else if (*endp == 'm' || *endp == 'M') {
    if (endp[1] != '\0' || v > kMaxBlockBytes / (1024ULL * 1024ULL))
      return false;
    v *= 1024ULL * 1024ULL;
  } else if (*endp == 'b' || *endp == 'B') {
    if (endp[1] != '\0')
      return false;
  } else {
    return false;
  }
  if (v < kMinBlockBytes || v > kMaxBlockBytes)
    return false;
  *out = (uint32_t)v;
  return true;
}

static bool parse_bsc_opts(const char *param_str, BscOpts *opts) {
  opts->block_bytes = kDefaultBlockBytes;
  opts->sorter = LIBBSC_BLOCKSORTER_BWT;
  opts->coder = LIBBSC_CODER_QLFC_STATIC;
  opts->contexts = LIBBSC_CONTEXTS_FOLLOWING;
  opts->lzp_enabled = 1;
  opts->lzp_hash_size = LIBBSC_DEFAULT_LZPHASHSIZE;
  opts->lzp_min_len = LIBBSC_DEFAULT_LZPMINLEN;
  opts->enable_reorder = 0;
  opts->enable_seg = 0;

  if (!param_str || !*param_str)
    return true;

  char copy[512];
  size_t plen = strlen(param_str);
  if (plen >= sizeof(copy))
    return false;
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

    if (strncmp(tok, "b=", 2) == 0 ||
        (tok[0] == 'b' && isdigit((unsigned char)tok[1]))) {
      const char *val = (tok[1] == '=') ? (tok + 2) : (tok + 1);
      if (!parse_block_size(val, &opts->block_bytes))
        return false;
    } else if (strcmp(tok, "bwt") == 0) {
      opts->sorter = LIBBSC_BLOCKSORTER_BWT;
    } else if (strncmp(tok, "st", 2) == 0 && isdigit((unsigned char)tok[2]) &&
               tok[3] == '\0') {
      int n = tok[2] - '0';
      if (n < 3 || n > 6)
        return false;
      opts->sorter = n;
    } else if (strncmp(tok, "m=", 2) == 0 ||
               (tok[0] == 'm' && isdigit((unsigned char)tok[1]))) {
      const char *val = (tok[1] == '=') ? (tok + 2) : (tok + 1);
      int n = -1;
      if (!parse_int_range(val, 0, 6, &n) || n == 1 || n == 2)
        return false;
      opts->sorter = (n == 0) ? LIBBSC_BLOCKSORTER_BWT : n;
    } else if (strncmp(tok, "e=", 2) == 0 ||
               (tok[0] == 'e' && isdigit((unsigned char)tok[1]))) {
      const char *val = (tok[1] == '=') ? (tok + 2) : (tok + 1);
      int e = -1;
      if (!parse_int_range(val, 0, 2, &e))
        return false;
      if (e == 0)
        opts->coder = LIBBSC_CODER_QLFC_FAST;
      else if (e == 1)
        opts->coder = LIBBSC_CODER_QLFC_STATIC;
      else
        opts->coder = LIBBSC_CODER_QLFC_ADAPTIVE;
    } else if (strcmp(tok, "cf") == 0 || strcmp(tok, "c=f") == 0) {
      opts->contexts = LIBBSC_CONTEXTS_FOLLOWING;
    } else if (strcmp(tok, "cp") == 0 || strcmp(tok, "c=p") == 0) {
      opts->contexts = LIBBSC_CONTEXTS_PRECEDING;
    } else if (strcmp(tok, "ca") == 0 || strcmp(tok, "c=a") == 0) {
      opts->contexts = (int)kCtxAutodetect;
    } else if (strcmp(tok, "p") == 0 || strcmp(tok, "nopreproc") == 0) {
      opts->lzp_enabled = 0;
      opts->enable_reorder = 0;
      opts->enable_seg = 0;
      opts->contexts = LIBBSC_CONTEXTS_FOLLOWING;
    } else if (strcmp(tok, "l") == 0 || strcmp(tok, "lzp") == 0 ||
               strcmp(tok, "lzp=1") == 0) {
      opts->lzp_enabled = 1;
    } else if (strcmp(tok, "nolzp") == 0 || strcmp(tok, "lzp=0") == 0) {
      opts->lzp_enabled = 0;
    } else if (strncmp(tok, "H=", 2) == 0 || strncmp(tok, "h=", 2) == 0 ||
               ((tok[0] == 'H' || tok[0] == 'h') && isdigit((unsigned char)tok[1]))) {
      const char *val = (tok[1] == '=') ? (tok + 2) : (tok + 1);
      if (!parse_int_range(val, 10, 28, &opts->lzp_hash_size))
        return false;
      opts->lzp_enabled = 1;
    } else if (strncmp(tok, "M=", 2) == 0 ||
               (tok[0] == 'M' && isdigit((unsigned char)tok[1]))) {
      const char *val = (tok[1] == '=') ? (tok + 2) : (tok + 1);
      if (!parse_int_range(val, 4, 255, &opts->lzp_min_len))
        return false;
      opts->lzp_enabled = 1;
    } else if (strcmp(tok, "r") == 0 || strcmp(tok, "reorder") == 0 ||
               strcmp(tok, "r=1") == 0) {
      opts->enable_reorder = 1;
    } else if (strcmp(tok, "noreorder") == 0 || strcmp(tok, "r=0") == 0) {
      opts->enable_reorder = 0;
    } else if (strcmp(tok, "s") == 0 || strcmp(tok, "seg") == 0 ||
               strcmp(tok, "s=1") == 0) {
      opts->enable_seg = 1;
    } else if (strcmp(tok, "noseg") == 0 || strcmp(tok, "s=0") == 0) {
      opts->enable_seg = 0;
    } else {
      return false;
    }
  }
  return true;
}

static int write_exact(CLS_CALLBACK callback, void *instance, const uint8_t *buf,
                       size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > kIoChunk)
      chunk = kIoChunk;
    int w = callback(instance, CLS_FULL_WRITE, (void *)(buf + off), (int)chunk);
    if (w != (int)chunk)
      return (w < 0) ? w : CLS_ERROR_WRITE;
    off += chunk;
  }
  return CLS_OK;
}

/* Read up to `want` bytes cleanly; returns >=0 bytes read or <0 CLS error. */
static int read_up_to(CLS_CALLBACK callback, void *instance, uint8_t *buf,
                      size_t want, size_t *out_read) {
  size_t total = 0;
  while (total < want) {
    size_t req = want - total;
    if (req > kIoChunk)
      req = kIoChunk;
    int r = callback(instance, CLS_PARTIAL_READ, buf + total, (int)req);
    if (r < 0)
      return r;
    if (r == 0)
      break;
    total += (size_t)r;
  }
  *out_read = total;
  return CLS_OK;
}

static int write_block_header(CLS_CALLBACK callback, void *instance,
                              uint32_t raw_size, uint32_t stored_size,
                              uint8_t record_size, uint8_t ctx_mode) {
  uint8_t hdr[12];
  put_le32(hdr + 0, raw_size);
  put_le32(hdr + 4, stored_size);
  hdr[8] = record_size;
  hdr[9] = ctx_mode;
  put_le16(hdr + 10, 0);
  return write_exact(callback, instance, hdr, sizeof(hdr));
}

struct RawBuf {
  uint8_t *ptr;
  size_t cap;
  RawBuf() : ptr(nullptr), cap(0) {}
  ~RawBuf() { free(ptr); }
  RawBuf(const RawBuf &) = delete;
  RawBuf &operator=(const RawBuf &) = delete;
  bool ensure(size_t need) {
    if (need <= cap)
      return true;
    uint8_t *p = static_cast<uint8_t *>(realloc(ptr, need));
    if (!p)
      return false;
    ptr = p;
    cap = need;
    return true;
  }
  uint8_t *data() { return ptr; }
  const uint8_t *data() const { return ptr; }
};

static int compress_segment(CLS_CALLBACK callback, void *instance, uint8_t *seg,
                            uint32_t seg_len, const BscOpts *opts,
                            RawBuf *out_buf) {
  const int features = LIBBSC_FEATURE_FASTMODE;
  uint8_t record_size = 0;
  if (opts->enable_reorder) {
    int rs = bsc_detect_recordsize(seg, (int)seg_len, features);
    if (rs >= 2 && rs <= 16) {
      if (bsc_reorder_forward(seg, (int)seg_len, rs, features) != LIBBSC_NO_ERROR)
        return CLS_ERROR_GENERAL;
      record_size = (uint8_t)rs;
    }
  }

  int ctx = opts->contexts;
  if (ctx == (int)kCtxAutodetect)
    ctx = bsc_detect_contextsorder(seg, (int)seg_len, features);
  if (ctx != LIBBSC_CONTEXTS_PRECEDING)
    ctx = LIBBSC_CONTEXTS_FOLLOWING;
  if (ctx == LIBBSC_CONTEXTS_PRECEDING) {
    if (bsc_reverse_block(seg, (int)seg_len, features) != LIBBSC_NO_ERROR)
      return CLS_ERROR_GENERAL;
  }

  size_t need_out = (size_t)seg_len + LIBBSC_HEADER_SIZE;
  if (!out_buf->ensure(need_out))
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  int lzp_h = opts->lzp_enabled ? opts->lzp_hash_size : 0;
  int lzp_m = opts->lzp_enabled ? opts->lzp_min_len : 0;
  int csz = bsc_compress(seg, out_buf->data(), (int)seg_len, lzp_h, lzp_m,
                         opts->sorter, opts->coder, features);
  if (csz == LIBBSC_NOT_COMPRESSIBLE) {
    csz = bsc_store(seg, out_buf->data(), (int)seg_len, features);
  }
  if (csz == LIBBSC_NOT_ENOUGH_MEMORY)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  if (csz < LIBBSC_HEADER_SIZE || (uint32_t)csz > seg_len + LIBBSC_HEADER_SIZE)
    return CLS_ERROR_GENERAL;

  int rc = write_block_header(callback, instance, seg_len, (uint32_t)csz,
                              record_size, (uint8_t)ctx);
  if (rc != CLS_OK)
    return rc;
  return write_exact(callback, instance, out_buf->data(), (size_t)csz);
}

static int cls_bsc_compress(CLS_CALLBACK callback, void *instance,
                            const BscOpts *opts) {
  if (ensure_bsc_init() != LIBBSC_NO_ERROR)
    return CLS_ERROR_GENERAL;

  const uint8_t fhdr[8] = {kMagic[0], kMagic[1], kMagic[2], kMagic[3],
                           kVersion,  0,         0,         0};
  int rc = write_exact(callback, instance, fhdr, sizeof(fhdr));
  if (rc != CLS_OK)
    return rc;

  try {
    RawBuf in_buf;
    if (!in_buf.ensure(opts->block_bytes))
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    RawBuf out_buf;
    int segments[256];

    for (;;) {
      size_t got = 0;
      rc = read_up_to(callback, instance, in_buf.data(), opts->block_bytes, &got);
      if (rc != CLS_OK)
        return rc;
      if (got == 0)
        break;

      if (opts->enable_seg) {
        int nseg = bsc_detect_segments(in_buf.data(), (int)got, segments, 256,
                                       LIBBSC_FEATURE_FASTMODE);
        if (nseg <= 0)
          return CLS_ERROR_GENERAL;
        size_t pos = 0;
        for (int i = 0; i < nseg; i++) {
          uint32_t slen = (uint32_t)segments[i];
          if (slen == 0 || pos + slen > got)
            return CLS_ERROR_GENERAL;
          rc = compress_segment(callback, instance, in_buf.data() + pos, slen,
                                opts, &out_buf);
          if (rc != CLS_OK)
            return rc;
          pos += slen;
        }
        if (pos != got)
          return CLS_ERROR_GENERAL;
      } else {
        rc = compress_segment(callback, instance, in_buf.data(), (uint32_t)got,
                              opts, &out_buf);
        if (rc != CLS_OK)
          return rc;
      }
    }

    return write_block_header(callback, instance, 0, 0, 0, 0);
  } catch (const std::bad_alloc &) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }
}

static int read_exact_incremental(CLS_CALLBACK callback, void *instance,
                                  RawBuf &buf, size_t want) {
  static const size_t kInitCap = 64u * 1024u;
  size_t cur_cap = (want < kInitCap) ? want : kInitCap;
  if (cur_cap > 0 && !buf.ensure(cur_cap))
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  size_t total = 0;
  while (total < want) {
    if (total == cur_cap) {
      size_t next_cap = (cur_cap > want / 2u) ? want : cur_cap * 2u;
      if (next_cap > want)
        next_cap = want;
      if (!buf.ensure(next_cap))
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      cur_cap = next_cap;
    }
    size_t req = cur_cap - total;
    if (req > kIoChunk)
      req = kIoChunk;
    int r = callback(instance, CLS_PARTIAL_READ, buf.data() + total, (int)req);
    if (r < 0)
      return r;
    if (r == 0)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    if ((size_t)r > req)
      return CLS_ERROR_READ;
    total += (size_t)r;
  }
  return CLS_OK;
}

static int cls_bsc_decompress(CLS_CALLBACK callback, void *instance) {
  if (ensure_bsc_init() != LIBBSC_NO_ERROR)
    return CLS_ERROR_GENERAL;

  uint8_t fhdr[8];
  size_t got = 0;
  int rc = read_up_to(callback, instance, fhdr, sizeof(fhdr), &got);
  if (rc != CLS_OK)
    return rc;
  if (got != sizeof(fhdr) || memcmp(fhdr, kMagic, 4) != 0 ||
      fhdr[4] != kVersion || fhdr[5] != 0 || get_le16(fhdr + 6) != 0)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  try {
    RawBuf in_buf;
    RawBuf out_buf;
    const int features = LIBBSC_FEATURE_FASTMODE;

    for (;;) {
      uint8_t bhdr[12];
      rc = read_up_to(callback, instance, bhdr, sizeof(bhdr), &got);
      if (rc != CLS_OK)
        return rc;
      if (got != sizeof(bhdr))
        return CLS_ERROR_BAD_COMPRESSED_DATA;

      uint32_t raw_size = get_le32(bhdr + 0);
      uint32_t stored_size = get_le32(bhdr + 4);
      uint8_t record_size = bhdr[8];
      uint8_t ctx_mode = bhdr[9];
      uint16_t reserved = get_le16(bhdr + 10);

      if (raw_size == 0) {
        if (stored_size != 0 || record_size != 0 || ctx_mode != 0 ||
            reserved != 0)
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        uint8_t extra = 0;
        int tail = callback(instance, CLS_PARTIAL_READ, &extra, 1);
        if (tail < 0)
          return tail;
        if (tail > 0)
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        return CLS_OK;
      }

      if (reserved != 0 || raw_size > kMaxBlockBytes ||
          stored_size < LIBBSC_HEADER_SIZE || stored_size > kMaxStoredCap ||
          stored_size > raw_size + LIBBSC_HEADER_SIZE)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (record_size != 0 && (record_size < 2 || record_size > 16))
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (ctx_mode != LIBBSC_CONTEXTS_FOLLOWING &&
          ctx_mode != LIBBSC_CONTEXTS_PRECEDING)
        return CLS_ERROR_BAD_COMPRESSED_DATA;

      rc = read_exact_incremental(callback, instance, in_buf, stored_size);
      if (rc != CLS_OK)
        return rc;

      int b_in = 0, b_out = 0;
      if (bsc_block_info(in_buf.data(), (int)stored_size, &b_in, &b_out,
                         features) != LIBBSC_NO_ERROR)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (b_in != (int)stored_size || b_out != (int)raw_size)
        return CLS_ERROR_BAD_COMPRESSED_DATA;

      if (!out_buf.ensure(raw_size))
        return CLS_ERROR_NOT_ENOUGH_MEMORY;

      int drc = bsc_decompress(in_buf.data(), (int)stored_size, out_buf.data(),
                               (int)raw_size, features);
      if (drc == LIBBSC_NOT_ENOUGH_MEMORY)
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      if (drc != LIBBSC_NO_ERROR)
        return CLS_ERROR_BAD_COMPRESSED_DATA;

      if (ctx_mode == LIBBSC_CONTEXTS_PRECEDING) {
        if (bsc_reverse_block(out_buf.data(), (int)raw_size, features) !=
            LIBBSC_NO_ERROR)
          return CLS_ERROR_GENERAL;
      }
      if (record_size >= 2) {
        if (bsc_reorder_reverse(out_buf.data(), (int)raw_size, (int)record_size,
                                features) != LIBBSC_NO_ERROR)
          return CLS_ERROR_GENERAL;
      }

      rc = write_exact(callback, instance, out_buf.data(), raw_size);
      if (rc != CLS_OK)
        return rc;
    }
  } catch (const std::bad_alloc &) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }
}

} /* namespace */

extern "C" CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback,
                                            void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    /* Lazy init: defer ensure_bsc_init() until first compress/decompress
     * so load-only/probe processes avoid touching the ~5 MiB QLFC .bss tables. */
    callback(instance, CLS_ID, (void *)"bsc.libbsc.com", 0);
    callback(instance, CLS_VERSION, (void *)LIBBSC_VERSION_STRING, 0);
    (void)callback(instance, CLS_DESC, (void *)"libbsc BWT + QLFC block-sorting compressor", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mbsc[:b=64k..128m][:m=0|3..6][:e=1|2][:lzp=0|1]  (default m=0, e=1)", 0);
    callback(instance, CLS_THREAD_SAFE, nullptr, 1);
    return CLS_OK;
  case CLS_DONE:
  case CLS_FLUSH:
    return CLS_OK;
  case CLS_PREPARE_METHOD: {
    char params[256];
    memset(params, 0, sizeof(params));
    int prc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
      return prc;
    BscOpts opts;
    if (!parse_bsc_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    uint64_t mem_u64 = (uint64_t)opts.block_bytes * 6ULL + (6ULL * 1024ULL * 1024ULL);
    int mem = (int)(mem_u64 > (uint64_t)std::numeric_limits<int>::max()
                        ? std::numeric_limits<int>::max()
                        : mem_u64);
    uint64_t dmem_u64 = (uint64_t)opts.block_bytes * 3ULL + (6ULL * 1024ULL * 1024ULL);
    int dmem = (int)(dmem_u64 > (uint64_t)std::numeric_limits<int>::max()
                         ? std::numeric_limits<int>::max()
                         : dmem_u64);
    callback(instance, CLS_MEMORY, nullptr, mem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, nullptr, dmem);
    callback(instance, CLS_BLOCK, nullptr, (int)opts.block_bytes);
    return CLS_OK;
  }
  case CLS_COMPRESS: {
    char params[256];
    memset(params, 0, sizeof(params));
    int prc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
      return prc;
    BscOpts opts;
    if (!parse_bsc_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    return cls_bsc_compress(callback, instance, &opts);
  }
  case CLS_DECOMPRESS:
    return cls_bsc_decompress(callback, instance);
  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

