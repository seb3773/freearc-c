/*
 * cls-nest.cpp - Native 64-bit CLS v0.10 recursive bit-exact precompressor
 * with data/meta/coded stream separation for FreeArc-c.
 *
 * Recursively unfolds nested containers (ZIP/DOCX/APK/EPUB, GZIP, TAR, PNG
 * IDAT, Zstandard frames) and losslessly recompresses JPEG leaves
 * with Brunsli. Deflate payloads are represented by preflate diffs; all raw
 * plaintexts land in one contiguous data stream, headers/diffs/recipes in the
 * meta stream, and Brunsli / non-reproducible dense frames in the coded
 * stream.
 *
 * Stream format (NST1 v1):
 *   Stream Header (12 bytes):
 *     "NST1" (4) | version=1 (1) | flags=0 (1) | reserved=0 (2) | crc32 (4 LE)
 *   Records (20-byte header):
 *     kind (1): 0x00 RAW literal, 0x01 NEST 3-stream chunk, 0xFF END
 *     flags (1): 0, reserved (2): 0
 *     raw_len (4 LE), pay_len (4 LE), raw_crc32 (4 LE), pay_crc32 (4 LE)
 *     payload[pay_len]
 *
 *   kRecNest payload:
 *     data_len(4) | meta_len(4) | coded_len(4) | recipe_len(4) |
 *     data_stream | meta_stream | coded_stream | recipe_bytes
 *
 * Thread safety: all codecs are stateless / per-call contexts -> 1.
 */

#include <limits.h>
#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <new>
#include <vector>

#include "nest_encode.hpp"
#include "nest_decode.hpp"

namespace {

using nest::Bytes;
using nest::NestOpts;

constexpr uint8_t kStreamMagic[4] = {'N', 'S', 'T', '1'};
constexpr uint8_t kStreamVersion = 1;
constexpr size_t kStreamHdrSize = 12;
constexpr size_t kRecHdrSize = 20;

constexpr uint8_t kRecRaw = 0x00;
constexpr uint8_t kRecNest = 0x01;
constexpr uint8_t kRecEnd = 0xFF;

static int cls_write_all(CLS_CALLBACK cb, void* inst, const uint8_t* data,
                         size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = std::min<size_t>(len - off, (size_t)INT_MAX);
    int rc = cb(inst, CLS_FULL_WRITE, (void*)(data + off), (int)chunk);
    if (rc < 0) return rc;
    if (rc == 0) return CLS_ERROR_WRITE;
    if ((size_t)rc > chunk) return CLS_ERROR_WRITE;
    off += (size_t)rc;
  }
  return CLS_OK;
}

static int cls_read_full(CLS_CALLBACK cb, void* inst, uint8_t* dst,
                         size_t len) {
  size_t off = 0;
  int use_partial = 0;
  while (off < len) {
    size_t chunk = std::min<size_t>(len - off, (size_t)INT_MAX);
    int rc = cb(inst, use_partial ? CLS_PARTIAL_READ : CLS_FULL_READ,
                dst + off, (int)chunk);
    if (rc == CLS_ERROR_NOT_IMPLEMENTED && !use_partial) {
      use_partial = 1;
      rc = cb(inst, CLS_PARTIAL_READ, dst + off, (int)chunk);
    }
    if (rc < 0) return rc;
    if (rc == 0) break;
    if ((size_t)rc > chunk) return CLS_ERROR_READ;
    off += (size_t)rc;
  }
  if (off > (size_t)INT_MAX) return CLS_ERROR_READ;
  return (int)off;
}

static int emit_record(CLS_CALLBACK cb, void* inst, uint8_t kind,
                       uint32_t raw_crc, uint32_t raw_len,
                       const uint8_t* payload, uint32_t pay_len,
                       uint32_t pay_crc) {
  uint8_t hdr[kRecHdrSize];
  hdr[0] = kind;
  hdr[1] = 0;
  hdr[2] = 0;
  hdr[3] = 0;
  nest::st32(hdr + 4, raw_len);
  nest::st32(hdr + 8, pay_len);
  nest::st32(hdr + 12, raw_crc);
  nest::st32(hdr + 16, pay_crc);
  int rc = cls_write_all(cb, inst, hdr, sizeof(hdr));
  if (rc != CLS_OK) return rc;
  if (pay_len > 0 && payload) {
    rc = cls_write_all(cb, inst, payload, pay_len);
    if (rc != CLS_OK) return rc;
  }
  return CLS_OK;
}

