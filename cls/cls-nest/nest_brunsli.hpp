// nest_brunsli.hpp - JPEG boundary scanner + Brunsli encode/decode helpers.
#ifndef NEST_BRUNSLI_HPP
#define NEST_BRUNSLI_HPP

#include <brunsli/brunsli_decode.h>
#include <brunsli/brunsli_encode.h>
#include <brunsli/jpeg_data.h>
#include <brunsli/jpeg_data_reader.h>
#include <brunsli/jpeg_data_writer.h>

#include "nest_common.hpp"

namespace nest {

enum JpegScanStatus { kJpegFound = 0, kJpegInvalid = 1, kJpegIncomplete = 2 };

// Scans a JPEG marker stream from SOI (FF D8 FF ...) to EOI (FF D9).
// APPn/EXIF/ICC segments are skipped by declared length.
static inline JpegScanStatus scan_jpeg_bounds(const uint8_t* p, size_t avail,
                                              size_t* out_len) {
  if (avail < 4 || p[0] != 0xFFu || p[1] != 0xD8u || p[2] != 0xFFu)
    return kJpegInvalid;
  size_t i = 2;
  for (;;) {
    while (i < avail && p[i] == 0xFFu) {
      if (i + 1 >= avail) return kJpegIncomplete;
      if (p[i + 1] != 0xFFu) break;
      i++;
    }
    if (i >= avail) return kJpegIncomplete;
    if (p[i] != 0xFFu) return kJpegInvalid;
    if (i + 1 >= avail) return kJpegIncomplete;

    uint8_t marker = p[i + 1];
    i += 2;
    if (marker == 0x00u) return kJpegInvalid;
    if (marker == 0xD9u) {
      *out_len = i;
      return kJpegFound;
    }
    if (marker == 0xD8u || marker == 0x01u ||
        (marker >= 0xD0u && marker <= 0xD7u)) {
      continue;
    }
    if (i + 2 > avail) return kJpegIncomplete;
    uint16_t seg_len = (uint16_t)(((uint16_t)p[i] << 8) | (uint16_t)p[i + 1]);
    if (seg_len < 2u) return kJpegInvalid;
    if ((size_t)seg_len > avail - i) return kJpegIncomplete;
    i += (size_t)seg_len;

    if (marker == 0xDAu) {
      for (;;) {
        if (i >= avail) return kJpegIncomplete;
        const void* hit = memchr(p + i, 0xFF, avail - i);
        if (!hit) return kJpegIncomplete;
        i = (size_t)((const uint8_t*)hit - p);
        if (i + 1 >= avail) return kJpegIncomplete;
        uint8_t next_b = p[i + 1];
        if (next_b == 0x00u) {
          i += 2;
          continue;
        }
        if (next_b == 0xFFu) {
          i += 1;
          continue;
        }
        if (next_b >= 0xD0u && next_b <= 0xD7u) {
          i += 2;
          continue;
        }
        break;
      }
    }
  }
}

static inline int vec_jpeg_sink(void* data, const uint8_t* buf, size_t count) {
  Bytes* out = static_cast<Bytes*>(data);
  if (count == 0) return 0;
  try {
    out->insert(out->end(), buf, buf + count);
  } catch (...) {
    return -1;
  }
  return (count > (size_t)INT_MAX) ? -1 : (int)count;
}

static inline bool brunsli_decode_vec(const uint8_t* data, size_t len,
                                      bool use_brotli, Bytes& out) {
  out.clear();
  brunsli::JPEGData jpg;
  if (brunsli::BrunsliDecodeJpeg(data, len, &jpg, use_brotli) !=
      brunsli::BRUNSLI_OK)
    return false;
  brunsli::JPEGOutput writer(vec_jpeg_sink, &out);
  if (!brunsli::WriteJpeg(jpg, writer)) {
    out.clear();
    return false;
  }
  return true;
}

static inline bool brunsli_encode_vec(const uint8_t* jpg_bytes, size_t jpg_len,
                                      bool use_brotli, Bytes& brn_out) {
  brn_out.clear();
  brunsli::JPEGData jpg;
  if (!brunsli::ReadJpeg(jpg_bytes, jpg_len, brunsli::JPEG_READ_ALL, &jpg))
    return false;
  size_t max_out = brunsli::GetMaximumBrunsliEncodedSize(jpg);
  if (max_out == 0 || max_out > (size_t)256u * 1024u * 1024u) return false;
  brn_out.resize(max_out);
  size_t out_len = max_out;
  if (!brunsli::BrunsliEncodeJpeg(jpg, brn_out.data(), &out_len, use_brotli))
    return false;
  if (out_len == 0 || out_len >= jpg_len) {
    brn_out.clear();
    return false;
  }
  brn_out.resize(out_len);
  return true;
}

}  // namespace nest

#endif  // NEST_BRUNSLI_HPP
