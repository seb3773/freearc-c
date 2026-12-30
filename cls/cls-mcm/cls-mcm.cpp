// cls-mcm.cpp - FreeArc-c CLS v0.11 plugin "mcm" (MCM1 v1 container).
//
// CLS glue only; the implementation is split into five headers:
//   mcm1_rules.h       shared MCM1 format constants and validation rules
//   mcm_options.hpp    strict options parser, canonical form, memory estimates
//   mcm_container.hpp  CRC-32, endian helpers, record helpers, callback I/O
//   mcm_classify.hpp   content classification and profile mapping
//   mcm_codec.hpp      mcm mode dispatch, REC_MCM codec, record emitter
//
// MCM1 v1 container (all integers little-endian):
//   12-byte stream header: "MCM1", version u8=1, flags u8=0, reserved u16=0,
//                          hdr_crc32 over the first 8 bytes.
//   20-byte record header: kind u8 (0=RAW, 1=MCM, 0xFF=END), reserved[3]=0,
//                          raw_len u32, pay_len u32, raw_crc32 u32, pay_crc32 u32.
//   REC_MCM payload: 4-byte sub-header (mode u8, mem_level u8, filters u8,
//                    reserved u8=0) followed by the raw mcm block stream
//                    (range-coded bytes; the decoded stream starts with
//                    filtered_len u32 LE, then filtered_len filtered bytes).
//   REC_RAW payload: raw bytes (raw_len == pay_len, raw_crc == pay_crc).
//   REC_END: all fields zero, no trailing bytes allowed.
//
// 100% in memory: no stdio, no iostreams, no exit/abort. All exceptions are
// caught inside ClsMain.

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "mcm_codec.hpp"

#if defined(_WIN32)
#define MCM_EXPORT __declspec(dllexport)
#else
#define MCM_EXPORT __attribute__((visibility("default")))
#endif

namespace {

using namespace mcm_cls;

static int do_compress(CLS_CALLBACK cb, void* inst) {
  char pbuf[CLS_MAX_PARAMSTR_SIZE];
  int r = get_paramstr(cb, inst, pbuf, sizeof(pbuf));
  if (r < 0) return r;
  Options o;
  if (!parse_params(pbuf, o)) return CLS_ERROR_INVALID_COMPRESSOR;

  uint8_t hdr[MCM1_HEADER_SIZE];
  make_stream_header(hdr);
  r = write_bytes(cb, inst, hdr, sizeof(hdr));
  if (r < 0) return r;

  const uint64_t chunk_limit = std::min(o.block_size, o.maxout);
  const size_t chunk_cap = static_cast<size_t>(chunk_limit);
  std::unique_ptr<uint8_t[]> raw;
  size_t raw_len = 0;
  std::vector<uint8_t> tmp(kIoQuantum);
  bool eof = false;
  for (;;) {
    while (raw_len < chunk_cap) {
      const size_t want = std::min<size_t>(kIoQuantum, chunk_cap - raw_len);
      const int rr = cb(inst, CLS_PARTIAL_READ, tmp.data(), static_cast<int>(want));
      if (rr < 0) return rr;
      if (rr == 0) { eof = true; break; }
      if (static_cast<size_t>(rr) > want) return CLS_ERROR_GENERAL;
      if (!raw) raw.reset(new uint8_t[chunk_cap]);
      std::memcpy(raw.get() + raw_len, tmp.data(), static_cast<size_t>(rr));
      raw_len += static_cast<size_t>(rr);
    }
    if (raw_len == 0) break;
    r = emit_record(cb, inst, raw.get(), raw_len, o);
    if (r < 0) return r;
    raw_len = 0;
    if (eof) break;
  }

  uint8_t endrec[MCM1_RECORD_SIZE];
  make_record_header(endrec, kRecEnd, 0, 0, 0, 0);
  return write_bytes(cb, inst, endrec, sizeof(endrec));
}

static int do_decompress(CLS_CALLBACK cb, void* inst) {
  char pbuf[CLS_MAX_PARAMSTR_SIZE];
  int r = get_paramstr(cb, inst, pbuf, sizeof(pbuf));
  if (r < 0) return r;
  Options o;
  if (!parse_params(pbuf, o)) return CLS_ERROR_INVALID_COMPRESSOR;

  uint8_t hdr[MCM1_HEADER_SIZE];
  r = read_exact(cb, inst, hdr, sizeof(hdr));
  if (r < 0) return r;
  if (!parse_stream_header(hdr)) return CLS_ERROR_BAD_COMPRESSED_DATA;

  for (;;) {
    uint8_t rh[MCM1_RECORD_SIZE];
    r = read_exact(cb, inst, rh, sizeof(rh));
    if (r < 0) return r;
    uint8_t kind = 0;
    uint32_t raw_len = 0, pay_len = 0, raw_crc = 0, pay_crc = 0;
    if (!parse_record_header(rh, &kind, &raw_len, &pay_len, &raw_crc, &pay_crc)) {
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }

    if (kind == kRecEnd) {
      if (raw_len != 0 || pay_len != 0 || raw_crc != 0 || pay_crc != 0) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      uint8_t extra = 0;
      const int rr = cb(inst, CLS_PARTIAL_READ, &extra, 1);
      if (rr < 0) return rr;
      if (rr > 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
      return CLS_OK;
    } else if (kind == kRecRaw) {
      if (raw_len != pay_len || raw_crc != pay_crc) return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (static_cast<uint64_t>(raw_len) > o.maxout) return CLS_ERROR_BAD_COMPRESSED_DATA;
      std::vector<uint8_t> payload;
      r = read_payload(cb, inst, pay_len, payload);
      if (r < 0) return r;
      if (crc32_buf(payload.empty() ? nullptr : payload.data(), payload.size()) != pay_crc) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      r = write_bytes(cb, inst, payload.empty() ? nullptr : payload.data(), payload.size());
      if (r < 0) return r;
    } else if (kind == kRecMcm) {
      if (raw_len == 0 || static_cast<uint64_t>(raw_len) > o.maxout) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      if (pay_len < 9 || static_cast<uint64_t>(pay_len) >= static_cast<uint64_t>(raw_len)) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      std::vector<uint8_t> payload;
      r = read_payload(cb, inst, pay_len, payload);
      if (r < 0) return r;
      // Payload CRC is verified before invoking any mcm code.
      if (crc32_buf(payload.data(), payload.size()) != pay_crc) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      try {
        decode_one_mcm(cb, inst, payload, raw_len, raw_crc, o.verify);
      } catch (const CbAbort& e) {
        return e.code;
      } catch (const std::bad_alloc&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      } catch (...) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
    } else {
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
  }
}

// ---------------------------------------------------------------------------
// CLS operations
// ---------------------------------------------------------------------------
static int do_init(CLS_CALLBACK cb, void* inst) {
  int r = cb(inst, CLS_ID, const_cast<char*>("mcm"), 3);
  if (r < 0) return r;
  r = cb(inst, CLS_VERSION, const_cast<char*>("0.84-cls1"), 9);
  (void)cb(inst, CLS_DESC, const_cast<char *>("MCM context-mixing compressor"), 0);
  (void)cb(inst, CLS_HELP, const_cast<char *>("Usage: -mmcm[:l=0..11][:filt=auto|0][:b=size][:maxout=size][:verify=0|1]"), 0);
  if (r < 0) return r;
  r = cb(inst, CLS_THREAD_SAFE, nullptr, 1);
  if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED) return r;
  r = cb(inst, CLS_STREAM_MODE, nullptr,
         CLS_MODE_STREAMING | CLS_MODE_BLOCK_SAFE | CLS_MODE_DETERMINISTIC);
  if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED) return r;
  return CLS_OK;
}

static int do_prepare(CLS_CALLBACK cb, void* inst) {
  char pbuf[CLS_MAX_PARAMSTR_SIZE];
  int r = get_paramstr(cb, inst, pbuf, sizeof(pbuf));
  if (r < 0) return r;
  Options o;
  if (!parse_params(pbuf, o)) return CLS_ERROR_INVALID_COMPRESSOR;

  const std::string canon = canonical_params(o);
  r = cb(inst, CLS_SET_PARAMSTR, const_cast<char*>(canon.c_str()),
         static_cast<int>(canon.size() + 1));
  if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED) return r;