static bool encode_chunk(const uint8_t* buf, size_t len, const NestOpts& opts,
                         Bytes& payload) {
  payload.clear();
  if (len == 0 || len > nest::kMaxChunkSize) return false;
  nest::EncCtx c(opts);
  c.budget = std::min<uint64_t>(opts.max_exp, nest::decode_budget(len));
  c.expanded = 0;
  c.transformed = false;
  Bytes recipe;
  if (opts.swap16) {
    Bytes swapped, inner;
    nest::swap16_bytes(buf, len, swapped);
    if (!nest::encode_region(c, swapped.data(), swapped.size(), 0, inner))
      return false;
    recipe.push_back(nest::kTagSwap16);
    recipe.insert(recipe.end(), inner.begin(), inner.end());
    c.transformed = true;
  } else if (opts.eol) {
    Bytes lf, meta;
    if (nest::eol_normalize_crlf_to_lf(buf, len, lf, meta) &&
        c.add_expanded(lf.size())) {
      Bytes meta_ref, inner;
      if (!c.emit_ref(1, meta.data(), meta.size(), meta_ref)) return false;
      if (!nest::encode_region(c, lf.data(), lf.size(), 0, inner)) return false;
      recipe.push_back(nest::kTagEol);
      recipe.insert(recipe.end(), meta_ref.begin(), meta_ref.end());
      recipe.insert(recipe.end(), inner.begin(), inner.end());
      c.transformed = true;
    } else if (!nest::encode_region(c, buf, len, 0, recipe)) {
      return false;
    }
  } else {
    if (!nest::encode_region(c, buf, len, 0, recipe)) return false;
  }
  if (!c.transformed) return false;
  uint64_t dlen = c.st[0].size();
  uint64_t mlen = opts.flat ? 0 : c.st[1].size();
  uint64_t clen = opts.flat ? 0 : c.st[2].size();
  if (dlen > nest::kMaxPayload || mlen > nest::kMaxPayload ||
      clen > nest::kMaxPayload)
    return false;
  if (recipe.size() > nest::kMaxRecipe) return false;
  uint64_t total = 16ULL + dlen + mlen + clen + (uint64_t)recipe.size();
  if (total > nest::kMaxPayload) return false;
  payload.reserve((size_t)total);
  nest::append_u32(payload, (uint32_t)dlen);
  nest::append_u32(payload, (uint32_t)mlen);
  nest::append_u32(payload, (uint32_t)clen);
  nest::append_u32(payload, (uint32_t)recipe.size());
  payload.insert(payload.end(), c.st[0].begin(), c.st[0].end());
  if (!opts.flat) {
    payload.insert(payload.end(), c.st[1].begin(), c.st[1].end());
    payload.insert(payload.end(), c.st[2].begin(), c.st[2].end());
  }
  payload.insert(payload.end(), recipe.begin(), recipe.end());
  return true;
}

static int get_params(CLS_CALLBACK cb, void* inst, NestOpts* opts,
                      char* raw, size_t raw_size) {
  memset(raw, 0, raw_size);
  int rc = cb(inst, CLS_GET_PARAMSTR, raw, (int)raw_size);
  if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
  raw[raw_size - 1] = '\0';
  return nest::parse_params(raw, opts);
}

