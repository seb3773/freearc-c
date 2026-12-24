/*
 * cls-cso.cpp - Native 64-bit CLS v0.10 lossless CSO v1/v2 & ZSO precompressor
 * for FreeArc-c.
 *
 * Unfolds block-compressed PSP/PS2 disc images (CSO v1 raw Deflate, CSO v2
 * mixed Deflate/LZ4, and ZSO v1 LZ4) into one contiguous uncompressed ISO
 * stream plus compact reconstruction metadata so downstream compressors
 * (srep+lzma, zstd, zpaq) can exploit global and cross-ISO redundancy.
 *
 * Reuses vendored preflate (cls/third_party/xtool/preflate, Apache-2.0) and
 * LZ4 (cls/third_party/lz4, BSD-2-Clause) directly - zero libuv/zopfli bloat.
 * Preserves the exact 24-byte header, index table, per-block alignment padding,
 * and Deflate/LZ4 bytes 100% bit-exact (with per-block raw fallback when a
 * block cannot be reproduced identically).
 *
 * Thread safety: preflate and LZ4 are stateless -> CLS_THREAD_SAFE = 1.
 *
 * Stream format (CSO1 v1):
 *   Stream Header (12 bytes):
 *     "CSO1" (4) | version=1 (1) | flags=0 (1) | reserved=0 (2) | header_crc32 (4 LE)
 *   Sequence of 20-byte-headed records until kRecEnd:
 *     kind (1): 0x00 = RAW literal, 0x01 = unfolded CSO/ZSO, 0xFF = END
 *     flags (1): 0
 *     reserved (2): 0
 *     raw_len (4 LE): exact restored file/chunk size (END: low32 of total_raw)
 *     pay_len (4 LE): stored payload byte size (END: high32 of total_raw)
 *     raw_crc (4 LE): IEEE CRC-32 of original bytes (END: full-stream raw CRC-32)
 *     pay_crc (4 LE): IEEE CRC-32 of payload bytes (verified BEFORE decode; END: 0)
 *     payload[pay_len] (none for END)
 *
 *   kRecCso payload layout:
 *     orig_hdr (24) | num_blocks (4 LE) | table_bytes (4 LE) | iso_bytes (4 LE) |
 *     meta_bytes (4 LE) | index_table[table_bytes] | iso_stream[iso_bytes] |
 *     meta_stream[meta_bytes]
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <new>
#include <string>
#include <vector>

#include "cls.h"
#include "lz4.h"
#include "lz4hc.h"
#include "preflate.h"

#ifdef _WIN32
#define CLS_EXPORT extern "C" __declspec(dllexport)
#else
#define CLS_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

constexpr uint8_t kMagic[4] = {'C', 'S', 'O', '1'};
constexpr uint8_t kFormatVersion = 1u;
constexpr size_t kStreamHdrSize = 12u;
constexpr size_t kRecHdrSize = 20u;

constexpr uint8_t kRecRaw = 0x00u;
constexpr uint8_t kRecCso = 0x01u;
constexpr uint8_t kRecEnd = 0xFFu;

/* Per-block metadata tags (bit 7 = trailing alignment padding follows) */
constexpr uint8_t kBlkUncomp = 0x00u;
constexpr uint8_t kBlkDeflate = 0x01u;
constexpr uint8_t kBlkLz4 = 0x02u;
constexpr uint8_t kBlkRawSlot = 0x03u;
constexpr uint8_t kBlkHasPad = 0x80u;

constexpr uint32_t kMinChunkSize = 64u * 1024u;
constexpr uint32_t kDefaultChunkSize = 128u * 1024u * 1024u;
constexpr uint32_t kMaxChunkSize = 512u * 1024u * 1024u;

constexpr uint32_t kMaxBlocks = 1048576u;
constexpr uint32_t kMinBlockSize = 512u;
constexpr uint32_t kMaxBlockSize = 65536u;
constexpr uint32_t kMaxIndexShift = 12u;
constexpr uint32_t kMaxIsoBytes = 512u * 1024u * 1024u;
constexpr size_t kIoQuantum = 256u * 1024u;

struct CsoOpts {
  uint32_t chunk_size;
  int enable_cso;
  int enable_zso;
  int enable_lz4_match;
  int verify_roundtrip;
};

static void init_default_opts(CsoOpts* o) {
  o->chunk_size = kDefaultChunkSize;
  o->enable_cso = 1;
  o->enable_zso = 1;
  o->enable_lz4_match = 1;
  o->verify_roundtrip = 1;
}

static inline void st32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static inline void st16(uint8_t* p, uint16_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
}

