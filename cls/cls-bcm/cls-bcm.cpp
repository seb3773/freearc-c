/*
 * cls-bcm.cpp - 64-bit FreeArc CLS v0.10 streaming BCM plugin (Win64 & Linux)
 * Refactored from Ilya Muravyov's BCM (BWT + Context Mixing, Apache-2.0) +
 * libsais by Ilya Grebnov into zero-global, thread-safe streaming CLS code.
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <memory>
#include <new>
#include <vector>

#include "cls.h"
#include "libsais.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

namespace {

#define BCM_MAGIC_ID 0x214D4342U /* "BCM!" little-endian */
#define BCM_MIN_BLK 65536U
#define BCM_MAX_BLK (64U * 1024U * 1024U)
#define BCM_DEF_BLK (16U * 1024U * 1024U)

struct BcmIoAbort {
  int code;
};

class ClsByteStream {
  CLS_CALLBACK *cb_;
  void *inst_;
  uint8_t in_buf_[65536];
  size_t in_pos_;
  size_t in_len_;
  uint8_t out_buf_[65536];
  size_t out_used_;

  static void write_raw(CLS_CALLBACK *cb, void *inst, const uint8_t *src,
                        size_t n) {
    size_t off = 0;
    while (off < n) {
      int chunk = (n - off > 1048576u) ? 1048576 : (int)(n - off);
      int w = cb(inst, CLS_FULL_WRITE, (void *)(src + off), chunk);
      if (w != chunk) {
        BcmIoAbort ex;
        ex.code = (w < 0) ? w : CLS_ERROR_WRITE;
        throw ex;
      }
      off += (size_t)chunk;
    }
  }

public:
  ClsByteStream(CLS_CALLBACK *cb, void *inst)
      : cb_(cb), inst_(inst), in_pos_(0), in_len_(0), out_used_(0) {}

  void put_byte(int c) {
    out_buf_[out_used_++] = (uint8_t)c;
    if (out_used_ == sizeof(out_buf_))
      flush();
  }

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

  void flush() {
    if (out_used_ > 0) {
      size_t n = out_used_;
      out_used_ = 0;
      write_raw(cb_, inst_, out_buf_, n);
    }
  }

  int get_byte_or_eof() {
    if (in_pos_ < in_len_)
      return in_buf_[in_pos_++];
    int r = cb_(inst_, CLS_PARTIAL_READ, in_buf_, (int)sizeof(in_buf_));
    if (r < 0) {
      BcmIoAbort ex;
      ex.code = r;
      throw ex;
    }
    if (r == 0)
      return -1;
    in_pos_ = 1;
    in_len_ = (size_t)r;
    return in_buf_[0];
  }

  uint8_t get_byte_req() {
    int c = get_byte_or_eof();
    if (c < 0) {
      BcmIoAbort ex;
      ex.code = CLS_ERROR_BAD_COMPRESSED_DATA;
      throw ex;
    }
    return (uint8_t)c;
  }

  size_t read_some(uint8_t *dst, size_t max_bytes) {
    size_t got = 0;
    while (got < max_bytes) {
      if (in_pos_ < in_len_) {
        size_t avail = in_len_ - in_pos_;
        size_t take = (max_bytes - got < avail) ? (max_bytes - got) : avail;
        memcpy(dst + got, in_buf_ + in_pos_, take);
        in_pos_ += take;
        got += take;
      } else {
        int want = (max_bytes - got > sizeof(in_buf_)) ? (int)sizeof(in_buf_)
                                                       : (int)(max_bytes - got);
        int r = cb_(inst_, CLS_PARTIAL_READ, dst + got, want);
        if (r < 0) {
          BcmIoAbort ex;
          ex.code = r;
          throw ex;
        }
        if (r == 0)
          break;
        got += (size_t)r;
      }
    }
    return got;
  }
};

template <int RATE> struct Counter {
  uint16_t p;
  Counter() : p(1u << 15) {}
  void Update1() { p = (uint16_t)(p + ((p ^ 0xFFFFu) >> RATE)); }
  void Update0() { p = (uint16_t)(p - (p >> RATE)); }
};

struct CM {
  uint32_t low;
  uint32_t high;
  uint32_t code;
  ClsByteStream *io;

  Counter<2> counter0[256];
  Counter<4> counter1[256][256];
  Counter<6> counter2[2][256][17];
  int run;
  int c1;
  int c2;

  explicit CM(ClsByteStream *stream)
      : low(0), high(0xFFFFFFFFU), code(0), io(stream), run(0), c1(0), c2(0) {
    for (int i = 0; i < 2; ++i) {
      for (int j = 0; j < 256; ++j) {
        for (int k = 0; k <= 16; ++k)
          counter2[i][j][k].p = (uint16_t)((k << 12) - (k == 16));
      }
    }
  }