static int do_compress(CLS_CALLBACK cb, void* inst, const NestOpts& opts) {
  uint8_t shdr[kStreamHdrSize];
  memcpy(shdr, kStreamMagic, 4);
  shdr[4] = kStreamVersion;
  shdr[5] = 0;
  shdr[6] = 0;
  shdr[7] = 0;
  nest::st32(shdr + 8, nest::crc32_update(0u, shdr, 8));
  int rc = cls_write_all(cb, inst, shdr, sizeof(shdr));
  if (rc != CLS_OK) return rc;

  Bytes chunk, payload, check;
  chunk.reserve(std::min<size_t>(opts.chunk_size, 1024u * 1024u));
  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;

  for (;;) {
    chunk.clear();
    while (chunk.size() < opts.chunk_size) {
      size_t want =
          std::min<size_t>(nest::kIoQuantum, opts.chunk_size - chunk.size());
      size_t old_sz = chunk.size();
      chunk.resize(old_sz + want);
      int got = cb(inst, CLS_PARTIAL_READ, chunk.data() + old_sz, (int)want);
      if (got < 0) return got;
      if ((size_t)got > want) return CLS_ERROR_READ;
      chunk.resize(old_sz + (size_t)got);
      if (got == 0) break;
    }
    if (chunk.empty()) break;

    uint32_t rcrc = nest::crc32_update(0u, chunk.data(), chunk.size());
    total_raw += (uint64_t)chunk.size();
    stream_crc = nest::crc32_update(stream_crc, chunk.data(), chunk.size());

    bool ok = encode_chunk(chunk.data(), chunk.size(), opts, payload);
    if (ok && opts.verify) {
      if (!nest::decode_nest_payload(payload.data(), payload.size(),
                                     (uint32_t)chunk.size(), check) ||
          check.size() != chunk.size() ||
          (chunk.size() > 0 &&
           memcmp(check.data(), chunk.data(), chunk.size()) != 0)) {
        ok = false;
      }
    }
    if (ok) {
      uint32_t pcrc = nest::crc32_update(0u, payload.data(), payload.size());
      rc = emit_record(cb, inst, kRecNest, rcrc, (uint32_t)chunk.size(),
                       payload.data(), (uint32_t)payload.size(), pcrc);
    } else {
      rc = emit_record(cb, inst, kRecRaw, rcrc, (uint32_t)chunk.size(),
                       chunk.data(), (uint32_t)chunk.size(), rcrc);
    }
    if (rc != CLS_OK) return rc;
  }

  return emit_record(cb, inst, kRecEnd, stream_crc,
                     (uint32_t)(total_raw & 0xFFFFFFFFu), NULL,
                     (uint32_t)(total_raw >> 32), 0u);
}

static int read_payload(CLS_CALLBACK cb, void* inst, Bytes& dst, uint32_t len) {
  dst.clear();
  if (len > 16u * 1024u * 1024u)
    dst.reserve(16u * 1024u * 1024u);
  else
    dst.reserve(len);
  uint64_t got = 0;
  while (got < (uint64_t)len) {
    size_t take =
        std::min<size_t>((uint64_t)len - got, nest::kIoQuantum);
    size_t old = dst.size();
    dst.resize(old + take);
    int r = cls_read_full(cb, inst, dst.data() + old, take);
    if (r < 0) return r;
    if ((size_t)r != take) return CLS_ERROR_BAD_COMPRESSED_DATA;
    got += take;
  }
  return CLS_OK;
}