static inline uint32_t ld32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline uint16_t ld16(const uint8_t* p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint64_t ld64(const uint8_t* p) {
  return (uint64_t)ld32(p) | ((uint64_t)ld32(p + 4) << 32);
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

static inline void append_u16(std::vector<uint8_t>& v, uint16_t x) {
  uint8_t b[2];
  st16(b, x);
  v.insert(v.end(), b, b + 2);
}

static inline void append_u32(std::vector<uint8_t>& v, uint32_t x) {
  uint8_t b[4];
  st32(b, x);
  v.insert(v.end(), b, b + 4);
}

static bool ascii_ieq(const char* a, const char* b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static bool parse_u64_size(const char* raw, uint64_t* out) {
  if (!raw || !isdigit((unsigned char)*raw)) return false;
  uint64_t val = 0;
  const char* p = raw;
  while (isdigit((unsigned char)*p)) {
    uint64_t d = (uint64_t)(*p - '0');
    if (val > (UINT64_MAX - d) / 10u) return false;
    val = val * 10u + d;
    p++;
  }
  uint64_t mult = 1u;
  if (*p != '\0') {
    if (ascii_ieq(p, "b"))
      mult = 1u;
    else if (ascii_ieq(p, "k") || ascii_ieq(p, "kb") || ascii_ieq(p, "kib"))
      mult = 1024u;
    else if (ascii_ieq(p, "m") || ascii_ieq(p, "mb") || ascii_ieq(p, "mib"))
      mult = 1024u * 1024u;
    else if (ascii_ieq(p, "g") || ascii_ieq(p, "gb") || ascii_ieq(p, "gib"))
      mult = 1024u * 1024u * 1024u;
    else
      return false;
  }
  if (val > UINT64_MAX / mult) return false;
  *out = val * mult;
  return true;
}

static bool parse_bool01(const char* v, int* out) {
  if (strcmp(v, "0") == 0 || ascii_ieq(v, "false") || ascii_ieq(v, "no") ||
      ascii_ieq(v, "off")) {
    *out = 0;
    return true;
  }
  if (strcmp(v, "1") == 0 || ascii_ieq(v, "true") || ascii_ieq(v, "yes") ||
      ascii_ieq(v, "on")) {
    *out = 1;
    return true;
  }
  return false;
}

static int parse_params(const char* raw, CsoOpts* opts) {
  init_default_opts(opts);
  if (!raw || !*raw) return CLS_OK;

  std::string s(raw);
  size_t pos = 0;
  while (pos < s.size()) {
    size_t sep = s.find(':', pos);
    if (sep == std::string::npos) sep = s.size();
    std::string tok = s.substr(pos, sep - pos);
    pos = sep + 1;
    if (tok.empty()) continue;

    size_t eq = tok.find('=');
    if (eq == std::string::npos) return CLS_ERROR_INVALID_COMPRESSOR;
    std::string key = tok.substr(0, eq);
    std::string val = tok.substr(eq + 1);
    if (key.empty() || val.empty()) return CLS_ERROR_INVALID_COMPRESSOR;

    if (ascii_ieq(key.c_str(), "b") || ascii_ieq(key.c_str(), "block")) {
      uint64_t sz = 0;
      if (!parse_u64_size(val.c_str(), &sz) || sz < kMinChunkSize ||
          sz > kMaxChunkSize)
        return CLS_ERROR_INVALID_COMPRESSOR;
      opts->chunk_size = (uint32_t)sz;
    } else if (ascii_ieq(key.c_str(), "cso")) {
      if (!parse_bool01(val.c_str(), &opts->enable_cso))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "zso")) {
      if (!parse_bool01(val.c_str(), &opts->enable_zso))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "lz4")) {
      if (!parse_bool01(val.c_str(), &opts->enable_lz4_match))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "verify")) {
      if (!parse_bool01(val.c_str(), &opts->verify_roundtrip))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else {
      return CLS_ERROR_INVALID_COMPRESSOR;
    }
  }
  return CLS_OK;
}

static int cls_write_all(CLS_CALLBACK cb, void* inst, const uint8_t* data,
                         size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > (size_t)INT_MAX) chunk = (size_t)INT_MAX;
    int rc = cb(inst, CLS_FULL_WRITE, (void*)(data + off), (int)chunk);
    if (rc < 0) return rc;
    if (rc != (int)chunk) return CLS_ERROR_WRITE;
    off += chunk;
  }
  return CLS_OK;
}

static int cls_read_full(CLS_CALLBACK cb, void* inst, uint8_t* dst,
                         size_t len) {
  size_t off = 0;
  int use_partial = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > (size_t)INT_MAX) chunk = (size_t)INT_MAX;
    int rc = cb(inst, use_partial ? CLS_PARTIAL_READ : CLS_FULL_READ,
                dst + off, (int)chunk);
    if (rc == CLS_ERROR_NOT_IMPLEMENTED && !use_partial) {
      use_partial = 1;
      rc = cb(inst, CLS_PARTIAL_READ, dst + off, (int)chunk);
    }
    if (rc < 0) return rc;
    if (rc == 0) break;
    off += (size_t)rc;
    if (!use_partial && (size_t)rc < chunk) break;
  }
  if (off > (size_t)INT_MAX) return CLS_ERROR_READ;
  return (int)off;
}

static int emit_record(CLS_CALLBACK cb, void* inst, uint8_t kind,
                       uint32_t raw_len, const uint8_t* payload,
                       uint32_t pay_len, uint32_t raw_crc, uint32_t pay_crc) {
  uint8_t hdr[kRecHdrSize];
  hdr[0] = kind;
  hdr[1] = 0;
  hdr[2] = 0;
  hdr[3] = 0;
  st32(hdr + 4, raw_len);
  st32(hdr + 8, pay_len);
  st32(hdr + 12, raw_crc);
  st32(hdr + 16, pay_crc);
  int rc = cls_write_all(cb, inst, hdr, sizeof(hdr));
  if (rc != CLS_OK) return rc;
  if (pay_len > 0 && payload != NULL) {
    rc = cls_write_all(cb, inst, payload, pay_len);
    if (rc != CLS_OK) return rc;
  }
  return CLS_OK;
}

