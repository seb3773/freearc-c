// cls-xtool - DEFLATE / ZLIB / GZIP / PNG codec with preflate and Zstd patch fallback.
#include "xtool_codecs.hpp"
#include "preflate_decoder.h"
#include "preflate_reencoder.h"
extern "C" {
#include "libdeflate.h"
}
#include "zlib.h"

#include <cstdlib>

namespace xtool {

namespace {
voidpf z_alloc(voidpf, uInt items, uInt size) { return malloc((size_t)items * (size_t)size); }
void z_free(voidpf, voidpf ptr) { free(ptr); }

bool zlib_raw_compress(const uint8_t* in, size_t len, int level, int memlevel,
                       std::vector<uint8_t>& out) {
  z_stream zs;
  memset(&zs, 0, sizeof(zs));
  zs.zalloc = z_alloc;
  zs.zfree = z_free;
  if (deflateInit2(&zs, level, Z_DEFLATED, -15, memlevel, Z_DEFAULT_STRATEGY) != Z_OK) return false;
  uLong bound = deflateBound(&zs, (uLong)len);
  out.resize((size_t)bound + 64);
  zs.next_in = const_cast<Bytef*>(in);
  zs.avail_in = (uInt)len;
  zs.next_out = out.data();
  zs.avail_out = (uInt)out.size();
  int rc = deflate(&zs, Z_FINISH);
  if (rc != Z_STREAM_END) {
    deflateEnd(&zs);
    out.clear();
    return false;
  }
  out.resize((size_t)zs.total_out);
  deflateEnd(&zs);
  return true;
}

bool libdeflate_raw_compress(const uint8_t* in, size_t len, int level, std::vector<uint8_t>& out) {
  libdeflate_compressor* c = libdeflate_alloc_compressor(level);
  if (!c) return false;
  size_t bound = libdeflate_deflate_compress_bound(c, len);
  out.resize(bound);
  size_t n = libdeflate_deflate_compress(c, in, len, out.data(), bound);
  libdeflate_free_compressor(c);
  if (!n) {
    out.clear();
    return false;
  }
  out.resize(n);
  return true;
}

// PNG layout parsing. Fills IDAT concatenation and skeleton description.
bool png_parse(const uint8_t* in, size_t in_len, std::vector<uint8_t>& idat,
               std::vector<uint32_t>& idat_lens, std::vector<uint8_t>& skeleton, size_t& consumed) {
  static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  if (in_len < 8 + 12 + 13 + 12 || memcmp(in, sig, 8) != 0) return false;
  skeleton.assign(in, in + 8);
  idat.clear();
  idat_lens.clear();
  size_t pos = 8;
  bool seen_ihdr = false, seen_idat = false, seen_iend = false;
  while (pos + 12 <= in_len) {
    uint32_t len = bd32(in + pos);
    if (len > (1u << 30) || (size_t)len + 12 > in_len - pos) return false;
    const uint8_t* type = in + pos + 4;
    const uint8_t* data = in + pos + 8;
    uint32_t stored_crc = bd32(in + pos + 8 + len);
    uint32_t crc = crc32_calc(type, 4 + (size_t)len, 0);
    if (crc != stored_crc) return false;
    if (!seen_ihdr) {
      if (memcmp(type, "IHDR", 4) != 0 || len != 13) return false;
      seen_ihdr = true;
    }
    if (memcmp(type, "IDAT", 4) == 0) {
      if (seen_iend) return false;
      seen_idat = true;
      idat.insert(idat.end(), data, data + len);
      idat_lens.push_back(len);
      // skeleton keeps chunk header + type + stored CRC, without IDAT data
      skeleton.insert(skeleton.end(), in + pos, in + pos + 8);
      skeleton.insert(skeleton.end(), in + pos + 8 + len, in + pos + 12 + len);
    } else {
      skeleton.insert(skeleton.end(), in + pos, in + pos + 12 + (size_t)len);
    }
    pos += 12 + (size_t)len;
    if (memcmp(type, "IEND", 4) == 0) {
      seen_iend = true;
      if (len != 0) return false;
      break;
    }
  }
  if (!seen_ihdr || !seen_idat || !seen_iend) return false;
  consumed = pos;
  return true;
}

// PNG wrap info layout: u32 idat_count, u32 lens[], u8 zhdr[2], u32 skel_len, skel bytes.
bool png_build_info(const uint8_t* in, size_t in_len, std::vector<uint8_t>& info,
                    size_t& idat_off_in_concat_unused, std::vector<uint8_t>* idat_out,
                    size_t& consumed) {
  (void)idat_off_in_concat_unused;
  std::vector<uint8_t> idat, skeleton;
  std::vector<uint32_t> lens;
  if (!png_parse(in, in_len, idat, lens, skeleton, consumed)) return false;
  if (idat.size() < 6) return false;
  if (idat[0] != 0x78) return false;
  if ((((uint32_t)idat[0] << 8) | idat[1]) % 31 != 0) return false;
  if (idat[1] & 0x20) return false;
  info.clear();
  append_le32(info, (uint32_t)lens.size());
  for (uint32_t l : lens) append_le32(info, l);
  info.push_back(idat[0]);
  info.push_back(idat[1]);
  append_le32(info, (uint32_t)skeleton.size());
  info.insert(info.end(), skeleton.begin(), skeleton.end());
  if (idat_out) *idat_out = std::move(idat);
  return true;
}

bool gzip_parse_header(const uint8_t* in, size_t in_len, size_t& hlen) {
  if (in_len < 18) return false;
  if (in[0] != 0x1f || in[1] != 0x8b || in[2] != 8) return false;
  uint8_t flg = in[3];
  if (flg & 0xE0) return false;
  size_t pos = 10;
  if (flg & 0x04) { // FEXTRA
    if (pos + 2 > in_len) return false;
    uint16_t xlen = ld16(in + pos);
    pos += 2;
    if (pos + xlen > in_len) return false;
    pos += xlen;
  }
  if (flg & 0x08) { // FNAME
    while (pos < in_len && in[pos] != 0) pos++;
    if (pos >= in_len) return false;
    pos++;
  }
  if (flg & 0x10) { // FCOMMENT
    while (pos < in_len && in[pos] != 0) pos++;
    if (pos >= in_len) return false;
    pos++;
  }
  if (flg & 0x02) { // FHCRC
    if (pos + 2 > in_len) return false;
    pos += 2;
  }
  if (pos + 8 > in_len) return false;
  hlen = pos;
  return true;
}

bool deflate_decompress_raw_with(libdeflate_decompressor* d, const uint8_t* in, size_t in_len,
                                 std::vector<uint8_t>& out, size_t& consumed) {
  out.clear();
  size_t cap = 65536;
  if (cap > kMaxStreamOut) cap = kMaxStreamOut;
  libdeflate_decompressor* local_d = d ? nullptr : libdeflate_alloc_decompressor();
  libdeflate_decompressor* use_d = d ? d : local_d;
  if (!use_d) return false;
  bool ok = false;
  for (int attempt = 0; attempt < 7; attempt++) {
    out.resize(cap);
    size_t actual_in = 0, actual_out = 0;
    enum libdeflate_result r = libdeflate_deflate_decompress_ex(use_d, in, in_len, out.data(), cap,
                                                                &actual_in, &actual_out);
    if (r == LIBDEFLATE_SUCCESS) {
      out.resize(actual_out);
      consumed = actual_in;
      ok = true;
      break;
    }
    if (r == LIBDEFLATE_INSUFFICIENT_SPACE && cap < kMaxStreamOut) {
      cap = std::min<size_t>(kMaxStreamOut, cap * 4);
      continue;
    }
    break;
  }
  if (local_d) libdeflate_free_decompressor(local_d);
  if (!ok) out.clear();
  return ok;
}

bool zlib_decompress_zlib_stream_with(libdeflate_decompressor* d, const uint8_t* in, size_t in_len,
                                      std::vector<uint8_t>& out, size_t& consumed) {
  out.clear();
  consumed = 0;
  if (in_len < 6) return false;
  if ((in[0] & 0x0f) != 8) return false;
  if ((in[0] >> 4) > 7) return false;
  if (((((uint32_t)in[0] << 8) | in[1]) % 31) != 0) return false;
  if (in[1] & 0x20) return false; // FDICT unsupported
  uint8_t btype = (in[2] >> 1) & 3u;
  if (btype == 3u) return false;
  if (btype == 0u) {
    if (in_len < 11u) return false;
    uint16_t blen = (uint16_t)in[3] | ((uint16_t)in[4] << 8);
    uint16_t bnlen = (uint16_t)in[5] | ((uint16_t)in[6] << 8);
    if ((uint16_t)(blen ^ bnlen) != 0xFFFFu) return false;
  }
  size_t raw_consumed = 0;
  if (!deflate_decompress_raw_with(d, in + 2, in_len - 2, out, raw_consumed)) return false;
  if (raw_consumed + 6 > in_len) {
    out.clear();
    return false;
  }
  uint32_t adler_stored = bd32(in + 2 + raw_consumed);
  if (adler_stored != adler32_calc(out.data(), out.size())) {
    out.clear();
    return false;
  }
  consumed = 2 + raw_consumed + 4;
  return true;
}

bool zlib_decompress_zlib_stream(const uint8_t* in, size_t in_len, std::vector<uint8_t>& out,
                                 size_t& consumed) {
  return zlib_decompress_zlib_stream_with(nullptr, in, in_len, out, consumed);
}

bool deflate_wrap_decode_with(libdeflate_decompressor* d, uint8_t wrap, const uint8_t* in,
                              size_t in_len, std::vector<uint8_t>& out, size_t& consumed) {
  out.clear();
  consumed = 0;
  if (wrap == WRAP_RAW) {
    return deflate_decompress_raw_with(d, in, in_len, out, consumed);
  }
  if (wrap == WRAP_ZLIB) {
    return zlib_decompress_zlib_stream_with(d, in, in_len, out, consumed);
  }
  if (wrap == WRAP_GZIP) {
    size_t hlen = 0;
    if (!gzip_parse_header(in, in_len, hlen)) return false;
    size_t raw_consumed = 0;
    if (!deflate_decompress_raw_with(d, in + hlen, in_len - hlen, out, raw_consumed)) return false;
    if (hlen + raw_consumed + 8 > in_len) {
      out.clear();
      return false;
    }
    uint32_t crc_stored = ld32(in + hlen + raw_consumed);
    uint32_t isize_stored = ld32(in + hlen + raw_consumed + 4);
    if (crc_stored != crc32_calc(out.data(), out.size(), 0) ||
        isize_stored != (uint32_t)out.size()) {
      out.clear();
      return false;
    }
    consumed = hlen + raw_consumed + 8;
    return true;
  }
  if (wrap == WRAP_PNG) {
    std::vector<uint8_t> idat, info;
    size_t png_consumed = 0;
    if (!png_build_info(in, in_len, info, png_consumed, &idat, png_consumed)) return false;
    size_t zconsumed = 0;
    if (!zlib_decompress_zlib_stream_with(d, idat.data(), idat.size(), out, zconsumed) ||
        zconsumed != idat.size()) {
      out.clear();
      return false;
    }
    consumed = png_consumed;
    return true;
  }
  return false;
}

} // namespace

DeflateProbeCtx::DeflateProbeCtx() : decompressor(libdeflate_alloc_decompressor()) {}

DeflateProbeCtx::~DeflateProbeCtx() {
  if (decompressor) libdeflate_free_decompressor(static_cast<libdeflate_decompressor*>(decompressor));
}

bool deflate_decompress_raw(const uint8_t* in, size_t in_len, std::vector<uint8_t>& out,
                            size_t& consumed) {
  return deflate_decompress_raw_with(nullptr, in, in_len, out, consumed);
}

bool deflate_probe_raw_quick(const uint8_t* in, size_t in_len) {
  if (in_len < 4) return false;
  uint8_t low = in[0] & 7;
  if (low != 4 && low != 5) return false; // zlib dynamic Huffman block heuristic (BTYPE=2)
  z_stream zs;
  memset(&zs, 0, sizeof(zs));
  zs.zalloc = z_alloc;
  zs.zfree = z_free;
  if (inflateInit2(&zs, -15) != Z_OK) return false;
  uint8_t tmp[4096];
  zs.next_in = const_cast<Bytef*>(in);
  zs.avail_in = (uInt)std::min<size_t>(in_len, 16);
  zs.next_out = tmp;
  zs.avail_out = (uInt)sizeof(tmp);
  int rc = inflate(&zs, Z_SYNC_FLUSH);
  inflateEnd(&zs);
  return rc == Z_OK || rc == Z_STREAM_END;
}

bool png_quick_check(const uint8_t* in, size_t in_len) {
  static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  return in_len >= 33 && memcmp(in, sig, 8) == 0 && memcmp(in + 12, "IHDR", 4) == 0;
}

bool deflate_wrap_decode_fast(uint8_t wrap, const uint8_t* in, size_t in_len,
                              std::vector<uint8_t>& out, size_t& consumed, DeflateProbeCtx& ctx) {
  return deflate_wrap_decode_with(static_cast<libdeflate_decompressor*>(ctx.decompressor), wrap, in,
                                  in_len, out, consumed);
}

bool deflate_wrap_decode(uint8_t wrap, const uint8_t* in, size_t in_len, std::vector<uint8_t>& out,
                         size_t& consumed) {
  return deflate_wrap_decode_with(nullptr, wrap, in, in_len, out, consumed);
}

bool deflate_compress_method(uint32_t method, const uint8_t* in, size_t len,
                             std::vector<uint8_t>& out) {
  out.clear();
  if (method <= 8) {
    return zlib_raw_compress(in, len, (int)method + 1, 8, out);
  }
  if (method <= 17) {
    return zlib_raw_compress(in, len, (int)method - 8, 9, out);
  }
  if (method <= 29) {
    return libdeflate_raw_compress(in, len, (int)method - 17, out);
  }
  return false;
}

void deflate_methods_schedule(std::vector<uint32_t>& schedule, bool full) {
  // Quick list: zlib 6/8, zlib 9/8, zlib 1/8, zlib 9/9, zlib 6/9 (method ids).
  static const uint32_t quick[] = {5, 8, 0, 17, 14};
  schedule.clear();
  for (uint32_t m : quick) schedule.push_back(m);
  if (!full) return;
  for (uint32_t m = 0; m <= 29; m++) {
    bool seen = false;
    for (uint32_t x : schedule)
      if (x == m) { seen = true; break; }
    if (!seen) schedule.push_back(m);
  }
}

bool deflate_preflate_decode(const uint8_t* raw, size_t len, std::vector<uint8_t>& unpacked,
                             std::vector<uint8_t>& diff) {
  std::vector<unsigned char> in(raw, raw + len), up, df;
  bool ok = preflate_decode(up, df, in, 0);
  if (!ok) return false;
  unpacked.assign(up.begin(), up.end());
  diff.assign(df.begin(), df.end());
  return true;
}

bool deflate_preflate_reencode(const std::vector<uint8_t>& diff, const std::vector<uint8_t>& unpacked,
                               std::vector<uint8_t>& raw) {
  std::vector<unsigned char> df(diff.begin(), diff.end());
  std::vector<unsigned char> up(unpacked.begin(), unpacked.end());
  std::vector<unsigned char> out;
  bool ok = preflate_reencode(out, df, up);
  if (!ok) return false;
  raw.assign(out.begin(), out.end());
  return true;
}

bool deflate_wrap_extract(uint8_t wrap, const uint8_t* in, size_t in_len,
                          const std::vector<uint8_t>& unpacked, std::vector<uint8_t>& wrap_info,
                          size_t& raw_off, size_t& raw_len) {
  wrap_info.clear();
  raw_off = 0;
  raw_len = 0;
  if (wrap == WRAP_RAW) {
    raw_off = 0;
    raw_len = in_len;
    return true;
  }
  if (wrap == WRAP_ZLIB) {
    if (in_len < 6) return false;
    if ((in[0] & 0x0f) != 8 || (in[0] >> 4) > 7) return false;
    if (((((uint32_t)in[0] << 8) | in[1]) % 31) != 0) return false;
    if (in[1] & 0x20) return false;
    if (bd32(in + in_len - 4) != adler32_calc(unpacked.data(), unpacked.size())) return false;
    wrap_info.push_back(in[0]);
    wrap_info.push_back(in[1]);
    raw_off = 2;
    raw_len = in_len - 6;
    return true;
  }
  if (wrap == WRAP_GZIP) {
    size_t hlen = 0;
    if (!gzip_parse_header(in, in_len, hlen)) return false;
    if (ld32(in + in_len - 8) != crc32_calc(unpacked.data(), unpacked.size(), 0)) return false;
    if (ld32(in + in_len - 4) != (uint32_t)unpacked.size()) return false;
    wrap_info.assign(in, in + hlen);
    raw_off = hlen;
    raw_len = in_len - hlen - 8;
    return true;
  }
  if (wrap == WRAP_PNG) {
    std::vector<uint8_t> idat;
    size_t png_consumed = 0;
    if (!png_build_info(in, in_len, wrap_info, png_consumed, &idat, png_consumed)) return false;
    if (png_consumed != in_len) return false;
    if (idat.size() < 6) return false;
    if (bd32(idat.data() + idat.size() - 4) != adler32_calc(unpacked.data(), unpacked.size()))
      return false;
    raw_off = 0; // raw section is IDAT data; caller handles PNG through wrap_info
    raw_len = idat.size() - 6;
    // We need the actual raw bytes; extract them again here is not possible. Wrap info
    // includes IDAT header only; return raw via special handling in caller.
    return true;
  }
  return false;
}

bool deflate_wrap_rebuild(uint8_t wrap, const std::vector<uint8_t>& wrap_info,
                          const std::vector<uint8_t>& raw, const std::vector<uint8_t>& unpacked,
                          std::vector<uint8_t>& out) {
  out.clear();
  if (wrap == WRAP_RAW) {
    out = raw;
    return true;
  }
  if (wrap == WRAP_ZLIB) {
    if (wrap_info.size() != 2) return false;
    out.reserve(wrap_info.size() + raw.size() + 4);
    out.push_back(wrap_info[0]);
    out.push_back(wrap_info[1]);
    out.insert(out.end(), raw.begin(), raw.end());
    uint8_t ad[4];
    st32(ad, adler32_calc(unpacked.data(), unpacked.size())); // big-endian on disk
    uint8_t be[4] = {ad[3], ad[2], ad[1], ad[0]};
    out.insert(out.end(), be, be + 4);
    return true;
  }
  if (wrap == WRAP_GZIP) {
    if (wrap_info.size() < 10) return false;
    out.reserve(wrap_info.size() + raw.size() + 8);
    out.insert(out.end(), wrap_info.begin(), wrap_info.end());
    out.insert(out.end(), raw.begin(), raw.end());
    append_le32(out, crc32_calc(unpacked.data(), unpacked.size(), 0));
    append_le32(out, (uint32_t)unpacked.size());
    return true;
  }
  if (wrap == WRAP_PNG) {
    // Parse info: idat_count, lens[], zhdr[2], skel_len, skeleton
    size_t pos = 0;
    if (wrap_info.size() < 4) return false;
    uint32_t count = ld32(wrap_info.data());
    pos = 4;
    if (count > 1000000 || pos + (size_t)count * 4 + 2 + 4 > wrap_info.size()) return false;
    std::vector<uint32_t> lens(count);
    size_t total_len = 0;
    for (uint32_t i = 0; i < count; i++) {
      lens[i] = ld32(wrap_info.data() + pos);
      pos += 4;
      total_len += lens[i];
    }
    uint8_t zhdr[2] = {wrap_info[pos], wrap_info[pos + 1]};
    pos += 2;
    uint32_t skel_len = ld32(wrap_info.data() + pos);
    pos += 4;
    if (pos + skel_len != wrap_info.size()) return false;
    const uint8_t* skel = wrap_info.data() + pos;
    // Build zlib stream for PNG
    std::vector<uint8_t> zs;
    zs.reserve(2 + raw.size() + 4);
    zs.push_back(zhdr[0]);
    zs.push_back(zhdr[1]);
    zs.insert(zs.end(), raw.begin(), raw.end());
    uint32_t ad = adler32_calc(unpacked.data(), unpacked.size());
    zs.push_back((uint8_t)(ad >> 24));
    zs.push_back((uint8_t)(ad >> 16));
    zs.push_back((uint8_t)(ad >> 8));
    zs.push_back((uint8_t)ad);
    if (zs.size() != total_len) return false;
    // Walk skeleton and rebuild IDAT chunks
    if (skel_len < 8) return false;
    out.reserve(skel_len + total_len + 12);
    out.insert(out.end(), skel, skel + 8); // PNG signature
    size_t sp = 8;
    size_t zpos = 0;
    uint32_t idat_idx = 0;
    while (sp + 12 <= skel_len) {
      uint32_t len = bd32(skel + sp);
      const uint8_t* type = skel + sp + 4;
      bool is_idat = memcmp(type, "IDAT", 4) == 0;
      if (!is_idat && sp + 12 + (size_t)len > skel_len) return false;
      if (is_idat) {
        if (sp + 12 > skel_len) return false;
        if (idat_idx >= count) return false;
        uint32_t idlen = lens[idat_idx++];
        if (idlen != len || zpos + idlen > zs.size()) return false;
        out.insert(out.end(), skel + sp, skel + sp + 8);
        out.insert(out.end(), zs.begin() + zpos, zs.begin() + zpos + idlen);
        zpos += idlen;
        uint32_t crc = crc32_calc(type, 4, 0);
        // recompute CRC over type + data
        std::vector<uint8_t> tmp;
        tmp.insert(tmp.end(), type, type + 4);
        tmp.insert(tmp.end(), zs.begin() + zpos - idlen, zs.begin() + zpos);
        crc = crc32_calc(tmp.data(), tmp.size(), 0);
        uint8_t cb[4];
        cb[0] = (uint8_t)(crc >> 24); cb[1] = (uint8_t)(crc >> 16);
        cb[2] = (uint8_t)(crc >> 8); cb[3] = (uint8_t)crc;
        out.insert(out.end(), cb, cb + 4);
        sp += 12; // skeleton IDAT header is 8 bytes + stored 4-byte CRC
      } else {
        out.insert(out.end(), skel + sp, skel + sp + 12 + (size_t)len);
        sp += 12 + (size_t)len;
      }
    }
    return sp == skel_len && zpos == zs.size() && idat_idx == count;
  }
  return false;
}

bool deflate_analyze(const StageSpec& spec, const uint8_t* in, size_t in_len, size_t& consumed,
                     std::vector<uint8_t>& unpacked, StageRecord& rec, std::vector<uint8_t>& ext,
                     const Options& opt) {
  uint8_t wrap = spec.flags & 3u;
  std::vector<uint8_t> raw_deflate;
  std::vector<uint8_t> wrap_info;
  size_t raw_off = 0, raw_len = 0;
  // Decode full stream; wrap decode returns consumed bytes.
  size_t dec_consumed = 0;
  if (!deflate_wrap_decode(wrap, in, in_len, unpacked, dec_consumed)) return false;
  // For PNG we isolated its IDAT data separately. Reconstruct raw deflate section.
  if (wrap == WRAP_PNG) {
    std::vector<uint8_t> idat;
    size_t png_consumed = 0;
    if (!png_build_info(in, in_len, wrap_info, png_consumed, &idat, png_consumed)) return false;
    if (png_consumed != dec_consumed) return false;
    if (idat.size() < 6) return false;
    // zlib raw section
    // Verify zlib stream matches unpacked
    std::vector<uint8_t> zup;
    size_t zc = 0;
    if (!zlib_decompress_zlib_stream(idat.data(), idat.size(), zup, zc) ||
        zc != idat.size() || zup != unpacked)
      return false;
    std::vector<uint8_t> raw(idat.begin() + 2, idat.end() - 4);
    raw_deflate = std::move(raw);
  } else {
    if (!deflate_wrap_extract(wrap, in, in_len, unpacked, wrap_info, raw_off, raw_len))
      return false;
    if (raw_off + raw_len > in_len) return false;
    raw_deflate.assign(in + raw_off, in + raw_off + raw_len);
    // Re-verify raw section consumed exactly raw_len within wrapper (sanity)
    if (wrap == WRAP_RAW && dec_consumed != in_len) return false;
    if (wrap != WRAP_RAW && dec_consumed != in_len) return false;
  }
  consumed = dec_consumed;

  rec = StageRecord();
  rec.codec = CID_DEFLATE;
  rec.flags = wrap;
  ext.clear();
  uint8_t wrap_len_buf[4];
  st32(wrap_len_buf, (uint32_t)wrap_info.size());
  ext.insert(ext.end(), wrap_len_buf, wrap_len_buf + 4);
  ext.insert(ext.end(), wrap_info.begin(), wrap_info.end());

  // 1) exact recompression with scheduled methods
  std::vector<uint32_t> quick;
  deflate_methods_schedule(quick, false);
  std::vector<uint8_t> re;
  bool exact = false;
  for (uint32_t m : quick) {
    if (deflate_compress_method(m, unpacked.data(), unpacked.size(), re) &&
        re.size() == raw_deflate.size() && memcmp(re.data(), raw_deflate.data(), re.size()) == 0) {
      rec.method = METH_DIRECT;
      rec.param1 = m;
      exact = true;
      break;
    }
  }
  if (!exact && opt.en_preflate && raw_deflate.size() >= 64 && raw_deflate.size() <= (16u << 20)) {
    std::vector<uint8_t> pup, diff;
    if (deflate_preflate_decode(raw_deflate.data(), raw_deflate.size(), pup, diff) && pup == unpacked) {
      std::vector<uint8_t> back;
      if (deflate_preflate_reencode(diff, unpacked, back) && back == raw_deflate &&
          diff.size() + 8 <= raw_deflate.size()) {
        rec.method = METH_PREFLATE;
        rec.param1 = 0;
        uint8_t dl[4];
        st32(dl, (uint32_t)diff.size());
        ext.insert(ext.end(), dl, dl + 4);
        ext.insert(ext.end(), diff.begin(), diff.end());
        exact = true;
      }
    }
  }
  if (!exact) {
    std::vector<uint32_t> full;
    deflate_methods_schedule(full, true);
    for (uint32_t m : full) {
      if (deflate_compress_method(m, unpacked.data(), unpacked.size(), re) &&
          re.size() == raw_deflate.size() && memcmp(re.data(), raw_deflate.data(), re.size()) == 0) {
        rec.method = METH_DIRECT;
        rec.param1 = m;
        exact = true;
        break;
      }
    }
  }
  if (!exact) {
    if (opt.diff_tolerance <= 0.0 || raw_deflate.empty()) return false;
    // Build patches against several likely recompression methods and keep the smallest.
    std::vector<uint8_t> best_patch;
    uint32_t best_method = 0;
    std::vector<uint32_t> bases = {5, 8, 17, 0, 14, 23, 29};
    bool have = false;
    for (uint32_t m : bases) {
      if (!deflate_compress_method(m, unpacked.data(), unpacked.size(), re)) continue;
      std::vector<uint8_t> patch;
      if (!make_zstd_patch(raw_deflate.data(), raw_deflate.size(), re.data(), re.size(),
                           opt.patch_level, patch))
        continue;
      if (!have || patch.size() < best_patch.size()) {
        have = true;
        best_patch = std::move(patch);
        best_method = m;
      }
    }
    if (!have) return false;
    if ((double)best_patch.size() > opt.diff_tolerance * (double)raw_deflate.size()) return false;
    rec.method = METH_PATCH;
    rec.param1 = best_method;
    uint8_t ol[4];
    st32(ol, (uint32_t)raw_deflate.size());
    ext.insert(ext.end(), ol, ol + 4);
    ext.insert(ext.end(), best_patch.begin(), best_patch.end());
  }
  return true;
}

bool deflate_reconstruct(const StageRecord& rec, const std::vector<uint8_t>& ext,
                         const std::vector<uint8_t>& cur, std::vector<uint8_t>& out,
                         const Options& opt) {
  (void)opt;
  uint8_t wrap = rec.flags & 3u;
  if (ext.size() < 4) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  uint32_t wrap_len = ld32(ext.data());
  if ((size_t)wrap_len + 4 > ext.size()) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  std::vector<uint8_t> wrap_info(ext.begin() + 4, ext.begin() + 4 + wrap_len);
  const uint8_t* recon = ext.data() + 4 + wrap_len;
  size_t recon_len = ext.size() - 4 - wrap_len;
  std::vector<uint8_t> raw;
  if (rec.method == METH_DIRECT) {
    if (!deflate_compress_method(rec.param1, cur.data(), cur.size(), raw) || raw.empty())
      fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  } else if (rec.method == METH_PREFLATE) {
    if (recon_len < 4) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    uint32_t dlen = ld32(recon);
    if ((size_t)dlen + 4 != recon_len) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    std::vector<uint8_t> diff(recon + 4, recon + 4 + dlen);
    if (!deflate_preflate_reencode(diff, cur, raw) || raw.empty())
      fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  } else if (rec.method == METH_PATCH) {
    if (recon_len < 4) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    uint32_t orig_len = ld32(recon);
    std::vector<uint8_t> base;
    if (!deflate_compress_method(rec.param1, cur.data(), cur.size(), base) || base.empty())
      fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    if (!apply_zstd_patch(recon + 4, recon_len - 4, base.data(), base.size(), orig_len, raw))
      fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  } else {
    fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  }
  if (!deflate_wrap_rebuild(wrap, wrap_info, raw, cur, out)) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  return true;
}

} // namespace xtool