  const int block_val = o.block_size > static_cast<uint64_t>(INT_MAX)
                            ? INT_MAX
                            : static_cast<int>(o.block_size);
  r = cb(inst, CLS_BLOCK, nullptr, block_val);
  if (r < 0) return r;
  r = cb(inst, CLS_MEMORY, nullptr, static_cast<int>(estimate_compress_mem(o)));
  if (r < 0) return r;
  r = cb(inst, CLS_DECOMPRESSION_MEMORY, nullptr,
         static_cast<int>(estimate_decompress_mem(o)));
  if (r < 0) return r;
  r = cb(inst, CLS_EXPAND_DATA, nullptr, 1);
  if (r < 0) return r;
  return CLS_OK;
}

} // namespace

extern "C" MCM_EXPORT int __cdecl ClsMain(int operation, CLS_CALLBACK callback, void* instance) {
  if (callback == nullptr) return CLS_ERROR_GENERAL;
  try {
    switch (operation) {
      case CLS_INIT:
        return do_init(callback, instance);
      case CLS_DONE:
      case CLS_FLUSH:
        return CLS_OK;
      case CLS_PROBE:
        return CLS_ERROR_NOT_IMPLEMENTED;
      case CLS_PREPARE_METHOD:
        return do_prepare(callback, instance);
      case CLS_COMPRESS:
        return do_compress(callback, instance);
      case CLS_DECOMPRESS:
        return do_decompress(callback, instance);
      default:
        return CLS_ERROR_NOT_IMPLEMENTED;
    }
  } catch (const CbAbort& e) {
    return e.code;
  } catch (const std::bad_alloc&) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (const McmError&) {
    return operation == CLS_DECOMPRESS ? CLS_ERROR_BAD_COMPRESSED_DATA : CLS_ERROR_GENERAL;
  } catch (...) {
    return operation == CLS_DECOMPRESS ? CLS_ERROR_BAD_COMPRESSED_DATA : CLS_ERROR_GENERAL;
  }
}