enum CsoKind { kKindNone = 0, kKindCso1 = 1, kKindCso2 = 2, kKindZso1 = 3 };

struct CsoHeader {
  CsoKind kind;
  uint64_t uncomp_size;
  uint32_t block_size;
  uint8_t version;
  uint8_t index_shift;
  uint32_t num_blocks;
  uint64_t table_end;
  uint64_t data_end;
};

static bool parse_cso_header(const uint8_t* p, size_t avail,
                             const CsoOpts& opts, CsoHeader* out) {
  if (avail < 28u) return false;
  CsoKind kind = kKindNone;
  if (memcmp(p, "CISO", 4) == 0) {
    if (!opts.enable_cso) return false;
    uint8_t ver = p[20];
    if (ver == 0 || ver == 1)
      kind = kKindCso1;
    else if (ver == 2 && ld32(p + 4) == 0x18u && p[22] == 0 && p[23] == 0)
      kind = kKindCso2;
    else
      return false;
  } else if (memcmp(p, "ZISO", 4) == 0) {
    if (!opts.enable_zso) return false;
    if (ld32(p + 4) == 0x18u && p[20] == 1 && p[22] == 0 && p[23] == 0)
      kind = kKindZso1;
    else
      return false;
  } else {
    return false;
  }

  uint64_t uncomp_size = ld64(p + 8);
  uint32_t block_size = ld32(p + 16);
  uint8_t shift = p[21];
  if (uncomp_size == 0 || uncomp_size > kMaxIsoBytes) return false;
  if (block_size < kMinBlockSize || block_size > kMaxBlockSize) return false;
  if ((block_size & (block_size - 1u)) != 0u && (block_size % 2048u) != 0u)
    return false;
  if (shift > kMaxIndexShift) return false;

  uint64_t nblocks64 = (uncomp_size + (uint64_t)block_size - 1u) / block_size;
  if (nblocks64 == 0 || nblocks64 > kMaxBlocks) return false;
  uint32_t num_blocks = (uint32_t)nblocks64;
  uint64_t table_end = 24ULL + ((uint64_t)num_blocks + 1ULL) * 4ULL;
  if (table_end > avail) return false;

  /* Verify monotonic non-decreasing index entries */
  uint64_t prev_off = ((uint64_t)(ld32(p + 24) & 0x7FFFFFFFu)) << shift;
  if (prev_off < table_end || prev_off > avail) return false;
  for (uint32_t i = 1; i <= num_blocks; i++) {
    uint64_t cur_off =
        ((uint64_t)(ld32(p + 24 + (size_t)i * 4u) & 0x7FFFFFFFu)) << shift;
    if (cur_off < prev_off || cur_off > avail) return false;
    uint64_t slot = cur_off - prev_off;
    if (slot > (uint64_t)block_size * 2u + 4096u) return false;
    prev_off = cur_off;
  }

  out->kind = kind;
  out->uncomp_size = uncomp_size;
  out->block_size = block_size;
  out->version = p[20];
  out->index_shift = shift;
  out->num_blocks = num_blocks;
  out->table_end = table_end;
  out->data_end = prev_off;
  return true;
}

static bool try_lz4_reencode(const uint8_t* raw, int raw_len,
                             const uint8_t* slot, int slot_len,
                             uint8_t* out_mode, int* out_comp_len,
                             std::vector<uint8_t>& tmp) {
  int max_dst = LZ4_compressBound(raw_len);
  if ((int)tmp.size() < max_dst) tmp.resize((size_t)max_dst);
  static const int kModes[] = {0, 9, 12, 1, 4, 6};
  for (int m : kModes) {
    int clen = 0;
    if (m == 0)
      clen = LZ4_compress_default((const char*)raw, (char*)tmp.data(), raw_len,
                                  max_dst);
    else
      clen = LZ4_compress_HC((const char*)raw, (char*)tmp.data(), raw_len,
                             max_dst, m);
    if (clen > 0 && clen <= slot_len &&
        memcmp(tmp.data(), slot, (size_t)clen) == 0) {
      *out_mode = (uint8_t)m;
      *out_comp_len = clen;
      return true;
    }
  }
  return false;
}