  void Flush() {
    for (int i = 0; i < 4; ++i) {
      io->put_byte((int)(low >> 24));
      low <<= 8;
    }
    io->flush();
  }

  void InitDecoder() {
    for (int i = 0; i < 4; ++i)
      code = (code << 8) | io->get_byte_req();
  }

  template <int P_LOG> void EncodeBit(int bit, uint32_t p) {
    const uint32_t mid = low + (uint32_t)(((uint64_t)(high - low) * p) >> P_LOG);
    if (bit)
      high = mid;
    else
      low = mid + 1;
    while ((low ^ high) < (1u << 24)) {
      io->put_byte((int)(low >> 24));
      low <<= 8;
      high = (high << 8) | 255u;
    }
  }

  template <int P_LOG> int DecodeBit(uint32_t p) {
    const uint32_t mid = low + (uint32_t)(((uint64_t)(high - low) * p) >> P_LOG);
    const int bit = (code <= mid);
    if (bit)
      high = mid;
    else
      low = mid + 1;
    while ((low ^ high) < (1u << 24)) {
      low <<= 8;
      high = (high << 8) | 255u;
      code = (code << 8) | io->get_byte_req();
    }
    return bit;
  }

  void Put32(uint32_t x) {
    for (uint32_t i = 1u << 31; i > 0; i >>= 1)
      EncodeBit<1>((x & i) != 0, 1);
  }

  uint32_t Get32() {
    uint32_t x = 0;
    for (int i = 0; i < 32; ++i)
      x = (x << 1) + (uint32_t)DecodeBit<1>(1);
    return x;
  }

  void Put(int c) {
    const int f = (run > 2);
    int ctx = 1;
    for (int i = 128; i > 0; i >>= 1) {
      const int p0 = counter0[ctx].p;
      const int p1 = counter1[c1][ctx].p;
      const int p2 = counter1[c2][ctx].p;
      const int p = (((p0 + p1) * 7) + p2 + p2) >> 4;

      const int j = p >> 12;
      const int x1 = counter2[f][ctx][j].p;
      const int x2 = counter2[f][ctx][j + 1].p;
      const int ssep = x1 + (((x2 - x1) * (p & 4095)) >> 12);

      if (c & i) {
        EncodeBit<18>(1, (uint32_t)(p + ssep + ssep + ssep));
        counter0[ctx].Update1();
        counter1[c1][ctx].Update1();
        counter2[f][ctx][j].Update1();
        counter2[f][ctx][j + 1].Update1();
        ctx = ctx + ctx + 1;
      } else {
        EncodeBit<18>(0, (uint32_t)(p + ssep + ssep + ssep));
        counter0[ctx].Update0();
        counter1[c1][ctx].Update0();
        counter2[f][ctx][j].Update0();
        counter2[f][ctx][j + 1].Update0();
        ctx = ctx + ctx;
      }
    }
    c2 = c1;
    c1 = ctx - 256;
    if (c1 == c2)
      ++run;
    else
      run = 0;
  }

  int Get() {
    const int f = (run > 2);
    int ctx = 1;
    while (ctx < 256) {
      const int p0 = counter0[ctx].p;
      const int p1 = counter1[c1][ctx].p;
      const int p2 = counter1[c2][ctx].p;
      const int p = (((p0 + p1) * 7) + p2 + p2) >> 4;

      const int j = p >> 12;
      const int x1 = counter2[f][ctx][j].p;
      const int x2 = counter2[f][ctx][j + 1].p;
      const int ssep = x1 + (((x2 - x1) * (p & 4095)) >> 12);

      if (DecodeBit<18>((uint32_t)(p + ssep + ssep + ssep))) {
        counter0[ctx].Update1();
        counter1[c1][ctx].Update1();
        counter2[f][ctx][j].Update1();
        counter2[f][ctx][j + 1].Update1();
        ctx = ctx + ctx + 1;
      } else {
        counter0[ctx].Update0();
        counter1[c1][ctx].Update0();
        counter2[f][ctx][j].Update0();
        counter2[f][ctx][j + 1].Update0();
        ctx = ctx + ctx;
      }
    }
    c2 = c1;
    c1 = ctx - 256;
    if (c1 == c2)
      ++run;
    else
      run = 0;
    return c1;
  }
};

struct CRC {
  uint32_t tab[8][256];
  uint32_t crc;

