// mcm_container.hpp - cls-mcm callback I/O, byte order helpers, CRC-32,
// bounded payload reader and output stream. Header-only for cls-mcm.cpp.
#ifndef MCM_CONTAINER_HPP_
#define MCM_CONTAINER_HPP_

#include <cstdint>
#include <cstring>
#include <vector>

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "cls.h"
#pragma GCC diagnostic pop
#else
#include "cls.h"
#endif
#include "mcm/Stream.hpp"
#include "mcm1_rules.h"

namespace mcm_cls {

const uint32_t kIoQuantum = MCM1_IO_QUANTUM;

const uint8_t kRecRaw = MCM1_REC_RAW;
const uint8_t kRecMcm = MCM1_REC_MCM;
const uint8_t kRecEnd = MCM1_REC_END;

struct CbAbort {
  int code;
};

// ---------------------------------------------------------------------------
// CRC-32 (IEEE, reflected 0xEDB88320)
// ---------------------------------------------------------------------------
struct Crc32Table {
  uint32_t t[256];
  Crc32Table() {
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) {
        c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      }
      t[i] = c;
    }
  }
};

static const Crc32Table& crc_table() {
  // Immutable table initialized once; thread-safe static initialization.
  static const Crc32Table table;
  return table;
}

static uint32_t crc_update(uint32_t crc, const uint8_t* p, size_t n) {
  const Crc32Table& tb = crc_table();
  for (size_t i = 0; i < n; ++i) {
    crc = tb.t[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
  }
  return crc;
}

static uint32_t crc32_buf(const uint8_t* p, size_t n) {
  return crc_update(0xFFFFFFFFu, p, n) ^ 0xFFFFFFFFu;
}

static uint32_t ld32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) |
         (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

static uint16_t ld16(const uint8_t* p) {
  return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                               (static_cast<uint16_t>(p[1]) << 8));
}

static void st32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
  p[2] = static_cast<uint8_t>(v >> 16);
  p[3] = static_cast<uint8_t>(v >> 24);
}

// ---------------------------------------------------------------------------
// MCM1 v1 header and record serialization (single owner of the wire layout)
// ---------------------------------------------------------------------------
static void make_stream_header(uint8_t* hdr) {
  hdr[0] = 'M'; hdr[1] = 'C'; hdr[2] = 'M'; hdr[3] = '1';
  hdr[4] = MCM1_VERSION;
  hdr[5] = 0; // flags
  hdr[6] = 0; hdr[7] = 0; // reserved
  st32(hdr + 8, crc32_buf(hdr, 8));
}

static bool parse_stream_header(const uint8_t* hdr) {
  return std::memcmp(hdr, MCM1_MAGIC, 4) == 0 &&
         hdr[4] == MCM1_VERSION && hdr[5] == 0 && ld16(hdr + 6) == 0 &&
         ld32(hdr + 8) == crc32_buf(hdr, 8);
}

static void make_record_header(uint8_t* rec, uint8_t kind, uint32_t raw_len,
                               uint32_t pay_len, uint32_t raw_crc, uint32_t pay_crc) {
  std::memset(rec, 0, MCM1_RECORD_SIZE);
  rec[0] = kind;
  st32(rec + 4, raw_len);
  st32(rec + 8, pay_len);
  st32(rec + 12, raw_crc);
  st32(rec + 16, pay_crc);
}

static bool parse_record_header(const uint8_t* rec, uint8_t* kind, uint32_t* raw_len,
                                uint32_t* pay_len, uint32_t* raw_crc, uint32_t* pay_crc) {
  if (rec[1] != 0 || rec[2] != 0 || rec[3] != 0) return false;
  *kind = rec[0];
  *raw_len = ld32(rec + 4);
  *pay_len = ld32(rec + 8);
  *raw_crc = ld32(rec + 12);
  *pay_crc = ld32(rec + 16);
  return true;
}

// ---------------------------------------------------------------------------
// Callback helpers
// ---------------------------------------------------------------------------
static int get_paramstr(CLS_CALLBACK cb, void* inst, char* buf, size_t cap) {
  buf[0] = '\0';
  const int r = cb(inst, CLS_GET_PARAMSTR, buf, static_cast<int>(cap));
  if (r < 0) {
    if (r == CLS_ERROR_NOT_IMPLEMENTED) {
      buf[0] = '\0';
      return CLS_OK;
    }
    return r;
  }
  buf[cap - 1] = '\0';
  return CLS_OK;
}