/* Trims trailing zeros from an LZ4-compressed slot if shift padding is present. */
static bool try_lz4_decode_match(const uint8_t* slot, size_t slot_len,
                                 uint32_t expected_raw, uint8_t shift,
                                 bool do_reencode,
                                 std::vector<uint8_t>& raw_out,
                                 std::vector<uint8_t>& tmp, uint8_t* out_mode,
                                 size_t* out_comp_len) {
  raw_out.resize(expected_raw);
  size_t max_pad = (shift > 0) ? ((size_t)1u << shift) - 1u : 0u;
  if (max_pad > slot_len) max_pad = slot_len;

  /* Exact length first, then trim up to 2^shift - 1 trailing pad bytes */
  for (size_t trim = 0; trim <= max_pad; trim++) {
    size_t clen = slot_len - trim;
    if (clen == 0) break;
    int dec = LZ4_decompress_safe((const char*)slot, (char*)raw_out.data(),
                                  (int)clen, (int)expected_raw);
    if (dec == (int)expected_raw) {
      if (!do_reencode) {
        *out_mode = 0;
        *out_comp_len = clen;
        return true;
      }
      int rlen = 0;
      if (try_lz4_reencode(raw_out.data(), (int)expected_raw, slot, (int)clen,
                           out_mode, &rlen, tmp) &&
          (size_t)rlen == clen) {
        *out_comp_len = clen;
        return true;
      }
    }
  }
  return false;
}

static bool encode_cso_span(const uint8_t* p, const CsoHeader& hdr,
                            const CsoOpts& opts,
                            std::vector<uint8_t>& payload) {
  payload.clear();
  std::vector<uint8_t> iso_stream;
  std::vector<uint8_t> meta_stream;
  std::vector<uint8_t> slot_vec, unpacked, diff, reenc, lz4_tmp;

  size_t table_bytes = ((size_t)hdr.num_blocks + 1u) * 4u;
  iso_stream.reserve((size_t)std::min<uint64_t>(hdr.uncomp_size, 16u << 20));
  meta_stream.reserve((size_t)hdr.num_blocks * 4u);

  const uint8_t* idx_ptr = p + 24;
  uint64_t first_off = ((uint64_t)(ld32(idx_ptr) & 0x7FFFFFFFu)) << hdr.index_shift;
  size_t hdr_pad_len = (size_t)(first_off - (24u + table_bytes));
  if (hdr_pad_len > 65535u) return false;
  append_u16(meta_stream, (uint16_t)hdr_pad_len);
  if (hdr_pad_len > 0) {
    meta_stream.insert(meta_stream.end(), p + 24u + table_bytes, p + first_off);
  }
  uint64_t rem_iso = hdr.uncomp_size;
  for (uint32_t i = 0; i < hdr.num_blocks; i++) {
    uint32_t e0 = ld32(idx_ptr + (size_t)i * 4u);
    uint32_t e1 = ld32(idx_ptr + (size_t)(i + 1u) * 4u);
    uint64_t off0 = ((uint64_t)(e0 & 0x7FFFFFFFu)) << hdr.index_shift;
    uint64_t off1 = ((uint64_t)(e1 & 0x7FFFFFFFu)) << hdr.index_shift;
    size_t slot_len = (size_t)(off1 - off0);
    const uint8_t* slot = p + off0;
    bool flag_hi = (e0 & 0x80000000u) != 0;
    uint32_t sector_len =
        (uint32_t)std::min<uint64_t>(hdr.block_size, rem_iso);
    rem_iso -= sector_len;

    bool is_uncomp = false;
    bool is_lz4 = false;
    if (hdr.kind == kKindCso1) {
      is_uncomp = flag_hi;
    } else if (hdr.kind == kKindZso1) {
      is_uncomp = flag_hi;
      is_lz4 = !flag_hi;
    } else { /* kKindCso2 */
      is_uncomp = (slot_len >= hdr.block_size);
      is_lz4 = (!is_uncomp && flag_hi);
    }

    if (is_uncomp && slot_len >= sector_len) {
      size_t pad_len = slot_len - sector_len;
      if (pad_len <= 65535u) {
        iso_stream.insert(iso_stream.end(), slot, slot + sector_len);
        uint8_t tag = kBlkUncomp | (pad_len > 0 ? kBlkHasPad : 0u);
        meta_stream.push_back(tag);
        if (pad_len > 0) {
          append_u16(meta_stream, (uint16_t)pad_len);
          meta_stream.insert(meta_stream.end(), slot + sector_len,
                             slot + slot_len);
        }
        continue;
      }
    } else if (!is_uncomp && !is_lz4 && slot_len > 0) {
      /* Raw Deflate block -> preflate */
      slot_vec.assign(slot, slot + slot_len);
      unpacked.clear();
      diff.clear();
      bool ok = preflate_decode(unpacked, diff, slot_vec) &&
                unpacked.size() == sector_len && diff.size() <= 65535u;
      if (ok) {
        size_t pad_len = 0;
        reenc.clear();
        ok = preflate_reencode(reenc, diff, unpacked) &&
             reenc.size() <= slot_len &&
             memcmp(reenc.data(), slot, reenc.size()) == 0;
        if (ok) {
          pad_len = slot_len - reenc.size();
          if (pad_len <= 65535u) {
            iso_stream.insert(iso_stream.end(), unpacked.begin(),
                              unpacked.end());
            uint8_t tag = kBlkDeflate | (pad_len > 0 ? kBlkHasPad : 0u);
            meta_stream.push_back(tag);
            append_u16(meta_stream, (uint16_t)diff.size());
            meta_stream.insert(meta_stream.end(), diff.begin(), diff.end());
            if (pad_len > 0) {
              append_u16(meta_stream, (uint16_t)pad_len);
              meta_stream.insert(meta_stream.end(), slot + reenc.size(),
                                 slot + slot_len);
            }
            continue;
          }
        }
      }
    } else if (!is_uncomp && is_lz4 && opts.enable_lz4_match && slot_len > 0) {
      uint8_t lz4_mode = 0;
      size_t comp_len = 0;
      if (try_lz4_decode_match(slot, slot_len, sector_len, hdr.index_shift,
                               true, unpacked, lz4_tmp, &lz4_mode, &comp_len)) {
        size_t pad_len = slot_len - comp_len;
        if (pad_len <= 65535u) {
          iso_stream.insert(iso_stream.end(), unpacked.begin(), unpacked.end());
          uint8_t tag = kBlkLz4 | (pad_len > 0 ? kBlkHasPad : 0u);
          meta_stream.push_back(tag);
          meta_stream.push_back(lz4_mode);
          append_u16(meta_stream, (uint16_t)comp_len);
          if (pad_len > 0) {
            append_u16(meta_stream, (uint16_t)pad_len);
            meta_stream.insert(meta_stream.end(), slot + comp_len,
                               slot + slot_len);
          }
          continue;
        }
      }
    }

    /* Fallback: verbatim raw slot (guarantees 100% bit-exactness) */
    if (slot_len > 65535u) return false;
    meta_stream.push_back(kBlkRawSlot);
    append_u16(meta_stream, (uint16_t)slot_len);
    meta_stream.insert(meta_stream.end(), slot, slot + slot_len);
  }

  /* Assemble payload: orig_hdr(24) | nblocks(4) | tbl(4) | iso(4) | meta(4) | tbl | iso | meta */
  size_t total =
      24u + 16u + table_bytes + iso_stream.size() + meta_stream.size();
  if (total > (size_t)UINT32_MAX) return false;
  payload.reserve(total);
  payload.insert(payload.end(), p, p + 24);
  append_u32(payload, hdr.num_blocks);
  append_u32(payload, (uint32_t)table_bytes);
  append_u32(payload, (uint32_t)iso_stream.size());
  append_u32(payload, (uint32_t)meta_stream.size());
  payload.insert(payload.end(), idx_ptr, idx_ptr + table_bytes);
  payload.insert(payload.end(), iso_stream.begin(), iso_stream.end());
  payload.insert(payload.end(), meta_stream.begin(), meta_stream.end());
  return true;
}