static int do_decompress(CLS_CALLBACK cb, void* inst) {
  uint8_t shdr[kStreamHdrSize];
  int hr = cls_read_full(cb, inst, shdr, sizeof(shdr));
  if (hr < 0) return hr;
  if (hr != (int)sizeof(shdr)) return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (memcmp(shdr, kStreamMagic, 4) != 0 || shdr[4] != kStreamVersion ||
      shdr[5] != 0 || shdr[6] != 0 || shdr[7] != 0)
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (nest::ld32(shdr + 8) != nest::crc32_update(0u, shdr, 8))
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  Bytes payload, out;
  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;

  for (;;) {
    uint8_t rh[kRecHdrSize];
    int rr = cls_read_full(cb, inst, rh, sizeof(rh));
    if (rr < 0) return rr;
    if (rr != (int)sizeof(rh)) return CLS_ERROR_BAD_COMPRESSED_DATA;

    uint8_t kind = rh[0];
    if (rh[1] != 0 || rh[2] != 0 || rh[3] != 0)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    uint32_t raw_len = nest::ld32(rh + 4);
    uint32_t pay_len = nest::ld32(rh + 8);
    uint32_t raw_crc = nest::ld32(rh + 12);
    uint32_t pay_crc = nest::ld32(rh + 16);

    if (kind == kRecEnd) {
      uint64_t expect_total =
          (uint64_t)raw_len | ((uint64_t)pay_len << 32);
      if (expect_total != total_raw || raw_crc != stream_crc ||
          pay_crc != 0u)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      uint8_t extra = 0;
      int er = cb(inst, CLS_PARTIAL_READ, &extra, 1);
      if (er < 0) return er;
      if (er != 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
      return CLS_OK;
    }

    if (kind != kRecRaw && kind != kRecNest)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (raw_len > nest::kMaxChunkSize)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    uint64_t max_pay =
        (kind == kRecRaw) ? (uint64_t)nest::kMaxChunkSize
                          : (uint64_t)nest::kMaxPayload;
    if ((uint64_t)pay_len > max_pay) return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (kind == kRecRaw) {
      if (pay_len != raw_len || pay_crc != raw_crc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    } else {
      if (pay_len < 16) return CLS_ERROR_BAD_COMPRESSED_DATA;
    }

    int pr = read_payload(cb, inst, payload, pay_len);
    if (pr != CLS_OK) return pr;
    /* Verify payload CRC BEFORE parsing recipes or invoking decoders. */
    if (nest::crc32_update(0u, payload.data(), payload.size()) != pay_crc)
      return CLS_ERROR_BAD_COMPRESSED_DATA;

    if (kind == kRecRaw) {
      int wr = cls_write_all(cb, inst, payload.data(), payload.size());
      if (wr != CLS_OK) return wr;
      stream_crc =
          nest::crc32_update(stream_crc, payload.data(), payload.size());
      total_raw += raw_len;
    } else {
      if (!nest::decode_nest_payload(payload.data(), payload.size(), raw_len,
                                     out))
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (nest::crc32_update(0u, out.data(), out.size()) != raw_crc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      int wr = cls_write_all(cb, inst, out.data(), out.size());
      if (wr != CLS_OK) return wr;
      stream_crc = nest::crc32_update(stream_crc, out.data(), out.size());
      total_raw += out.size();
    }
  }
}

static int do_probe(CLS_CALLBACK cb, void* inst) {
  uint8_t buf[512];
  int got = cls_read_full(cb, inst, buf, sizeof(buf));
  if (got < 0) return got;
  if (got >= 8 && memcmp(buf, "\x89PNG\r\n\x1a\n", 8) == 0) return 95;
  if (got >= 4 && memcmp(buf, "PK\x03\x04", 4) == 0) return 90;
  if (got >= 4 && buf[0] == 0x28 && buf[1] == 0xB5 && buf[2] == 0x2F &&
      buf[3] == 0xFD)
    return 90;
  if (got >= 3 && buf[0] == 0x1F && buf[1] == 0x8B && buf[2] == 0x08) return 90;
  if (got >= 3 && buf[0] == 0xFF && buf[1] == 0xD8 && buf[2] == 0xFF) return 85;
  if (got >= 512 && nest::tar_header_quick(buf)) return 85;
  return 0;
}

static int clamp_mem_i32(uint64_t bytes) {
  if (bytes > (uint64_t)INT_MAX) return INT_MAX;
  return (int)bytes;
}

}  // namespace

NEST_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void* instance) {
  if (!callback) return CLS_ERROR_GENERAL;
  try {
    switch (op) {
      case CLS_INIT:
        callback(instance, CLS_ID, (void*)"nest.freearc-c", 0);
        callback(instance, CLS_VERSION, (void*)"1.0.0", 0);
        (void)callback(instance, CLS_DESC, (void *)"Lossless nested container expander (ZIP/GZIP/etc.)", 0);
        (void)callback(instance, CLS_HELP, (void *)"Usage: -mnest[:flat=0|1][:brotli=0|1][:b=size][:verify=0|1]", 0);
        callback(instance, CLS_THREAD_SAFE, NULL, 1);
        callback(instance, CLS_STREAM_MODE, NULL,
                 CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE |
                     CLS_MODE_DETERMINISTIC);
        return CLS_OK;

      case CLS_DONE:
      case CLS_FLUSH:
        return CLS_OK;

      case CLS_PROBE:
        return do_probe(callback, instance);

      case CLS_PREPARE_METHOD: {
        char raw[CLS_MAX_PARAMSTR_SIZE];
        NestOpts opts;
        int rc = get_params(callback, instance, &opts, raw, sizeof(raw));
        if (rc != CLS_OK) return rc;
        uint64_t blk = opts.chunk_size;
        callback(instance, CLS_BLOCK, NULL, clamp_mem_i32(blk));
        callback(instance, CLS_MEMORY, NULL,
                 clamp_mem_i32(opts.max_exp + blk * 2ULL));
        callback(instance, CLS_DECOMPRESSION_MEMORY, NULL,
                 clamp_mem_i32(opts.max_exp + blk));
        callback(instance, CLS_EXPAND_DATA, NULL, 1);
        return CLS_OK;
      }

      case CLS_COMPRESS: {
        char raw[CLS_MAX_PARAMSTR_SIZE];
        NestOpts opts;
        int rc = get_params(callback, instance, &opts, raw, sizeof(raw));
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