  CRC() : crc(0xFFFFFFFFU) {
    for (int i = 0; i < 256; ++i) {
      uint32_t x = (uint32_t)i;
      for (int j = 0; j < 8; ++j)
        x = (x >> 1) ^ (0xEDB88320U & (uint32_t)(-(int32_t)(x & 1u)));
      tab[0][i] = x;
    }
    for (int i = 0; i < 256; ++i) {
      tab[1][i] = (tab[0][i] >> 8) ^ tab[0][tab[0][i] & 255u];
      tab[2][i] = (tab[1][i] >> 8) ^ tab[0][tab[1][i] & 255u];
      tab[3][i] = (tab[2][i] >> 8) ^ tab[0][tab[2][i] & 255u];
      tab[4][i] = (tab[3][i] >> 8) ^ tab[0][tab[3][i] & 255u];
      tab[5][i] = (tab[4][i] >> 8) ^ tab[0][tab[4][i] & 255u];
      tab[6][i] = (tab[5][i] >> 8) ^ tab[0][tab[5][i] & 255u];
      tab[7][i] = (tab[6][i] >> 8) ^ tab[0][tab[6][i] & 255u];
    }
  }

  uint32_t digest() const { return crc ^ 0xFFFFFFFFU; }

  void Update(const uint8_t *s, size_t n) {
    uint32_t x = crc;
    while (n >= 8) {
      uint32_t lo = 0, hi = 0;
      memcpy(&lo, s, 4);
      memcpy(&hi, s + 4, 4);
      x ^= lo;
      x = tab[0][hi >> 24] ^ tab[1][(hi >> 16) & 255u] ^
          tab[2][(hi >> 8) & 255u] ^ tab[3][hi & 255u] ^ tab[4][x >> 24] ^
          tab[5][(x >> 16) & 255u] ^ tab[6][(x >> 8) & 255u] ^ tab[7][x & 255u];
      s += 8;
      n -= 8;
    }
    while (n--)
      x = (x >> 8) ^ tab[0][(x ^ *s++) & 255u];
    crc = x;
  }
};

int parse_bcm_block(const char *s, uint32_t *out) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s)
    return 0;

  uint64_t bytes = 0;
  if (*endp == '\0') {
    if (v < 1ULL || v > 256ULL)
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
    if (mul == 0 || v > (uint64_t)BCM_MAX_BLK / mul + 1ULL)
      return 0;
    bytes = v * mul;
  }

  if (bytes < BCM_MIN_BLK || bytes > BCM_MAX_BLK)
    return 0;
  *out = (uint32_t)bytes;
  return 1;
}

int parse_bcm_opts(const char *param_str, uint32_t *blk_size) {
  *blk_size = BCM_DEF_BLK;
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

    if (strncmp(tok, "b=", 2) == 0) {
      if (!parse_bcm_block(tok + 2, blk_size))
        return 0;
    } else if (tok[0] == 'b' && isdigit((unsigned char)tok[1])) {
      if (!parse_bcm_block(tok + 1, blk_size))
        return 0;
    } else if (isdigit((unsigned char)tok[0])) {
      if (!parse_bcm_block(tok, blk_size))
        return 0;
    } else {
      return 0;
    }
  }
  return 1;
}

int cls_bcm_compress(CLS_CALLBACK *callback, void *instance) {
  char param_str[CLS_MAX_PARAMSTR_SIZE] = "";
  int prc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
  if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
    return prc;

  uint32_t blk_size = BCM_DEF_BLK;
  if (!parse_bcm_opts(param_str, &blk_size))
    return CLS_ERROR_INVALID_COMPRESSOR;

  try {
    ClsByteStream io(callback, instance);
    std::unique_ptr<CM> cm(new CM(&io));
    std::unique_ptr<CRC> crc(new CRC());

    const uint8_t magic[4] = {
        (uint8_t)(BCM_MAGIC_ID & 0xffu),
        (uint8_t)((BCM_MAGIC_ID >> 8) & 0xffu),
        (uint8_t)((BCM_MAGIC_ID >> 16) & 0xffu),
        (uint8_t)((BCM_MAGIC_ID >> 24) & 0xffu)};
    io.write_bytes(magic, 4);

    std::vector<uint8_t> buf;
    std::unique_ptr<int32_t[]> ptr;
    size_t ptr_cap = 0;
    uint8_t tmp[65536];

    for (;;) {
      buf.clear();
      while (buf.size() < blk_size) {
        size_t want = blk_size - buf.size();
        if (want > sizeof(tmp))
          want = sizeof(tmp);
        size_t got = io.read_some(tmp, want);
        if (got == 0)
          break;
        buf.insert(buf.end(), tmp, tmp + got);
      }
      size_t n = buf.size();
      if (n == 0)
        break;
      crc->Update(&buf[0], n);

      if (ptr_cap < n) {
        ptr.reset(new int32_t[n]);
        ptr_cap = n;
      }
      int32_t idx =
          libsais_bwt(&buf[0], &buf[0], ptr.get(), (int32_t)n, 0, NULL);
      if (idx < 1) {
        return CLS_ERROR_GENERAL;
      }

      cm->Put32((uint32_t)n);
      cm->Put32((uint32_t)idx);
      for (size_t i = 0; i < n; ++i)
        cm->Put(buf[i]);
    }

    cm->Put32(0);
    cm->Put32(crc->digest());
    cm->Flush();

    return CLS_OK;
  } catch (const BcmIoAbort &ab) {
    return ab.code;
  } catch (const std::bad_alloc &) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    return CLS_ERROR_GENERAL;
  }
}