static bool decode_cso_payload(const uint8_t* pay, size_t pay_len,
                               uint32_t expect_raw_len,
                               std::vector<uint8_t>& out) {
  out.clear();
  if (pay_len < 40u) return false;
  CsoOpts all_on;
  init_default_opts(&all_on);
  uint32_t num_blocks = ld32(pay + 24);
  uint32_t table_bytes = ld32(pay + 28);
  uint32_t iso_bytes = ld32(pay + 32);
  uint32_t meta_bytes = ld32(pay + 36);

  if (num_blocks == 0 || num_blocks > kMaxBlocks) return false;
  if (table_bytes != (num_blocks + 1u) * 4u) return false;
  if (iso_bytes > kMaxIsoBytes) return false;
  if (40ULL + table_bytes + iso_bytes + meta_bytes != pay_len) return false;

  const uint8_t* orig_hdr = pay;
  const uint8_t* idx_ptr = pay + 40u;
  const uint8_t* iso_ptr = idx_ptr + table_bytes;
  const uint8_t* meta_ptr = iso_ptr + iso_bytes;

  uint64_t uncomp_size = ld64(orig_hdr + 8);
  uint32_t block_size = ld32(orig_hdr + 16);
  uint8_t shift = orig_hdr[21];
  if (uncomp_size == 0 || uncomp_size > kMaxIsoBytes) return false;
  if (block_size < kMinBlockSize || block_size > kMaxBlockSize) return false;
  if (shift > kMaxIndexShift) return false;
  if (((uncomp_size + block_size - 1u) / block_size) != num_blocks)
    return false;

  out.assign(expect_raw_len, 0u);
  if (24u + table_bytes > expect_raw_len) return false;
  memcpy(out.data(), orig_hdr, 24u);
  memcpy(out.data() + 24u, idx_ptr, table_bytes);

  size_t iso_pos = 0;
  size_t meta_pos = 0;
  if (meta_pos + 2u > meta_bytes) return false;
  uint16_t hdr_pad_len = ld16(meta_ptr + meta_pos);
  meta_pos += 2u;
  if (meta_pos + hdr_pad_len > meta_bytes) return false;
  if (24u + table_bytes + hdr_pad_len > expect_raw_len) return false;
  if (hdr_pad_len > 0) {
    memcpy(out.data() + 24u + table_bytes, meta_ptr + meta_pos, hdr_pad_len);
    meta_pos += hdr_pad_len;
  }
  uint64_t rem_iso = uncomp_size;
  std::vector<uint8_t> sector, diff, reenc, lz4_buf;

  for (uint32_t i = 0; i < num_blocks; i++) {
    uint32_t e0 = ld32(idx_ptr + (size_t)i * 4u);
    uint32_t e1 = ld32(idx_ptr + (size_t)(i + 1u) * 4u);
    uint64_t off0 = ((uint64_t)(e0 & 0x7FFFFFFFu)) << shift;
    uint64_t off1 = ((uint64_t)(e1 & 0x7FFFFFFFu)) << shift;
    if (off1 < off0 || off1 > expect_raw_len) return false;
    size_t slot_len = (size_t)(off1 - off0);
    uint32_t sector_len = (uint32_t)std::min<uint64_t>(block_size, rem_iso);
    rem_iso -= sector_len;

    if (meta_pos >= meta_bytes) return false;
    uint8_t raw_tag = meta_ptr[meta_pos++];
    bool has_pad = (raw_tag & kBlkHasPad) != 0u;
    uint8_t tag = raw_tag & 0x7Fu;

    size_t written = 0;
    if (tag == kBlkUncomp) {
      if (iso_pos + sector_len > iso_bytes || sector_len > slot_len)
        return false;
      memcpy(out.data() + off0, iso_ptr + iso_pos, sector_len);
      iso_pos += sector_len;
      written = sector_len;
    } else if (tag == kBlkDeflate) {
      if (meta_pos + 2u > meta_bytes) return false;
      uint16_t dlen = ld16(meta_ptr + meta_pos);
      meta_pos += 2u;
      if (meta_pos + dlen > meta_bytes || iso_pos + sector_len > iso_bytes)
        return false;
      diff.assign(meta_ptr + meta_pos, meta_ptr + meta_pos + dlen);
      meta_pos += dlen;
      sector.assign(iso_ptr + iso_pos, iso_ptr + iso_pos + sector_len);
      iso_pos += sector_len;
      reenc.clear();
      if (!preflate_reencode(reenc, diff, sector) || reenc.size() > slot_len)
        return false;
      memcpy(out.data() + off0, reenc.data(), reenc.size());
      written = reenc.size();
    } else if (tag == kBlkLz4) {
      if (meta_pos + 3u > meta_bytes) return false;
      uint8_t mode = meta_ptr[meta_pos++];
      uint16_t clen = ld16(meta_ptr + meta_pos);
      meta_pos += 2u;
      if (iso_pos + sector_len > iso_bytes || clen > slot_len) return false;
      int max_dst = LZ4_compressBound((int)sector_len);
      lz4_buf.resize((size_t)max_dst);
      int got = 0;
      if (mode == 0u)
        got = LZ4_compress_default((const char*)(iso_ptr + iso_pos),
                                   (char*)lz4_buf.data(), (int)sector_len,
                                   max_dst);
      else if (mode <= 12u)
        got = LZ4_compress_HC((const char*)(iso_ptr + iso_pos),
                              (char*)lz4_buf.data(), (int)sector_len, max_dst,
                              (int)mode);
      else
        return false;
      if (got != (int)clen) return false;
      memcpy(out.data() + off0, lz4_buf.data(), (size_t)got);
      iso_pos += sector_len;
      written = (size_t)got;
    } else if (tag == kBlkRawSlot) {
      if (has_pad || meta_pos + 2u > meta_bytes) return false;
      uint16_t slen = ld16(meta_ptr + meta_pos);
      meta_pos += 2u;
      if (meta_pos + slen > meta_bytes || slen != slot_len) return false;
      memcpy(out.data() + off0, meta_ptr + meta_pos, slen);
      meta_pos += slen;
      written = slen;
    } else {
      return false;
    }

    if (has_pad) {
      if (meta_pos + 2u > meta_bytes) return false;
      uint16_t pad_len = ld16(meta_ptr + meta_pos);
      meta_pos += 2u;
      if (meta_pos + pad_len > meta_bytes || written + pad_len != slot_len)
        return false;
      memcpy(out.data() + off0 + written, meta_ptr + meta_pos, pad_len);
      meta_pos += pad_len;
    } else if (written != slot_len) {
      return false;
    }
  }

  return iso_pos == iso_bytes && meta_pos == meta_bytes;
}