static int write_bytes(CLS_CALLBACK cb, void* inst, const uint8_t* p, size_t n) {
  size_t off = 0;
  while (off < n) {
    size_t chunk = n - off;
    if (chunk > kIoQuantum) chunk = kIoQuantum;
    const int r = cb(inst, CLS_FULL_WRITE, const_cast<uint8_t*>(p + off), static_cast<int>(chunk));
    if (r < 0) return r;
    if (r == 0) return CLS_ERROR_WRITE;
    if (static_cast<size_t>(r) > chunk) return CLS_ERROR_WRITE;
    off += static_cast<size_t>(r);
  }
  return CLS_OK;
}

// Reads exactly n bytes. Returns CLS_OK, a negative callback code, or
// CLS_ERROR_BAD_COMPRESSED_DATA on premature EOF.
static int read_exact(CLS_CALLBACK cb, void* inst, uint8_t* buf, size_t n) {
  size_t off = 0;
  while (off < n) {
    const int r = cb(inst, CLS_PARTIAL_READ, buf + off, static_cast<int>(n - off));
    if (r < 0) return r;
    if (r == 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (static_cast<size_t>(r) > n - off) return CLS_ERROR_BAD_COMPRESSED_DATA;
    off += static_cast<size_t>(r);
  }
  return CLS_OK;
}

// Reads a payload in bounded 256 KiB chunks; no pre-allocation based on the
// untrusted length field. Returns CLS_OK, negative callback code, or
// CLS_ERROR_BAD_COMPRESSED_DATA on premature EOF.
static int read_payload(CLS_CALLBACK cb, void* inst, uint32_t pay_len, std::vector<uint8_t>& out) {
  out.clear();
  if (pay_len == 0) return CLS_OK;
  std::vector<uint8_t> tmp(kIoQuantum);
  uint64_t remaining = pay_len;
  size_t capacity = 0;
  while (remaining > 0) {
    const size_t ask = remaining > kIoQuantum ? static_cast<size_t>(kIoQuantum)
                                              : static_cast<size_t>(remaining);
    const int r = cb(inst, CLS_PARTIAL_READ, tmp.data(), static_cast<int>(ask));
    if (r < 0) return r;
    if (r == 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (static_cast<size_t>(r) > ask) return CLS_ERROR_BAD_COMPRESSED_DATA;
    const size_t n = static_cast<size_t>(r);
    const size_t need = out.size() + n;
    if (need > capacity) {
      size_t newcap = capacity ? capacity : static_cast<size_t>(kIoQuantum);
      while (newcap < need) {
        if (newcap > pay_len / 2) {
          newcap = pay_len;
          break;
        }
        newcap *= 2;
      }
      if (newcap > pay_len) newcap = pay_len;
      out.reserve(newcap);
      capacity = out.capacity();
    }
    out.insert(out.end(), tmp.data(), tmp.data() + n);
    remaining -= static_cast<uint64_t>(n);
  }
  return CLS_OK;
}

// ---------------------------------------------------------------------------
// Output stream feeding CLS_FULL_WRITE (used during decompression)
// ---------------------------------------------------------------------------
class HostWriteStream : public WriteStream {
public:
  HostWriteStream(CLS_CALLBACK* cb, void* inst, uint64_t limit)
      : cb_(cb), inst_(inst), limit_(limit), count_(0), crc_(0xFFFFFFFFu) {
  }

  virtual int get() {
    throw McmError();
  }

  virtual void put(int c) {
    const uint8_t b = static_cast<uint8_t>(c);
    write(&b, 1);
  }

  virtual void write(const uint8_t* buf, size_t n) {
    if (n == 0) return;
    if (n > limit_ - count_) throw McmError();
    size_t off = 0;
    while (off < n) {
      size_t chunk = n - off;
      if (chunk > kIoQuantum) chunk = kIoQuantum;
      const int r = cb_(inst_, CLS_FULL_WRITE, const_cast<uint8_t*>(buf + off),
                        static_cast<int>(chunk));
      if (r < 0) throw CbAbort{r};
      if (r == 0) throw McmError();
      if (static_cast<size_t>(r) > chunk) throw McmError();
      off += static_cast<size_t>(r);
    }
    crc_ = crc_update(crc_, buf, n);
    count_ += n;
  }

  virtual uint64_t tell() const {
    return count_;
  }

  uint64_t count() const { return count_; }
  uint32_t final_crc() const { return crc_ ^ 0xFFFFFFFFu; }

private:
  CLS_CALLBACK* cb_;
  void* inst_;
  uint64_t limit_;
  uint64_t count_;
  uint32_t crc_;
};

} // namespace mcm_cls

#endif