int cls_bcm_decompress(CLS_CALLBACK *callback, void *instance) {
  try {
    ClsByteStream io(callback, instance);
    uint8_t magic[4];
    for (int i = 0; i < 4; ++i)
      magic[i] = io.get_byte_req();
    uint32_t id = (uint32_t)magic[0] | ((uint32_t)magic[1] << 8) |
                  ((uint32_t)magic[2] << 16) | ((uint32_t)magic[3] << 24);
    if (id != BCM_MAGIC_ID)
      return CLS_ERROR_BAD_COMPRESSED_DATA;

    std::unique_ptr<CM> cm(new CM(&io));
    std::unique_ptr<CRC> crc(new CRC());
    cm->InitDecoder();

    std::unique_ptr<uint8_t[]> buf;
    std::unique_ptr<int32_t[]> ptr;
    size_t buf_cap = 0;
    int cnt[257];

    for (;;) {
      uint32_t n = cm->Get32();
      if (n == 0)
        break;
      if (n > BCM_MAX_BLK) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      if (buf_cap < n) {
        buf.reset(new uint8_t[n]);
        ptr.reset(new int32_t[n]);
        buf_cap = n;
      }

      uint32_t idx = cm->Get32();
      if (idx < 1 || idx > n) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }

      memset(cnt, 0, sizeof(cnt));
      for (uint32_t i = 0; i < n; ++i) {
        uint8_t b = (uint8_t)cm->Get();
        buf[i] = b;
        ++cnt[(int)b + 1];
      }
      for (int i = 1; i < 256; ++i)
        cnt[i] += cnt[i - 1];
      for (int32_t i = 0; i < (int32_t)n; ++i)
        ptr[cnt[buf[i]]++] = i - (i < (int32_t)idx);

      int32_t p = (int32_t)idx - 1;
      for (uint32_t i = 0; i < n; ++i) {
        if ((uint32_t)p >= n)
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        int c = 0;
        int half = 127;
        for (int j = 0; j < 8; ++j) {
          if (cnt[c + half] <= p)
            c += half + 1;
          half >>= 1;
        }
        buf[i] = (uint8_t)c;
        p = ptr[p];
      }
      if (p != -1)
        return CLS_ERROR_BAD_COMPRESSED_DATA;

      crc->Update(&buf[0], n);
      io.write_bytes(&buf[0], n);
    }

    if (cm->Get32() != crc->digest()) {
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    if (io.get_byte_or_eof() >= 0) {
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    io.flush();

    return CLS_OK;
  } catch (const BcmIoAbort &ab) {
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
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"cls.bcm.muravyov", 0);
    callback(instance, CLS_VERSION, (void *)"1.3.0", 0);
    (void)callback(instance, CLS_DESC, (void *)"High-ratio BWT+CM lossless compressor (BCM)", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mbcm[:b=64k..64m]  (default b=16m)", 0);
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

    uint32_t blk_size = BCM_DEF_BLK;
    if (!parse_bcm_opts(param_str, &blk_size))
      return CLS_ERROR_INVALID_COMPRESSOR;

    uint64_t cmem = (uint64_t)blk_size * 5ULL + (1ULL << 20);
    if (cmem > (uint64_t)INT_MAX)
      cmem = (uint64_t)INT_MAX;
    uint64_t dmem = (uint64_t)BCM_MAX_BLK * 5ULL + (1ULL << 20);
    if (dmem > (uint64_t)INT_MAX)
      dmem = (uint64_t)INT_MAX;
    callback(instance, CLS_MEMORY, NULL, (int)cmem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, (int)dmem);
    return CLS_OK;
  }

  case CLS_COMPRESS:
    return cls_bcm_compress(callback, instance);

  case CLS_DECOMPRESS:
    return cls_bcm_decompress(callback, instance);

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