static int compress_chunk(CLS_CALLBACK cb, void* inst, const uint8_t* buf,
                          size_t len, const CsoOpts& opts,
                          std::vector<uint8_t>& pay,
                          std::vector<uint8_t>& check) {
  size_t raw_start = 0;
  size_t pos = 0;
  while (pos + 28u <= len) {
    uint8_t b = buf[pos];
    CsoHeader hdr;
    bool ok = false;
    if ((b == 'C' && opts.enable_cso && buf[pos + 1] == 'I') ||
        (b == 'Z' && opts.enable_zso && buf[pos + 1] == 'I')) {
      ok = parse_cso_header(buf + pos, len - pos, opts, &hdr);
    }

    if (ok) {
      size_t span = (size_t)hdr.data_end;
      if (encode_cso_span(buf + pos, hdr, opts, pay)) {
        bool verified = true;
        if (opts.verify_roundtrip) {
          verified =
              decode_cso_payload(pay.data(), pay.size(), (uint32_t)span,
                                 check) &&
              check.size() == span && memcmp(check.data(), buf + pos, span) == 0;
        }
        if (verified) {
          if (pos > raw_start) {
            size_t rlen = pos - raw_start;
            uint32_t rcrc = crc32_ieee_update(0u, buf + raw_start, rlen);
            int rc = emit_record(cb, inst, kRecRaw, (uint32_t)rlen,
                                 buf + raw_start, (uint32_t)rlen, rcrc, rcrc);
            if (rc != CLS_OK) return rc;
          }
          uint32_t rcrc = crc32_ieee_update(0u, buf + pos, span);
          uint32_t pcrc = crc32_ieee_update(0u, pay.data(), pay.size());
          int rc = emit_record(cb, inst, kRecCso, (uint32_t)span, pay.data(),
                               (uint32_t)pay.size(), rcrc, pcrc);
          if (rc != CLS_OK) return rc;
          pos += span;
          raw_start = pos;
          continue;
        }
      }
    }
    pos++;
  }

  if (len > raw_start) {
    size_t rlen = len - raw_start;
    uint32_t rcrc = crc32_ieee_update(0u, buf + raw_start, rlen);
    return emit_record(cb, inst, kRecRaw, (uint32_t)rlen, buf + raw_start,
                       (uint32_t)rlen, rcrc, rcrc);
  }
  return CLS_OK;
}

static int do_compress(CLS_CALLBACK cb, void* inst, const CsoOpts& opts) {
  uint8_t shdr[kStreamHdrSize];
  memcpy(shdr, kMagic, 4);
  shdr[4] = kFormatVersion;
  shdr[5] = 0;
  shdr[6] = 0;
  shdr[7] = 0;
  st32(shdr + 8, crc32_ieee_update(0u, shdr, 8));
  int rc = cls_write_all(cb, inst, shdr, sizeof(shdr));
  if (rc != CLS_OK) return rc;

  std::vector<uint8_t> chunk, pay, check;
  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;

  for (;;) {
    chunk.clear();
    while (chunk.size() < opts.chunk_size) {
      size_t want =
          std::min<size_t>(kIoQuantum, opts.chunk_size - chunk.size());
      size_t old_sz = chunk.size();
      try {
        chunk.resize(old_sz + want);
      } catch (const std::bad_alloc&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      }
      int got = cb(inst, CLS_PARTIAL_READ, chunk.data() + old_sz, (int)want);
      if (got < 0) return got;
      chunk.resize(old_sz + (size_t)got);
      if (got == 0) break;
    }
    if (chunk.empty()) break;

    total_raw += (uint64_t)chunk.size();
    stream_crc = crc32_ieee_update(stream_crc, chunk.data(), chunk.size());

    rc = compress_chunk(cb, inst, chunk.data(), chunk.size(), opts, pay, check);
    if (rc != CLS_OK) return rc;
  }

  return emit_record(cb, inst, kRecEnd, (uint32_t)(total_raw & 0xFFFFFFFFu),
                     NULL, (uint32_t)(total_raw >> 32), stream_crc, 0u);
}

static int do_decompress(CLS_CALLBACK cb, void* inst) {
  uint8_t shdr[kStreamHdrSize];
  int hr = cls_read_full(cb, inst, shdr, sizeof(shdr));
  if (hr < 0) return hr;
  if (hr != (int)sizeof(shdr)) return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (memcmp(shdr, kMagic, 4) != 0 || shdr[4] != kFormatVersion ||
      shdr[5] != 0 || shdr[6] != 0 || shdr[7] != 0)
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (ld32(shdr + 8) != crc32_ieee_update(0u, shdr, 8))
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  std::vector<uint8_t> pay, out;
  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;

  for (;;) {
    uint8_t rhdr[kRecHdrSize];
    int rr = cls_read_full(cb, inst, rhdr, sizeof(rhdr));
    if (rr < 0) return rr;
    if (rr != (int)sizeof(rhdr)) return CLS_ERROR_BAD_COMPRESSED_DATA;

    uint8_t kind = rhdr[0];
    if (rhdr[1] != 0 || rhdr[2] != 0 || rhdr[3] != 0)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    uint32_t raw_len = ld32(rhdr + 4);
    uint32_t pay_len = ld32(rhdr + 8);
    uint32_t want_raw_crc = ld32(rhdr + 12);
    uint32_t want_pay_crc = ld32(rhdr + 16);

    if (kind == kRecEnd) {
      uint64_t expected_total =
          (uint64_t)raw_len | ((uint64_t)pay_len << 32);
      if (expected_total != total_raw || want_raw_crc != stream_crc ||
          want_pay_crc != 0u)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      uint8_t extra = 0;
      int er = cb(inst, CLS_PARTIAL_READ, &extra, 1);
      if (er < 0) return er;
      if (er != 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
      return CLS_OK;
    }

    if (kind == kRecRaw) {
      if (pay_len != raw_len || want_pay_crc != want_raw_crc ||
          raw_len > kMaxChunkSize)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      try {
        pay.resize(std::min<size_t>(raw_len, kIoQuantum));
      } catch (const std::bad_alloc&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      }
      uint32_t rec_crc = 0;
      size_t rem = raw_len;
      while (rem > 0) {
        size_t take = std::min<size_t>(rem, pay.size());
        int gr = cls_read_full(cb, inst, pay.data(), take);
        if (gr < 0) return gr;
        if (gr != (int)take) return CLS_ERROR_BAD_COMPRESSED_DATA;
        rec_crc = crc32_ieee_update(rec_crc, pay.data(), take);
        stream_crc = crc32_ieee_update(stream_crc, pay.data(), take);
        int wr = cls_write_all(cb, inst, pay.data(), take);
        if (wr != CLS_OK) return wr;
        rem -= take;
      }
      if (rec_crc != want_raw_crc) return CLS_ERROR_BAD_COMPRESSED_DATA;
      total_raw += raw_len;
    } else if (kind == kRecCso) {
      if (raw_len < 28u || raw_len > kMaxChunkSize || pay_len < 40u ||
          pay_len > kMaxChunkSize * 2u)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      try {
        pay.resize(pay_len);
      } catch (const std::bad_alloc&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      }
      int gr = cls_read_full(cb, inst, pay.data(), pay_len);
      if (gr < 0) return gr;
      if (gr != (int)pay_len) return CLS_ERROR_BAD_COMPRESSED_DATA;
      /* Verify payload CRC-32 BEFORE decoding. */
      if (crc32_ieee_update(0u, pay.data(), pay_len) != want_pay_crc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (!decode_cso_payload(pay.data(), pay.size(), raw_len, out))
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (crc32_ieee_update(0u, out.data(), out.size()) != want_raw_crc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      stream_crc = crc32_ieee_update(stream_crc, out.data(), out.size());
      int wr = cls_write_all(cb, inst, out.data(), out.size());
      if (wr != CLS_OK) return wr;
      total_raw += out.size();
    } else {
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
  }
}

static int do_probe(CLS_CALLBACK cb, void* inst) {
  uint8_t hdr[24];
  int got = cls_read_full(cb, inst, hdr, sizeof(hdr));
  if (got < 0) return got;
  if (got < 24) return 0;
  if (memcmp(hdr, "CISO", 4) != 0 && memcmp(hdr, "ZISO", 4) != 0) return 0;
  uint32_t hdr_sz = ld32(hdr + 4);
  uint64_t uncomp_sz = ld64(hdr + 8);
  uint32_t blk_sz = ld32(hdr + 16);
  uint8_t ver = hdr[20];
  uint8_t shift = hdr[21];
  if ((hdr_sz != 0u && hdr_sz != 24u) ||
      uncomp_sz == 0u || uncomp_sz > kMaxIsoBytes ||
      blk_sz < kMinBlockSize || blk_sz > kMaxBlockSize ||
      ((blk_sz & (blk_sz - 1u)) != 0u && (blk_sz % 2048u) != 0u) ||
      shift > kMaxIndexShift)
    return 0;
  if (hdr[0] == 'C') return (ver == 1u || ver == 2u) ? 100 : 0;
  return (ver == 1u) ? 100 : 0;
}

static int clamp_mem_i32(uint64_t bytes) {
  if (bytes > (uint64_t)INT_MAX) return INT_MAX;
  return (int)bytes;
}

} // namespace

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void* instance) {
  if (!callback) return CLS_ERROR_GENERAL;

  try {
    switch (op) {
    case CLS_INIT:
      callback(instance, CLS_ID, (void*)"cso.freearc-c", 0);
      callback(instance, CLS_VERSION, (void*)"1.6.0", 0);
      callback(instance, CLS_THREAD_SAFE, NULL, 1);
      callback(instance, CLS_STREAM_MODE, NULL,
               CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC);
      return CLS_OK;

    case CLS_DONE:
    case CLS_FLUSH:
      return CLS_OK;

    case CLS_PROBE:
      return do_probe(callback, instance);

    case CLS_PREPARE_METHOD: {
      char raw[CLS_MAX_PARAMSTR_SIZE];
      memset(raw, 0, sizeof(raw));
      int rc = callback(instance, CLS_GET_PARAMSTR, raw, sizeof(raw));
      if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
      CsoOpts opts;
      rc = parse_params(raw, &opts);
      if (rc != CLS_OK) return rc;
      uint64_t blk = opts.chunk_size;
      callback(instance, CLS_BLOCK, NULL, clamp_mem_i32(blk));
      callback(instance, CLS_MEMORY, NULL, clamp_mem_i32(blk * 3ULL + (16ULL << 20)));
      callback(instance, CLS_DECOMPRESSION_MEMORY, NULL,
               clamp_mem_i32(blk * 2ULL + (16ULL << 20)));
      callback(instance, CLS_EXPAND_DATA, NULL, 1);
      return CLS_OK;
    }

    case CLS_COMPRESS: {
      char raw[CLS_MAX_PARAMSTR_SIZE];
      memset(raw, 0, sizeof(raw));
      int rc = callback(instance, CLS_GET_PARAMSTR, raw, sizeof(raw));
      if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
      CsoOpts opts;
      rc = parse_params(raw, &opts);
      if (rc != CLS_OK) return rc;
      return do_compress(callback, instance, opts);
    }

    case CLS_DECOMPRESS:
      return do_decompress(callback, instance);

    default:
      return CLS_ERROR_NOT_IMPLEMENTED;
    }
  } catch (const std::bad_alloc&) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    return CLS_ERROR_GENERAL;
  }
}
