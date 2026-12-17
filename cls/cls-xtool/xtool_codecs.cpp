// cls-xtool - codec stages: LZ4/LZ4HC/LZ4F, Zstd, LZO1x, GDeflate, Oodle,
// crypto (xor/aes/rc4), BSA wrapper, Unravel, plus patch helpers and chain parsing.
#include "xtool_codecs.hpp"
#include "xtool_oodle.hpp"

extern "C" {
#include "libdeflate.h"
#include "lz4.h"
#include "lz4hc.h"
#include "lz4frame.h"
#include "zstd.h"
#include "minilzo.h"
}

#include <cstdio>
#include <cstdlib>

namespace xtool {

// ============================================================================
// Zstd helpers + XOR/zstd patches
// ============================================================================
bool zstd_compress_simple(const uint8_t* in, size_t len, int level, std::vector<uint8_t>& out) {
  size_t bound = ZSTD_compressBound(len);
  out.resize(bound);
  size_t r = ZSTD_compress(out.data(), bound, in, len, level);
  if (ZSTD_isError(r)) {
    out.clear();
    return false;
  }
  out.resize(r);
  return true;
}

bool zstd_decompress_stream(const uint8_t* in, size_t in_len, const uint8_t* dict, size_t dict_len,
                            std::vector<uint8_t>& out, size_t& consumed) {
  out.clear();
  size_t frame_size = ZSTD_findFrameCompressedSize(in, in_len);
  if (ZSTD_isError(frame_size) || frame_size == 0) return false;
  unsigned long long content = ZSTD_getFrameContentSize(in, frame_size);
  if (content == ZSTD_CONTENTSIZE_ERROR) return false;
  if (content != ZSTD_CONTENTSIZE_UNKNOWN) {
    if (content > kMaxStreamOut) return false;
    out.resize((size_t)content);
    size_t r;
    if (dict && dict_len) {
      ZSTD_DCtx* dctx = ZSTD_createDCtx();
      if (!dctx) return false;
      r = ZSTD_decompress_usingDict(dctx, out.data(), out.size(), in, frame_size, dict, dict_len);
      ZSTD_freeDCtx(dctx);
    } else {
      r = ZSTD_decompress(out.data(), out.size(), in, frame_size);
    }
    if (ZSTD_isError(r) || r != (size_t)content) {
      out.clear();
      return false;
    }
    consumed = frame_size;
    return true;
  }
  // Unknown content size -> streaming decode.
  ZSTD_DStream* ds = ZSTD_createDStream();
  if (!ds) return false;
  if (dict && dict_len) ZSTD_DCtx_loadDictionary(ds, dict, dict_len);
  ZSTD_inBuffer inp = {in, frame_size, 0};
  std::vector<uint8_t> tmp(256 * 1024);
  size_t ret = 1;
  while (inp.pos < inp.size || ret != 0) {
    ZSTD_outBuffer outp = {tmp.data(), tmp.size(), 0};
    size_t before = inp.pos;
    ret = ZSTD_decompressStream(ds, &outp, &inp);
    if (ZSTD_isError(ret)) {
      ZSTD_freeDStream(ds);
      out.clear();
      return false;
    }
    if (out.size() + outp.pos > kMaxStreamOut) {
      ZSTD_freeDStream(ds);
      out.clear();
      return false;
    }
    out.insert(out.end(), tmp.begin(), tmp.begin() + outp.pos);
    if (ret == 0) break;
    if (inp.pos == before && outp.pos == 0) break;
  }
  ZSTD_freeDStream(ds);
  if (ret != 0) {
    out.clear();
    return false;
  }
  consumed = frame_size;
  return true;
}

bool zstd_decompress_simple(const uint8_t* in, size_t in_len, std::vector<uint8_t>& out,
                            size_t max_out) {
  size_t consumed = 0;
  if (!zstd_decompress_stream(in, in_len, nullptr, 0, out, consumed)) return false;
  if (out.size() > max_out) {
    out.clear();
    return false;
  }
  return true;
}

bool zstd_compress_ex(const uint8_t* in, size_t len, int level, bool checksum, bool content_size,
                      const uint8_t* dict, size_t dict_len, std::vector<uint8_t>& out) {
  out.clear();
  ZSTD_CCtx* cctx = ZSTD_createCCtx();
  if (!cctx) return false;
  ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, level);
  ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, checksum ? 1 : 0);
  ZSTD_CCtx_setParameter(cctx, ZSTD_c_contentSizeFlag, content_size ? 1 : 0);
  if (dict && dict_len) {
    if (ZSTD_isError(ZSTD_CCtx_loadDictionary(cctx, dict, dict_len))) {
      ZSTD_freeCCtx(cctx);
      return false;
    }
  }
  size_t bound = ZSTD_compressBound(len) + 512;
  out.resize(bound);
  size_t r = ZSTD_compress2(cctx, out.data(), out.size(), in, len);
  ZSTD_freeCCtx(cctx);
  if (ZSTD_isError(r)) {
    out.clear();
    return false;
  }
  out.resize(r);
  return true;
}

bool make_zstd_patch(const uint8_t* orig, size_t orig_len, const uint8_t* recomp,
                     size_t recomp_len, int level, std::vector<uint8_t>& patch) {
  size_t n = std::max(orig_len, recomp_len);
  if (n == 0 || n > kMaxStreamOut) return false;
  std::vector<uint8_t> diff(n, 0);
  for (size_t i = 0; i < n; i++) {
    uint8_t a = i < orig_len ? orig[i] : 0;
    uint8_t b = i < recomp_len ? recomp[i] : 0;
    diff[i] = (uint8_t)(a ^ b);
  }
  return zstd_compress_simple(diff.data(), diff.size(), level, patch);
}

bool apply_zstd_patch(const uint8_t* patch, size_t patch_len, const uint8_t* recomp,
                      size_t recomp_len, size_t orig_len, std::vector<uint8_t>& out) {
  std::vector<uint8_t> diff;
  if (!zstd_decompress_simple(patch, patch_len, diff)) return false;
  size_t n = std::max(orig_len, recomp_len);
  if (diff.size() != n) return false;
  out.resize(orig_len);
  for (size_t i = 0; i < orig_len; i++) {
    uint8_t b = i < recomp_len ? recomp[i] : 0;
    out[i] = (uint8_t)(diff[i] ^ b);
  }
  return true;
}

// ============================================================================
// LZ4F frame helpers
// ============================================================================
namespace {
struct Lz4fHeader {
  uint8_t blockSizeId = 0;
  bool blockIndependent = false;
  bool contentChecksum = false;
  bool contentSizeFlag = false;
  bool blockChecksum = false;
  bool dictIdFlag = false;
  uint64_t contentSize = 0;
};

bool lz4f_parse_header(const uint8_t* in, size_t in_len, Lz4fHeader& h) {
  if (in_len < 7) return false;
  if (ld32(in) != 0x184D2204u) return false;
  uint8_t flg = in[4];
  uint8_t bd = in[5];
  if (((flg >> 6) & 3) != 1) return false;
  if (flg & 0x02) return false; // reserved
  if (bd & 0x8F) return false;
  h.blockIndependent = (flg & 0x20) != 0;
  h.blockChecksum = (flg & 0x10) != 0;
  h.contentSizeFlag = (flg & 0x08) != 0;
  h.contentChecksum = (flg & 0x04) != 0;
  h.dictIdFlag = (flg & 0x01) != 0;
  h.blockSizeId = (uint8_t)((bd >> 4) & 7);
  if (h.blockSizeId < 4 || h.blockSizeId > 7) return false;
  size_t pos = 6;
  if (h.dictIdFlag) {
    if (pos + 4 > in_len) return false;
    return false; // dictionary IDs are not supported
  }
  if (h.contentSizeFlag) {
    if (pos + 8 > in_len) return false;
    h.contentSize = ld64(in + pos);
    pos += 8;
  }
  if (pos + 1 > in_len) return false;
  return true;
}

bool lz4f_decode_stream(const uint8_t* in, size_t in_len, std::vector<uint8_t>& out,
                        size_t& consumed) {
  out.clear();
  consumed = 0;
  LZ4F_dctx* d = nullptr;
  if (LZ4F_isError(LZ4F_createDecompressionContext(&d, LZ4F_VERSION))) return false;
  size_t in_pos = 0;
  uint8_t tmp[65536];
  bool done = false;
  while (in_pos < in_len) {
    size_t srcSize = in_len - in_pos;
    size_t dstSize = sizeof(tmp);
    size_t ret = LZ4F_decompress(d, tmp, &dstSize, in + in_pos, &srcSize, nullptr);
    if (LZ4F_isError(ret)) {
      LZ4F_freeDecompressionContext(d);
      out.clear();
      return false;
    }
    in_pos += srcSize;
    if (out.size() + dstSize > kMaxStreamOut) {
      LZ4F_freeDecompressionContext(d);
      out.clear();
      return false;
    }
    out.insert(out.end(), tmp, tmp + dstSize);
    if (ret == 0) {
      done = true;
      break;
    }
    if (srcSize == 0 && dstSize == 0) break;
  }
  LZ4F_freeDecompressionContext(d);
  if (!done) {
    out.clear();
    return false;
  }
  consumed = in_pos;
  return true;
}

uint32_t lz4f_pack_prefs(const Lz4fHeader& h) {
  return (uint32_t)(h.blockSizeId & 7) | (h.blockIndependent ? 8u : 0u) |
         (h.contentChecksum ? 16u : 0u) | (h.contentSizeFlag ? 32u : 0u) |
         (h.blockChecksum ? 64u : 0u);
}
void lz4f_unpack_prefs(uint32_t p, Lz4fHeader& h) {
  h.blockSizeId = (uint8_t)(p & 7);
  h.blockIndependent = (p & 8) != 0;
  h.contentChecksum = (p & 16) != 0;
  h.contentSizeFlag = (p & 32) != 0;
  h.blockChecksum = (p & 64) != 0;
  h.dictIdFlag = false;
}

bool lz4f_compress_frame_ex(const uint8_t* in, size_t len, int level, const Lz4fHeader& h,
                            std::vector<uint8_t>& out) {
  out.clear();
  LZ4F_preferences_t prefs;
  memset(&prefs, 0, sizeof(prefs));
  prefs.frameInfo.blockSizeID = (LZ4F_blockSizeID_t)h.blockSizeId;
  prefs.frameInfo.blockMode = h.blockIndependent ? LZ4F_blockIndependent : LZ4F_blockLinked;
  prefs.frameInfo.contentChecksumFlag =
      h.contentChecksum ? LZ4F_contentChecksumEnabled : LZ4F_noContentChecksum;
  prefs.frameInfo.blockChecksumFlag =
      h.blockChecksum ? LZ4F_blockChecksumEnabled : LZ4F_noBlockChecksum;
  prefs.frameInfo.contentSize = h.contentSizeFlag ? (unsigned long long)len : 0ULL;
  prefs.compressionLevel = level;
  size_t bound = LZ4F_compressFrameBound(len, &prefs);
  out.resize(bound);
  size_t n = LZ4F_compressFrame(out.data(), bound, in, len, &prefs);
  if (LZ4F_isError(n)) {
    out.clear();
    return false;
  }
  out.resize(n);
  return true;
}

bool lz4_compress_block_level(const uint8_t* in, size_t len, int level, std::vector<uint8_t>& out) {
  out.clear();
  if (len > 0x7FFFFFFF) return false;
  int bound = LZ4_compressBound((int)len);
  if (bound <= 0) return false;
  out.resize((size_t)bound);
  int r;
  if (level <= 0) r = LZ4_compress_default((const char*)in, (char*)out.data(), (int)len, bound);
  else r = LZ4_compress_HC((const char*)in, (char*)out.data(), (int)len, bound, level);
  if (r <= 0) {
    out.clear();
    return false;
  }
  out.resize((size_t)r);
  return true;
}

bool lz4_decompress_block(const uint8_t* in, size_t in_len, size_t out_size, std::vector<uint8_t>& out) {
  out.clear();
  if (in_len > 0x7FFFFFFF || out_size > 0x7FFFFFFF || out_size == 0 || out_size > kMaxStreamOut)
    return false;
  out.resize(out_size);
  int r = LZ4_decompress_safe((const char*)in, (char*)out.data(), (int)in_len, (int)out_size);
  if (r < 0 || (size_t)r != out_size) {
    out.clear();
    return false;
  }
  return true;
}

// ------------------------- Unravel helpers -------------------------
bool unravel_encode(const uint8_t* in, size_t in_len, std::vector<uint8_t>& out) {
  out.clear();
  if (in_len == 0) return true;
  LZ4_streamHC_t* ctx = LZ4_createStreamHC();
  if (!ctx) return false;
  if (!LZ4_initStreamHC(ctx, sizeof(LZ4_streamHC_t))) {
    LZ4_freeStreamHC(ctx);
    return false;
  }
  LZ4_resetStreamHC_fast(ctx, 9);
  size_t pos = 0;
  int max_block = LZ4_compressBound(65536);
  if (max_block <= 0) {
    LZ4_freeStreamHC(ctx);
    return false;
  }
  std::vector<uint8_t> tmp((size_t)max_block);
  while (pos < in_len) {
    int x = (int)std::min<size_t>(in_len - pos, 65536);
    int res = LZ4_compress_HC_continue(ctx, (const char*)in + pos, (char*)tmp.data(), x, max_block);
    if (res <= 0) {
      LZ4_freeStreamHC(ctx);
      out.clear();
      return false;
    }
    uint8_t lb[4];
    st32(lb, (uint32_t)res);
    out.insert(out.end(), lb, lb + 4);
    out.insert(out.end(), tmp.begin(), tmp.begin() + res);
    pos += (size_t)x;
  }
  LZ4_freeStreamHC(ctx);
  return true;
}

bool unravel_decode(const uint8_t* in, size_t in_len, size_t out_size, std::vector<uint8_t>& out) {
  out.clear();
  if (out_size == 0 || out_size > kMaxStreamOut) return false;
  out.resize(out_size);
  LZ4_streamDecode_t* ctx = LZ4_createStreamDecode();
  if (!ctx) return false;
  size_t pos = 0, op = 0;
  bool ok = true;
  while (pos < in_len && op < out_size) {
    if (pos + 4 > in_len) {
      ok = false;
      break;
    }
    uint32_t csz = ld32(in + pos);
    if (csz == 0 || pos + 4 + (size_t)csz > in_len) {
      ok = false;
      break;
    }
    int cap = (int)std::min<size_t>(out_size - op, 65536);
    int res = LZ4_decompress_safe_continue(ctx, (const char*)in + pos + 4, (char*)out.data() + op,
                                           (int)csz, cap);
    if (res <= 0) {
      ok = false;
      break;
    }
    pos += 4 + (size_t)csz;
    op += (size_t)res;
  }
  LZ4_freeStreamDecode(ctx);
  if (!ok || op != out_size || pos != in_len) {
    out.clear();
    return false;
  }
  return true;
}

} // namespace

bool unravel_probe_at(const uint8_t* in, size_t in_len, size_t& csize, size_t& dsize) {
  if (in_len < 5) return false;
  LZ4_streamDecode_t* ctx = LZ4_createStreamDecode();
  if (!ctx) return false;
  std::vector<uint8_t> out;
  size_t pos = 0, op = 0;
  int blocks = 0;
  while (pos + 4 <= in_len && op < kMaxStreamOut) {
    uint32_t bsz = ld32(in + pos);
    if (bsz == 0 || bsz > 65800 || (size_t)bsz > in_len - pos - 4) break;
    size_t cap = std::min<size_t>(65536, kMaxStreamOut - op);
    if (cap == 0) break;
    if (out.size() < op + cap) out.resize(op + cap);
    int res = LZ4_decompress_safe_continue(ctx, (const char*)in + pos + 4,
                                           (char*)out.data() + op, (int)bsz, (int)cap);
    if (res <= 0) break;
    pos += 4 + (size_t)bsz;
    op += (size_t)res;
    blocks++;
    if ((size_t)res < cap) break;
  }
  LZ4_freeStreamDecode(ctx);
  if (blocks == 0 || pos < 12 || op <= pos + 16 || op > kMaxStreamOut) return false;
  csize = pos;
  dsize = op;
  return true;
}

// ============================================================================
// LZO1x helpers (minilzo)
// ============================================================================
namespace {
size_t lzo_find_marker(const uint8_t* in, size_t from, size_t in_len) {
  if (from + 3 > in_len) return (size_t)-1;
  for (size_t i = from; i + 2 < in_len; i++) {
    if (in[i] == 0x11 && in[i + 1] == 0x00 && in[i + 2] == 0x00) return i;
  }
  return (size_t)-1;
}
} // namespace

// Port of PrecompLZO.GetLZO1XSI: incremental end-marker search.
bool lzo_probe_stream(const uint8_t* in, size_t in_len, std::vector<uint8_t>& scratch,
                      size_t& dsize, size_t& csize) {
  if (in_len < 260) return false;
  if (ld16(in) == 0) return false;
  csize = 256;
  for (int iter = 0; iter < 4096; iter++) {
    lzo_uint olen = (lzo_uint)scratch.size();
    int r = lzo1x_decompress_safe((const lzo_bytep)in, (lzo_uint)csize, (lzo_bytep)scratch.data(),
                                  &olen, nullptr);
    if (r == LZO_E_OK) {
      if (csize > 256 && olen > 0) {
        dsize = (size_t)olen;
        return true;
      }
      return false;
    }
    if (r == LZO_E_INPUT_OVERRUN || r == LZO_E_EOF_NOT_FOUND) {
      size_t p = lzo_find_marker(in, csize, in_len);
      if (p == (size_t)-1) return false;
      csize = p + 3;
      if (csize > in_len) return false;
      continue;
    }
    return false;
  }
  return false;
}

bool lzo_probe_at(const uint8_t* in, size_t csize, std::vector<uint8_t>& scratch, size_t& dsize) {
  if (csize <= 256 || csize > 0x7FFFFFFF) return false;
  lzo_uint olen = (lzo_uint)scratch.size();
  int r = lzo1x_decompress_safe((const lzo_bytep)in, (lzo_uint)csize, (lzo_bytep)scratch.data(),
                                &olen, nullptr);
  if (r != LZO_E_OK || olen == 0) return false;
  dsize = (size_t)olen;
  return true;
}

namespace {
bool lzo_compress_block(const uint8_t* in, size_t len, std::vector<uint8_t>& out) {
  out.clear();
  if (len == 0 || len > 0x7FFFFFFF) return false;
  std::vector<uint8_t> wrk(LZO1X_1_MEM_COMPRESS);
  out.resize(len + len / 16 + 64 + 3);
  lzo_uint olen = (lzo_uint)out.size();
  int r = lzo1x_1_compress((const lzo_bytep)in, (lzo_uint)len, (lzo_bytep)out.data(), &olen,
                           wrk.data());
  if (r != LZO_E_OK || olen == 0) {
    out.clear();
    return false;
  }
  out.resize((size_t)olen);
  return true;
}
} // namespace

// ============================================================================
// GDeflate TileStream wrapper (libdeflate GDeflate fork)
// ============================================================================
bool gdeflate_stream_encode(const uint8_t* in, size_t in_len, int level, std::vector<uint8_t>& out) {
  out.clear();
  if (in_len == 0 || in_len > (uint64_t)65535u * 65536ull) return false;
  if (level < 1) level = 1;
  if (level > 12) level = 12;
  size_t numTiles = (in_len + 65535) / 65536;
  if (numTiles == 0 || numTiles > 65535) return false;
  uint32_t lastRaw = (uint32_t)(in_len - (numTiles - 1) * 65536); // 1..65536
  uint32_t headerLast = (lastRaw == 65536) ? 0u : lastRaw;
  uint32_t bitfield = (1u & 3u) | ((headerLast & 0x3FFFFu) << 2);
  uint8_t hdr[8];
  hdr[0] = 4;
  hdr[1] = 0xFB;
  st16(hdr + 2, (uint16_t)numTiles);
  st32(hdr + 4, bitfield);

  libdeflate_gdeflate_compressor* comp = libdeflate_alloc_gdeflate_compressor(level);
  if (!comp) return false;
  size_t pageCount = 0;
  size_t scratchSize = libdeflate_gdeflate_compress_bound(nullptr, 65536, &pageCount);
  if (scratchSize == 0) {
    libdeflate_free_gdeflate_compressor(comp);
    return false;
  }
  std::vector<uint8_t> tileBuf(scratchSize);
  std::vector<std::vector<uint8_t>> tiles;
  tiles.reserve(numTiles);
  bool ok = true;
  for (size_t i = 0; i < numTiles; i++) {
    size_t pos = i * 65536;
    size_t len = std::min<size_t>(65536, in_len - pos);
    libdeflate_gdeflate_out_page page;
    page.data = tileBuf.data();
    page.nbytes = tileBuf.size();
    size_t n = libdeflate_gdeflate_compress(comp, in + pos, len, &page, 1);
    if (n == 0 || n > tileBuf.size()) {
      ok = false;
      break;
    }
    tiles.emplace_back(tileBuf.begin(), tileBuf.begin() + n);
  }
  libdeflate_free_gdeflate_compressor(comp);
  if (!ok) return false;

  std::vector<uint32_t> table(numTiles, 0);
  uint64_t off = 0;
  for (size_t i = 0; i < numTiles; i++) {
    if (i == 0) table[0] = (uint32_t)tiles.back().size();
    else table[i] = (uint32_t)off;
    off += tiles[i].size();
  }
  out.insert(out.end(), hdr, hdr + 8);
  for (size_t i = 0; i < numTiles; i++) append_le32(out, table[i]);
  for (size_t i = 0; i < numTiles; i++) out.insert(out.end(), tiles[i].begin(), tiles[i].end());
  return true;
}

bool gdeflate_stream_decode(const uint8_t* in, size_t in_len, size_t& consumed,
                            std::vector<uint8_t>& out) {
  out.clear();
  consumed = 0;
  if (in_len < 8) return false;
  if (in[0] != 4 || in[1] != 0xFB) return false;
  uint16_t numTiles = ld16(in + 2);
  if (numTiles == 0) return false;
  uint32_t bf = ld32(in + 4);
  if ((bf & 3u) != 1) return false;
  uint32_t lastTileSize = (bf >> 2) & 0x3FFFFu;
  if (lastTileSize > 65536 || (bf >> 20) != 0) return false;
  size_t tableBytes = (size_t)numTiles * 4;
  if (8 + tableBytes > in_len) return false;
  uint64_t uncompSize = (uint64_t)numTiles * 65536ull -
                        (lastTileSize == 0 ? 0 : 65536ull - lastTileSize);
  if (uncompSize == 0 || uncompSize > kMaxStreamOut) return false;
  const uint8_t* table = in + 8;
  const uint8_t* dataStart = in + 8 + tableBytes;
  size_t dataAvail = in_len - 8 - tableBytes;
  uint64_t lastSz = ld32(table);
  uint64_t end = 0;
  if (numTiles == 1) {
    end = lastSz;
  } else {
    uint64_t prev = 0;
    for (uint32_t i = 1; i < numTiles; i++) {
      uint64_t off = ld32(table + i * 4);
      if (off == 0 || off > dataAvail || (i > 1 && off <= prev)) return false;
      prev = off;
    }
    end = prev + lastSz;
    if (lastSz == 0) return false;
  }
  if (end == 0 || end > dataAvail) return false;
  if (numTiles == 1 && lastSz == 0) return false;

  libdeflate_gdeflate_decompressor* d = libdeflate_alloc_gdeflate_decompressor();
  if (!d) return false;
  std::vector<uint8_t> buf((size_t)numTiles * 65536);
  bool ok = true;
  for (uint32_t i = 0; i < numTiles; i++) {
    uint64_t off = (i == 0) ? 0 : ld32(table + i * 4);
    uint64_t sz = (i + 1 < numTiles) ? (uint64_t)ld32(table + (i + 1) * 4) - off : lastSz;
    if (off + sz > end || sz == 0) {
      ok = false;
      break;
    }
    libdeflate_gdeflate_in_page page;
    page.data = dataStart + off;
    page.nbytes = (size_t)sz;
    enum libdeflate_result r =
        libdeflate_gdeflate_decompress(d, &page, 1, buf.data() + (size_t)i * 65536, 65536, nullptr);
    if (r != LIBDEFLATE_SUCCESS) {
      ok = false;
      break;
    }
  }
  libdeflate_free_gdeflate_decompressor(d);
  if (!ok) return false;
  buf.resize((size_t)uncompSize);
  out = std::move(buf);
  consumed = 8 + tableBytes + (size_t)end;
  return true;
}

// ============================================================================
// Oodle stream structure scanner (port of PrecompOodle.GetOodleSI)
// ============================================================================
static void oodle_get_si_rec(const uint8_t* buff, size_t size, size_t& csize, size_t& dsize,
                             int& group, bool& has_crc, int maxBlocks, bool first) {
  const size_t kMinSize = 64;
  const size_t kBlkSize = 262144;
  if (maxBlocks <= 0) return;
  size_t pos = 0; // relative budget checks use cumulative csize against size
  if (first) {
    csize = 0; dsize = 0; group = 0; has_crc = false;
    if (size < 8) return;
    if (buff[0] != 0x8C && buff[0] != 0xCC) return;
    bool compressed = buff[0] == 0x8C;
    if (compressed) {
      uint8_t t = buff[1];
      if (t == 0x06 || t == 0x0A || t == 0x0C) {
        size_t I = (size_t)(bd32(buff + 2) >> 8) + 6;
        size_t J = (size_t)((bd32(buff + 5) >> 8) & 0x7FFFF) + 8;
        if (I > J) {
          if (J + 4 > size) return;
          size_t K = (size_t)((bd32(buff + J) >> 8) & 0x7FFFF) + 3;
          if (I != J + K) return;
        } else if (I != J) {
          return;
        }
      } else if (t == 0x86 || t == 0x8A || t == 0x8C) {
        has_crc = true;
        size_t I = (size_t)(bd32(buff + 2) >> 8) + 9;
        size_t J = (size_t)((bd32(buff + 8) >> 8) & 0x7FFFF) + 11;
        if (I > J) {
          if (J + 4 > size) return;
          size_t K = (size_t)((bd32(buff + J) >> 8) & 0x7FFFF) + 3;
          if (I != J + K) return;
        } else if (I != J) {
          return;
        }
      } else {
        return;
      }
    } else {
      uint8_t t = buff[1];
      if (t != 0x06 && t != 0x0A && t != 0x0C) return;
    }
    uint8_t t = buff[1];
    if (t == 0x06 || t == 0x86) group = 1;
    else if (t == 0x0A || t == 0x8A) group = 2;
    else if (t == 0x0C || t == 0x8C) group = 3;
  } else {
    if (buff[0] != 0x0C && buff[0] != 0x4C) return;
    bool compressed = buff[0] == 0x0C;
    if (size < 8) return;
    if (compressed) {
      uint8_t t = buff[1];
      if (t == 0x06 || t == 0x0A || t == 0x0C) {
        if (((buff[5] >> 4) != 3) && ((buff[5] >> 4) != 8)) return;
      } else if (t == 0x86 || t == 0x8A || t == 0x8C) {
        if (size < 9) return;
        if (((buff[8] >> 4) != 3) && ((buff[8] >> 4) != 8)) return;
      } else {
        return;
      }
    } else {
      uint8_t t = buff[1];
      if (t != 0x06 && t != 0x0A && t != 0x0C) return;
    }
  }
  (void)pos;
  // Recompute Compressed flag (for first block too; recompute same way)
  bool compressed = first ? (buff[0] == 0x8C) : (buff[0] == 0x0C);
  if (compressed) {
    size_t I = 0;
    uint8_t t = buff[1];
    if (t == 0x06 || t == 0x0A || t == 0x0C) {
      I = (size_t)(bd32(buff + 2) >> 8) + 6;
    } else if (t == 0x86 || t == 0x8A || t == 0x8C) {
      I = (size_t)(bd32(buff + 2) >> 8) + 9;
    } else {
      return;
    }
    if (first && I < kMinSize) return;
    if (csize + I > size) {
      csize = 0;
      dsize = 0;
      return;
    }
    if (I == 0x00080005u) I = 6;
    csize += I;
    dsize += kBlkSize;
    maxBlocks--;
    if (I < size) oodle_get_si_rec(buff + I, size, csize, dsize, group, has_crc, maxBlocks, false);
  } else {
    uint8_t t = buff[1];
    if (t == 0x06 || t == 0x0A || t == 0x0C) {
      if (csize + kBlkSize + 3 <= size &&
          size >= kBlkSize + 4 &&
          (buff[kBlkSize + 2] == 0x0C || buff[kBlkSize + 2] == 0x4C) &&
          buff[kBlkSize + 3] == t) {
        csize += kBlkSize + 2;
        dsize += kBlkSize;
      } else if (!first && csize + 8 <= size) {
        csize += 8 + 2;
        dsize += 8;
        return;
      } else {
        return;
      }
      maxBlocks--;
      if (size >= kBlkSize + 2)
        oodle_get_si_rec(buff + kBlkSize + 2, size, csize, dsize, group, has_crc, maxBlocks, false);
    } else {
      return;
    }
  }
}

bool oodle_get_si(const uint8_t* buff, size_t size, size_t& csize, size_t& dsize, int& group,
                  bool& has_crc) {
  csize = 0;
  dsize = 0;
  group = 0;
  has_crc = false;
  if (size < 8) return false;
  oodle_get_si_rec(buff, size, csize, dsize, group, has_crc, 1 << 20, true);
  return csize > 0 && csize <= size;
}

// ============================================================================
// Stage dispatch
// ============================================================================
namespace {
inline bool is_stage_patch(const StageRecord& rec) { return rec.method == METH_PATCH; }

void append_u32(std::vector<uint8_t>& v, uint32_t x) {
  uint8_t b[4];
  st32(b, x);
  v.insert(v.end(), b, b + 4);
}

// ZSTD param2 helpers
uint32_t pack_zstd_params(bool checksum, bool content_size, bool has_dict) {
  return (checksum ? 1u : 0u) | (content_size ? 2u : 0u) | (has_dict ? 4u : 0u);
}

// Oodle param2 helpers: level bits0-3 (default 6), crc bit4, tradeoff bits8-18, dictKB bits19-31
uint32_t pack_oodle_params(int level, int crc, int tradeoff, int dict_kb) {
  if (level < 1 || level > 9) level = 6;
  uint32_t v = (uint32_t)(level & 0xF);
  if (crc > 0) v |= (1u << 4);
  if (tradeoff > 0) v |= ((uint32_t)(tradeoff & 0x7FF) << 8);
  if (dict_kb > 0) v |= ((uint32_t)(dict_kb & 0x1FFF) << 19);
  return v;
}
void unpack_oodle_params(uint32_t v, int& level, int& crc, int& tradeoff, int& dict_kb) {
  level = (int)(v & 0xF);
  if (level < 1 || level > 9) level = 6;
  crc = (v & 16) ? 1 : -1;
  tradeoff = (int)((v >> 8) & 0x7FF);
  if (tradeoff == 0) tradeoff = -1;
  dict_kb = (int)((v >> 19) & 0x1FFF);
  if (dict_kb == 0) dict_kb = -1;
}

size_t resolve_key_token(const std::string& tok, const std::map<std::string, std::vector<uint8_t>>* resources,
                         const std::vector<uint8_t>* fallback, const Options& opt,
                         std::vector<uint8_t>& out) {
  out.clear();
  if (resources) {
    for (const auto& kv : *resources) {
      if (iequals(kv.first, tok)) {
        out = kv.second;
        return out.size();
      }
    }
  }
  bool hexish = false;
  if (tok.size() >= 2 && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) hexish = true;
  else if (!tok.empty() && (tok[0] == '$' || tok[0] == '#')) hexish = true;
  else if (!tok.empty()) {
    hexish = (tok.size() % 2 == 0);
    for (char c : tok)
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
        hexish = false;
        break;
      }
  }
  if (hexish && hex_decode(tok, out, true) && !out.empty()) return out.size();
  if (!tok.empty() && tok[0] == '@') {
    if (read_file_bytes(tok.substr(1), out)) return out.size();
    out.clear();
  }
  // Try file in plugin dirs / ini paths
  for (const auto& dir : opt.plugin_dirs) {
    if (read_file_bytes(path_join(dir, tok), out)) return out.size();
  }
  for (const auto& p : opt.ini_paths) {
    std::string dir = dir_exists(p) ? p : path_dirname(p);
    if (read_file_bytes(path_join(dir, tok), out)) return out.size();
    out.clear();
  }
  if (fallback && !fallback->empty()) {
    out = *fallback;
    return out.size();
  }
  return 0;
}
} // namespace

bool parse_stage_string(const std::string& codec_str, StageSpec& spec, const Options& opt,
                        std::vector<uint8_t>* resource_data_fallback,
                        const std::map<std::string, std::vector<uint8_t>>* resources) {
  spec = StageSpec();
  std::string s = trim_str(codec_str);
  if (s.empty()) return false;
  std::vector<std::string> parts;
  size_t p = 0;
  while (p <= s.size()) {
    size_t q = s.find(':', p);
    if (q == std::string::npos) q = s.size();
    parts.push_back(trim_str(s.substr(p, q - p)));
    if (q == s.size()) break;
    p = q + 1;
  }
  if (parts.empty() || parts[0].empty()) return false;
  std::string name = to_lower(parts[0]);
  spec.name = name;
  std::vector<std::string> params(parts.begin() + 1, parts.end());
  if (name == "zlib" || name == "deflate" || name == "preflate" || name == "gzip" || name == "png") {
    spec.codec = CID_DEFLATE;
    if (name == "zlib") spec.flags = WRAP_ZLIB;
    else if (name == "gzip") spec.flags = WRAP_GZIP;
    else if (name == "png") spec.flags = WRAP_PNG;
    else spec.flags = WRAP_RAW;
    spec.param1 = 5; // default zlib 6/8
    for (const auto& pr : params) {
      if (pr.size() >= 2 && (pr[0] == 'l' || pr[0] == 'L')) {
        int L = 6, M = 8;
        std::string d = pr.substr(1);
        bool digits = !d.empty();
        for (char c : d)
          if (c < '0' || c > '9') { digits = false; break; }
        if (digits && d.size() == 1) { L = d[0] - '0'; M = 8; }
        else if (digits && d.size() == 2) { L = d[0] - '0'; M = d[1] - '0'; }
        else return false;
        if (L < 1 || L > 9) return false;
        if (M == 8) spec.param1 = (uint32_t)(L - 1);
        else if (M == 9) spec.param1 = (uint32_t)(9 + L - 1);
        else return false;
      }
      // other params ignored for deflate
    }
    return true;
  }
  if (name == "lz4" || name == "lz4hc") {
    spec.codec = CID_LZ4B;
    spec.param1 = (name == "lz4") ? 0 : 9;
    for (const auto& pr : params) {
      if (pr.size() >= 2 && (pr[0] == 'l' || pr[0] == 'L')) {
        uint32_t v;
        if (!parse_u32(pr.substr(1), v) || v > 12) return false;
        spec.param1 = v;
      }
    }
    return true;
  }
  if (name == "lz4f") {
    spec.codec = CID_LZ4F;
    spec.param1 = 0;
    spec.param2 = 0;
    for (const auto& pr : params) {
      if (pr.size() >= 2 && (pr[0] == 'l' || pr[0] == 'L')) {
        uint32_t v;
        if (!parse_u32(pr.substr(1), v) || v > 12) return false;
        spec.param1 = v;
      } else if (pr.size() >= 2 && (pr[0] == 'b' || pr[0] == 'B')) {
        uint32_t v;
        if (!parse_u32(pr.substr(1), v) || v < 4 || v > 7) return false;
        spec.param2 = (spec.param2 & ~7u) | v;
      }
    }
    return true;
  }
  if (name == "zstd") {
    spec.codec = CID_ZSTD;
    spec.param1 = 0;
    int level = 0;
    for (const auto& pr : params) {
      if (pr.empty()) continue;
      if (pr.size() >= 2 && (pr[0] == 'l' || pr[0] == 'L')) {
        uint32_t v;
        if (!parse_u32(pr.substr(1), v) || v < 1 || v > 22) return false;
        level = (int)v;
      } else if (pr.size() >= 2 && (pr[0] == 'b' || pr[0] == 'B' || pr[0] == 'w' || pr[0] == 'W' ||
                                    pr[0] == 'f' || pr[0] == 'F' || pr[0] == 't' || pr[0] == 'T')) {
        // accepted tuning options; not required for reconstruction hints
      } else {
        // treat as dictionary resource name
        std::vector<uint8_t> d;
        if (resolve_key_token(pr, resources, resource_data_fallback, opt, d))
          spec.dict = std::move(d);
        else
          return false;
      }
    }
    spec.param1 = (uint32_t)level;
    return true;
  }
  if (name == "lzo1x") {
    spec.codec = CID_LZO1X;
    spec.param1 = 1;
    for (const auto& pr : params) {
      if (pr == "v999" || pr.rfind("l", 0) == 0) continue;
    }
    return true;
  }
  if (name == "gdeflate") {
    spec.codec = CID_GDEFLATE;
    spec.param1 = 0;
    for (const auto& pr : params) {
      if (pr.size() >= 2 && (pr[0] == 'l' || pr[0] == 'L')) {
        uint32_t v;
        if (!parse_u32(pr.substr(1), v) || v < 1 || v > 12) return false;
        spec.param1 = v;
      }
    }
    return true;
  }
  if (name == "unravel") {
    spec.codec = CID_UNRAVEL;
    spec.param1 = 9;
    return true;
  }
  int ocid = oodle_codec_id(name);
  if (ocid) {
    spec.codec = CID_OODLE;
    spec.param1 = (uint32_t)ocid;
    int level = 6, crc = -1, tradeoff = -1, dict_kb = -1;
    for (const auto& pr : params) {
      if (pr.size() >= 2 && (pr[0] == 'l' || pr[0] == 'L')) {
        uint32_t v;
        if (!parse_u32(pr.substr(1), v) || v < 1 || v > 9) return false;
        level = (int)v;
      } else if (pr.size() >= 2 && (pr[0] == 't' || pr[0] == 'T') && pr[1] >= '0' && pr[1] <= '9') {
        uint32_t v;
        if (!parse_u32(pr.substr(1), v)) return false;
        tradeoff = (int)v;
      } else if (pr.size() >= 2 && (pr[0] == 'b' || pr[0] == 'B') && pr[1] >= '0' && pr[1] <= '9') {
        uint32_t v;
        if (!parse_u32(pr.substr(1), v)) return false;
        dict_kb = (int)v;
      } else if (pr == "c1") {
        crc = 1;
      } else if (pr == "c0") {
        crc = 0;
      } else if (pr.empty()) {
        continue;
      } else {
        return false;
      }
    }
    spec.param2 = pack_oodle_params(level, crc, tradeoff, dict_kb);
    return true;
  }
  if (name == "xor" || name == "rc4") {
    spec.codec = (name == "xor") ? CID_XOR : CID_RC4;
    bool have_key = false;
    for (const auto& pr : params) {
      if (pr.empty()) continue;
      std::vector<uint8_t> k;
      if (!resolve_key_token(pr, resources, resource_data_fallback, opt, k)) return false;
      spec.key.insert(spec.key.end(), k.begin(), k.end());
      have_key = true;
    }
    return have_key;
  }
  if (name == "aes") {
    spec.codec = CID_AES;
    int mode = -1;
    bool have_key = false, have_iv = false;
    for (const auto& pr : params) {
      if (pr.empty()) continue;
      std::string pl = to_lower(pr);
      if (pl == "ecb" || pl == "cbc" || pl == "ctr") {
        if (pl == "ecb") mode = 0;
        else if (pl == "cbc") mode = 1;
        else mode = 2;
        continue;
      }
      if (pl.rfind("m=", 0) == 0) {
        std::string m = pl.substr(2);
        if (m == "ecb") mode = 0;
        else if (m == "cbc") mode = 1;
        else if (m == "ctr") mode = 2;
        else return false;
        continue;
      }
      std::vector<uint8_t> k;
      if (!resolve_key_token(pr, resources, resource_data_fallback, opt, k)) return false;
      if (!have_key) {
        spec.key = std::move(k);
        have_key = true;
      } else if (!have_iv) {
        spec.iv = std::move(k);
        have_iv = true;
      } else {
        return false;
      }
    }
    if (!have_key) return false;
    if (spec.key.size() != 16 && spec.key.size() != 24 && spec.key.size() != 32) return false;
    if (mode < 0) mode = have_iv ? 1 : 0;
    if (mode == 0) {
      if (have_iv) return false;
    } else {
      if (!have_iv || spec.iv.size() != 16) return false;
    }
    spec.flags = (uint8_t)(mode & 3);
    return true;
  }
  return false;
}

bool stage_decode(const StageSpec& spec, const uint8_t* in, size_t in_len, size_t& consumed,
                  std::vector<uint8_t>& out, const Options& opt, OodleLib* oodle) {
  (void)opt;
  out.clear();
  consumed = 0;
  switch (spec.codec) {
    case CID_DEFLATE:
      return deflate_wrap_decode(spec.flags & 3u, in, in_len, out, consumed);
    case CID_LZ4F: {
      Lz4fHeader h;
      if (!lz4f_parse_header(in, in_len, h)) return false;
      return lz4f_decode_stream(in, in_len, out, consumed);
    }
    case CID_LZ4B: {
      if (spec.new_size_hint <= 0) return false;
      if (!lz4_decompress_block(in, in_len, (size_t)spec.new_size_hint, out)) return false;
      consumed = in_len;
      return true;
    }
    case CID_ZSTD: {
      const uint8_t* dict = spec.dict.empty() ? nullptr : spec.dict.data();
      size_t dict_len = spec.dict.size();
      return zstd_decompress_stream(in, in_len, dict, dict_len, out, consumed);
    }
    case CID_LZO1X: {
      if (spec.new_size_hint > 0 && spec.new_size_hint <= (int64_t)kMaxStreamOut) {
        size_t hint = (size_t)spec.new_size_hint;
        out.resize(hint);
        lzo_uint olen = (lzo_uint)hint;
        int r = lzo1x_decompress_safe((const lzo_bytep)in, (lzo_uint)in_len, (lzo_bytep)out.data(),
                                      &olen, nullptr);
        if (r != LZO_E_OK) {
          out.clear();
          return false;
        }
        out.resize((size_t)olen);
        consumed = in_len;
        return true;
      }
      std::vector<uint8_t> scratch(16u << 20);
      size_t dsize = 0, csize = 0;
      if (!lzo_probe_stream(in, in_len, scratch, dsize, csize)) return false;
      if (dsize > scratch.size()) return false;
      out.assign(scratch.begin(), scratch.begin() + dsize);
      consumed = csize;
      return true;
    }
    case CID_GDEFLATE: {
      if (!gdeflate_stream_decode(in, in_len, consumed, out)) return false;
      return true;
    }
    case CID_OODLE: {
      if (!oodle || !oodle->loaded()) return false;
      size_t csize = 0, dsize = 0;
      int group = 0;
      bool has_crc = false;
      if (!oodle_get_si(in, in_len, csize, dsize, group, has_crc)) return false;
      size_t cap = dsize;
      if (spec.new_size_hint > 0 && (size_t)spec.new_size_hint > cap) cap = (size_t)spec.new_size_hint;
      if (cap == 0 || cap > kMaxStreamOut) return false;
      std::vector<uint8_t> buf(cap);
      size_t got = oodle->decompress(in, csize, buf.data(), buf.size());
      if (got == 0 || got > buf.size()) return false;
      out.assign(buf.begin(), buf.begin() + got);
      consumed = csize;
      return true;
    }
    case CID_XOR: {
      if (spec.key.empty()) return false;
      out.assign(in, in + in_len);
      xor_apply(out.data(), out.size(), spec.key.data(), spec.key.size());
      consumed = in_len;
      return true;
    }
    case CID_RC4: {
      if (spec.key.empty()) return false;
      out.assign(in, in + in_len);
      rc4_apply(out.data(), out.size(), spec.key.data(), spec.key.size());
      consumed = in_len;
      return true;
    }
    case CID_AES: {
      int mode = spec.flags & 3;
      if (spec.key.empty()) return false;
      if ((mode == 0 || mode == 1) && (in_len % 16) != 0) return false;
      out.assign(in, in + in_len);
      if (!aes_apply(out.data(), out.size(), spec.key.data(), spec.key.size(), spec.iv.data(),
                     spec.iv.size(), mode, true))
        return false;
      consumed = in_len;
      return true;
    }
    case CID_BSA: {
      if (spec.new_size_hint <= 0) return false;
      size_t pre = spec.bsa_prefix.size();
      size_t tr = spec.bsa_trailer.size();
      if (pre + tr >= in_len && !(pre == 0 && tr == 0)) return false;
      if (pre + tr > in_len) return false;
      size_t mid_len = in_len - pre - tr;
      if (!lz4_decompress_block(in + pre, mid_len, (size_t)spec.new_size_hint, out)) return false;
      consumed = in_len;
      return true;
    }
    case CID_UNRAVEL: {
      if (spec.new_size_hint <= 0) return false;
      if (!unravel_decode(in, in_len, (size_t)spec.new_size_hint, out)) return false;
      consumed = in_len;
      return true;
    }
    default:
      return false;
  }
}

bool stage_analyze(const StageSpec& spec, const uint8_t* in, size_t in_len, size_t& consumed,
                   std::vector<uint8_t>& unpacked, StageRecord& rec, std::vector<uint8_t>& ext,
                   const Options& opt, OodleLib* oodle) {
  consumed = 0;
  unpacked.clear();
  rec = StageRecord();
  ext.clear();
  if (spec.codec == CID_DEFLATE) {
    return deflate_analyze(spec, in, in_len, consumed, unpacked, rec, ext, opt);
  }
  if (spec.codec == CID_LZ4F) {
    Lz4fHeader h;
    if (!lz4f_parse_header(in, in_len, h)) return false;
    if (!lz4f_decode_stream(in, in_len, unpacked, consumed)) return false;
    if (consumed != in_len) return false;
    rec.codec = CID_LZ4F;
    rec.method = METH_DIRECT;
    rec.param1 = 0;
    rec.param2 = lz4f_pack_prefs(h);
    std::vector<uint8_t> re;
    std::vector<int> levels = {0, 9, 3, 12, 6, 1, 2, 4, 5, 7, 8, 10, 11};
    if (spec.param1 <= 12) {
      levels.erase(std::remove(levels.begin(), levels.end(), (int)spec.param1), levels.end());
      levels.insert(levels.begin(), (int)spec.param1);
    }
    bool exact = false;
    for (int lv : levels) {
      if (lz4f_compress_frame_ex(unpacked.data(), unpacked.size(), lv, h, re) &&
          re.size() == in_len && memcmp(re.data(), in, in_len) == 0) {
        rec.method = METH_DIRECT;
        rec.param1 = (uint32_t)lv;
        exact = true;
        break;
      }
    }
    if (exact) return true;
    if (opt.diff_tolerance <= 0.0 || in_len == 0) return false;
    int base_level = 0;
    if (!lz4f_compress_frame_ex(unpacked.data(), unpacked.size(), base_level, h, re)) return false;
    std::vector<uint8_t> patch;
    if (!make_zstd_patch(in, in_len, re.data(), re.size(), opt.patch_level, patch)) return false;
    if ((double)patch.size() > opt.diff_tolerance * (double)in_len) return false;
    rec.method = METH_PATCH;
    rec.param1 = (uint32_t)base_level;
    append_u32(ext, (uint32_t)in_len);
    ext.insert(ext.end(), patch.begin(), patch.end());
    return true;
  }
  if (spec.codec == CID_LZ4B) {
    if (spec.new_size_hint <= 0) return false;
    if (!lz4_decompress_block(in, in_len, (size_t)spec.new_size_hint, unpacked)) return false;
    consumed = in_len;
    rec.codec = CID_LZ4B;
    rec.method = METH_DIRECT;
    int hint = (int)spec.param1;
    if (hint < 0 || hint > 12) hint = 0;
    std::vector<int> levels = {hint, 0, 9, 12, 1, 2, 3, 4, 5, 6, 7, 8, 10, 11};
    bool exact = false;
    std::vector<uint8_t> re;
    for (int lv : levels) {
      if (lz4_compress_block_level(unpacked.data(), unpacked.size(), lv, re) && re.size() == in_len &&
          memcmp(re.data(), in, in_len) == 0) {
        rec.method = METH_DIRECT;
        rec.param1 = (uint32_t)lv;
        exact = true;
        break;
      }
    }
    if (exact) return true;
    if (opt.diff_tolerance <= 0.0 || in_len == 0) return false;
    if (!lz4_compress_block_level(unpacked.data(), unpacked.size(), hint, re)) return false;
    std::vector<uint8_t> patch;
    if (!make_zstd_patch(in, in_len, re.data(), re.size(), opt.patch_level, patch)) return false;
    if ((double)patch.size() > opt.diff_tolerance * (double)in_len) return false;
    rec.method = METH_PATCH;
    rec.param1 = (uint32_t)hint;
    append_u32(ext, (uint32_t)in_len);
    ext.insert(ext.end(), patch.begin(), patch.end());
    return true;
  }
  if (spec.codec == CID_ZSTD) {
    const uint8_t* dict = spec.dict.empty() ? nullptr : spec.dict.data();
    size_t dict_len = spec.dict.size();
    if (!zstd_decompress_stream(in, in_len, dict, dict_len, unpacked, consumed)) return false;
    if (consumed != in_len) return false;
    // Manual Zstd frame header parse for flags.
    if (in_len < 5) return false;
    uint8_t fhd = in[4];
    bool checksum = (fhd & 0x04) != 0;
    bool single_segment = (fhd & 0x20) != 0;
    int fcs_flag = (fhd >> 6) & 3;
    bool has_fcs = !(fcs_flag == 0 && !single_segment);
    bool has_dict = !spec.dict.empty();
    rec.codec = CID_ZSTD;
    rec.param2 = pack_zstd_params(checksum, has_fcs, has_dict);
    if (has_dict) {
      append_u32(ext, (uint32_t)dict_len);
      ext.insert(ext.end(), dict, dict + dict_len);
    }
    int hint = (int)spec.param1;
    std::vector<int> levels = {3, 1, 6, 9, 12, 15, 19, 2, 4, 5, 7, 8, 10, 11, 13, 14, 16, 17, 18, 22};
    if (hint >= 1 && hint <= 22) {
      levels.erase(std::remove(levels.begin(), levels.end(), hint), levels.end());
      levels.insert(levels.begin(), hint);
    }
    std::vector<uint8_t> re;
    bool exact = false;
    for (int lv : levels) {
      if (zstd_compress_ex(unpacked.data(), unpacked.size(), lv, checksum, has_fcs, dict, dict_len,
                           re) &&
          re.size() == in_len && memcmp(re.data(), in, in_len) == 0) {
        rec.method = METH_DIRECT;
        rec.param1 = (uint32_t)lv;
        exact = true;
        break;
      }
    }
    if (exact) return true;
    if (opt.diff_tolerance <= 0.0 || in_len == 0) return false;
    int base_level = (hint >= 1 && hint <= 22) ? hint : 3;
    if (!zstd_compress_ex(unpacked.data(), unpacked.size(), base_level, checksum, has_fcs, dict,
                          dict_len, re))
      return false;
    std::vector<uint8_t> patch;
    if (!make_zstd_patch(in, in_len, re.data(), re.size(), opt.patch_level, patch)) return false;
    if ((double)patch.size() > opt.diff_tolerance * (double)in_len) return false;
    rec.method = METH_PATCH;
    rec.param1 = (uint32_t)base_level;
    append_u32(ext, (uint32_t)in_len);
    ext.insert(ext.end(), patch.begin(), patch.end());
    return true;
  }
  if (spec.codec == CID_LZO1X) {
    if (!stage_decode(spec, in, in_len, consumed, unpacked, opt, oodle)) return false;
    if (consumed != in_len) return false;
    if (unpacked.size() <= in_len) return false;
    rec.codec = CID_LZO1X;
    rec.method = METH_DIRECT;
    rec.param1 = 1;
    std::vector<uint8_t> re;
    if (lzo_compress_block(unpacked.data(), unpacked.size(), re) && re.size() == in_len &&
        memcmp(re.data(), in, in_len) == 0)
      return true;
    if (opt.diff_tolerance <= 0.0 || in_len == 0) return false;
    if (!lzo_compress_block(unpacked.data(), unpacked.size(), re)) return false;
    std::vector<uint8_t> patch;
    if (!make_zstd_patch(in, in_len, re.data(), re.size(), opt.patch_level, patch)) return false;
    if ((double)patch.size() > opt.diff_tolerance * (double)in_len) return false;
    rec.method = METH_PATCH;
    rec.param1 = 1;
    append_u32(ext, (uint32_t)in_len);
    ext.insert(ext.end(), patch.begin(), patch.end());
    return true;
  }
  if (spec.codec == CID_GDEFLATE) {
    if (!gdeflate_stream_decode(in, in_len, consumed, unpacked)) return false;
    if (consumed != in_len) return false;
    rec.codec = CID_GDEFLATE;
    rec.method = METH_DIRECT;
    int hint = (int)spec.param1;
    std::vector<int> levels = {6, 1, 9, 12, 3, 5, 7, 8, 10, 11, 2, 4};
    if (hint >= 1 && hint <= 12) {
      levels.erase(std::remove(levels.begin(), levels.end(), hint), levels.end());
      levels.insert(levels.begin(), hint);
    }
    std::vector<uint8_t> re;
    bool exact = false;
    for (int lv : levels) {
      if (gdeflate_stream_encode(unpacked.data(), unpacked.size(), lv, re) && re.size() == in_len &&
          memcmp(re.data(), in, in_len) == 0) {
        rec.method = METH_DIRECT;
        rec.param1 = (uint32_t)lv;
        exact = true;
        break;
      }
    }
    if (exact) return true;
    if (opt.diff_tolerance <= 0.0 || in_len == 0) return false;
    int base_level = (hint >= 1 && hint <= 12) ? hint : 6;
    if (!gdeflate_stream_encode(unpacked.data(), unpacked.size(), base_level, re)) return false;
    std::vector<uint8_t> patch;
    if (!make_zstd_patch(in, in_len, re.data(), re.size(), opt.patch_level, patch)) return false;
    if ((double)patch.size() > opt.diff_tolerance * (double)in_len) return false;
    rec.method = METH_PATCH;
    rec.param1 = (uint32_t)base_level;
    append_u32(ext, (uint32_t)in_len);
    ext.insert(ext.end(), patch.begin(), patch.end());
    return true;
  }
  if (spec.codec == CID_OODLE) {
    if (!oodle || !oodle->loaded()) return false;
    size_t csize = 0, dsize = 0;
    int group = 0;
    bool has_crc = false;
    if (!oodle_get_si(in, in_len, csize, dsize, group, has_crc)) return false;
    if (csize != in_len) return false;
    size_t cap = dsize;
    if (spec.new_size_hint > 0 && (size_t)spec.new_size_hint > cap) cap = (size_t)spec.new_size_hint;
    if (cap == 0 || cap > kMaxStreamOut) return false;
    std::vector<uint8_t> buf(cap);
    size_t got = oodle->decompress(in, csize, buf.data(), buf.size());
    if (got == 0 || got > buf.size()) return false;
    unpacked.assign(buf.begin(), buf.begin() + got);
    consumed = csize;
    rec.codec = CID_OODLE;
    rec.method = METH_DIRECT;
    int hint_level = 6, hint_crc = -1, hint_tradeoff = -1, hint_dict = -1;
    if (spec.codec == CID_OODLE && spec.param2 != 0)
      unpack_oodle_params(spec.param2, hint_level, hint_crc, hint_tradeoff, hint_dict);
    std::vector<int> codecs;
    if (spec.param1 >= 7 && spec.param1 <= 13 && oodle_codec_name((int)spec.param1)) {
      codecs.push_back((int)spec.param1);
    } else {
      if (group == 1) codecs = {8};
      else if (group == 2) codecs = {9, 11};
      else if (group == 3) codecs = {13};
      else return false;
    }
    std::vector<int> levels;
    if (spec.param2 != 0) levels.push_back(hint_level);
    for (int lv : {6, 4, 8, 5, 7, 9, 1, 2, 3})
      if (std::find(levels.begin(), levels.end(), lv) == levels.end()) levels.push_back(lv);
    if (spec.param2 == 0) {
      // default tradeoff/dict unknown: use library defaults (pass -1)
    }
    std::vector<uint8_t> re;
    bool exact = false;
    for (int cid : codecs) {
      for (int lv : levels) {
        if (oodle->compress(cid, lv, unpacked.data(), unpacked.size(), re, hint_crc,
                            spec.param2 ? hint_tradeoff : -1, spec.param2 ? hint_dict : -1) &&
            re.size() == in_len && memcmp(re.data(), in, in_len) == 0) {
          rec.method = METH_DIRECT;
          rec.param1 = (uint32_t)cid;
          rec.param2 = pack_oodle_params(lv, hint_crc, spec.param2 ? hint_tradeoff : -1,
                                         spec.param2 ? hint_dict : -1);
          exact = true;
          break;
        }
      }
      if (exact) break;
    }
    if (exact) return true;
    if (opt.diff_tolerance <= 0.0 || in_len == 0) return false;
    int base_cid = codecs.empty() ? 0 : codecs[0];
    int base_level = spec.param2 ? hint_level : 6;
    if (!oodle->compress(base_cid, base_level, unpacked.data(), unpacked.size(), re, hint_crc,
                         spec.param2 ? hint_tradeoff : -1, spec.param2 ? hint_dict : -1))
      return false;
    std::vector<uint8_t> patch;
    if (!make_zstd_patch(in, in_len, re.data(), re.size(), opt.patch_level, patch)) return false;
    if ((double)patch.size() > opt.diff_tolerance * (double)in_len) return false;
    rec.method = METH_PATCH;
    rec.param1 = (uint32_t)base_cid;
    rec.param2 = pack_oodle_params(base_level, hint_crc, spec.param2 ? hint_tradeoff : -1,
                                   spec.param2 ? hint_dict : -1);
    append_u32(ext, (uint32_t)in_len);
    ext.insert(ext.end(), patch.begin(), patch.end());
    return true;
  }
  if (spec.codec == CID_XOR || spec.codec == CID_RC4) {
    if (spec.key.empty()) return false;
    if (!stage_decode(spec, in, in_len, consumed, unpacked, opt, oodle)) return false;
    if (consumed != in_len) return false;
    rec.codec = spec.codec;
    rec.method = 0;
    rec.param1 = (uint32_t)spec.key.size();
    ext = spec.key;
    return true;
  }
  if (spec.codec == CID_AES) {
    int mode = spec.flags & 3;
    if (spec.key.empty()) return false;
    if ((mode == 0 || mode == 1) && (in_len % 16) != 0) return false;
    if (!stage_decode(spec, in, in_len, consumed, unpacked, opt, oodle)) return false;
    if (consumed != in_len) return false;
    rec.codec = CID_AES;
    rec.method = 0;
    rec.flags = (uint16_t)(mode & 3);
    rec.param1 = (uint32_t)spec.key.size();
    rec.param2 = (uint32_t)spec.iv.size();
    ext = spec.key;
    ext.insert(ext.end(), spec.iv.begin(), spec.iv.end());
    return true;
  }
  if (spec.codec == CID_BSA) {
    if (spec.new_size_hint <= 0) return false;
    size_t pre = spec.bsa_prefix.size();
    size_t tr = spec.bsa_trailer.size();
    if (pre + tr > in_len) return false;
    size_t mid_len = in_len - pre - tr;
    if (!lz4_decompress_block(in + pre, mid_len, (size_t)spec.new_size_hint, unpacked)) return false;
    consumed = in_len;
    rec.codec = CID_BSA;
    rec.method = METH_DIRECT;
    int level = 9;
    std::vector<uint8_t> re;
    if (!lz4_compress_block_level(unpacked.data(), unpacked.size(), level, re)) return false;
    append_u32(ext, (uint32_t)tr);
    ext.insert(ext.end(), spec.bsa_prefix.begin(), spec.bsa_prefix.end());
    ext.insert(ext.end(), spec.bsa_trailer.begin(), spec.bsa_trailer.end());
    rec.param1 = (uint32_t)level;
    rec.param2 = (uint32_t)pre;
    if (re.size() == mid_len && memcmp(re.data(), in + pre, mid_len) == 0) {
      rec.method = METH_DIRECT;
      return true;
    }
    if (opt.diff_tolerance <= 0.0 || mid_len == 0) return false;
    std::vector<uint8_t> patch;
    if (!make_zstd_patch(in + pre, mid_len, re.data(), re.size(), opt.patch_level, patch)) return false;
    if ((double)patch.size() > opt.diff_tolerance * (double)in_len) return false;
    rec.method = METH_PATCH;
    append_u32(ext, (uint32_t)mid_len);
    ext.insert(ext.end(), patch.begin(), patch.end());
    return true;
  }
  if (spec.codec == CID_UNRAVEL) {
    if (spec.new_size_hint <= 0) return false;
    if (!unravel_decode(in, in_len, (size_t)spec.new_size_hint, unpacked)) return false;
    consumed = in_len;
    rec.codec = CID_UNRAVEL;
    rec.method = METH_DIRECT;
    rec.param1 = 9;
    std::vector<uint8_t> re;
    if (!unravel_encode(unpacked.data(), unpacked.size(), re)) return false;
    if (re.size() == in_len && memcmp(re.data(), in, in_len) == 0) return true;
    if (opt.diff_tolerance <= 0.0 || in_len == 0) return false;
    std::vector<uint8_t> patch;
    if (!make_zstd_patch(in, in_len, re.data(), re.size(), opt.patch_level, patch)) return false;
    if ((double)patch.size() > opt.diff_tolerance * (double)in_len) return false;
    rec.method = METH_PATCH;
    append_u32(ext, (uint32_t)in_len);
    ext.insert(ext.end(), patch.begin(), patch.end());
    return true;
  }
  return false;
}

bool stage_reconstruct(const StageRecord& rec, const std::vector<uint8_t>& ext,
                       const std::vector<uint8_t>& cur, std::vector<uint8_t>& out,
                       const Options& opt, OodleLib* oodle) {
  out.clear();
  switch (rec.codec) {
    case CID_DEFLATE:
      return deflate_reconstruct(rec, ext, cur, out, opt);
    case CID_LZ4F: {
      Lz4fHeader h;
      lz4f_unpack_prefs(rec.param2, h);
      std::vector<uint8_t> re;
      if (!lz4f_compress_frame_ex(cur.data(), cur.size(), (int)rec.param1, h, re))
        fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      if (rec.method == METH_DIRECT) {
        out = std::move(re);
        return true;
      }
      if (rec.method == METH_PATCH) {
        if (ext.size() < 4) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        uint32_t orig_len = ld32(ext.data());
        if (!apply_zstd_patch(ext.data() + 4, ext.size() - 4, re.data(), re.size(), orig_len, out))
          fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        return true;
      }
      fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    }
    case CID_LZ4B: {
      std::vector<uint8_t> re;
      if (!lz4_compress_block_level(cur.data(), cur.size(), (int)rec.param1, re))
        fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      if (rec.method == METH_DIRECT) {
        out = std::move(re);
        return true;
      }
      if (rec.method == METH_PATCH) {
        if (ext.size() < 4) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        uint32_t orig_len = ld32(ext.data());
        if (!apply_zstd_patch(ext.data() + 4, ext.size() - 4, re.data(), re.size(), orig_len, out))
          fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        return true;
      }
      fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    }
    case CID_ZSTD: {
      bool checksum = (rec.param2 & 1) != 0;
      bool content_size = (rec.param2 & 2) != 0;
      bool has_dict = (rec.param2 & 4) != 0;
      size_t off = 0;
      const uint8_t* dict = nullptr;
      size_t dict_len = 0;
      if (has_dict) {
        if (ext.size() < 4) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        dict_len = ld32(ext.data());
        if (4 + dict_len > ext.size()) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        dict = ext.data() + 4;
        off = 4 + dict_len;
      }
      std::vector<uint8_t> re;
      if (!zstd_compress_ex(cur.data(), cur.size(), (int)rec.param1, checksum, content_size, dict,
                            dict_len, re))
        fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      if (rec.method == METH_DIRECT) {
        out = std::move(re);
        return true;
      }
      if (rec.method == METH_PATCH) {
        if (ext.size() < off + 4) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        uint32_t orig_len = ld32(ext.data() + off);
        if (!apply_zstd_patch(ext.data() + off + 4, ext.size() - off - 4, re.data(), re.size(),
                              orig_len, out))
          fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        return true;
      }
      fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    }
    case CID_LZO1X: {
      std::vector<uint8_t> re;
      if (!lzo_compress_block(cur.data(), cur.size(), re)) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      if (rec.method == METH_DIRECT) {
        out = std::move(re);
        return true;
      }
      if (rec.method == METH_PATCH) {
        if (ext.size() < 4) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        uint32_t orig_len = ld32(ext.data());
        if (!apply_zstd_patch(ext.data() + 4, ext.size() - 4, re.data(), re.size(), orig_len, out))
          fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        return true;
      }
      fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    }
    case CID_GDEFLATE: {
      std::vector<uint8_t> re;
      if (!gdeflate_stream_encode(cur.data(), cur.size(), (int)rec.param1, re))
        fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      if (rec.method == METH_DIRECT) {
        out = std::move(re);
        return true;
      }
      if (rec.method == METH_PATCH) {
        if (ext.size() < 4) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        uint32_t orig_len = ld32(ext.data());
        if (!apply_zstd_patch(ext.data() + 4, ext.size() - 4, re.data(), re.size(), orig_len, out))
          fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        return true;
      }
      fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    }
    case CID_OODLE: {
      if (!oodle || !oodle->loaded()) fail(CLS_ERROR_GENERAL);
      int level, crc, tradeoff, dict_kb;
      unpack_oodle_params(rec.param2, level, crc, tradeoff, dict_kb);
      std::vector<uint8_t> re;
      if (!oodle->compress((int)rec.param1, level, cur.data(), cur.size(), re, crc, tradeoff, dict_kb))
        fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      if (rec.method == METH_DIRECT) {
        out = std::move(re);
        return true;
      }
      if (rec.method == METH_PATCH) {
        if (ext.size() < 4) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        uint32_t orig_len = ld32(ext.data());
        if (!apply_zstd_patch(ext.data() + 4, ext.size() - 4, re.data(), re.size(), orig_len, out))
          fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        return true;
      }
      fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    }
    case CID_XOR:
      out = cur;
      if (ext.empty()) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      xor_apply(out.data(), out.size(), ext.data(), ext.size());
      return true;
    case CID_RC4:
      out = cur;
      if (ext.empty()) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      rc4_apply(out.data(), out.size(), ext.data(), ext.size());
      return true;
    case CID_AES: {
      if (ext.size() != (size_t)rec.param1 + (size_t)rec.param2) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      int mode = rec.flags & 3;
      if ((mode == 0 || mode == 1) && (cur.size() % 16) != 0) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      out = cur;
      if (!aes_apply(out.data(), out.size(), ext.data(), rec.param1, ext.data() + rec.param1,
                     rec.param2, mode, false))
        fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      return true;
    }
    case CID_BSA: {
      size_t pre = rec.param2;
      if (ext.size() < 4) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      size_t tr = ld32(ext.data());
      if (4 + pre + tr > ext.size()) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      std::vector<uint8_t> mid;
      if (!lz4_compress_block_level(cur.data(), cur.size(), (int)rec.param1, mid))
        fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      size_t recon_off = 4 + pre + tr;
      if (rec.method == METH_DIRECT) {
        out.reserve(pre + mid.size() + tr);
        out.insert(out.end(), ext.begin() + 4, ext.begin() + 4 + pre);
        out.insert(out.end(), mid.begin(), mid.end());
        out.insert(out.end(), ext.begin() + 4 + pre, ext.begin() + 4 + pre + tr);
        return true;
      }
      if (rec.method == METH_PATCH) {
        if (ext.size() < recon_off + 4) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        uint32_t orig_mid = ld32(ext.data() + recon_off);
        std::vector<uint8_t> orig;
        if (!apply_zstd_patch(ext.data() + recon_off + 4, ext.size() - recon_off - 4, mid.data(),
                              mid.size(), orig_mid, orig))
          fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        out.reserve(pre + orig.size() + tr);
        out.insert(out.end(), ext.begin() + 4, ext.begin() + 4 + pre);
        out.insert(out.end(), orig.begin(), orig.end());
        out.insert(out.end(), ext.begin() + 4 + pre, ext.begin() + 4 + pre + tr);
        return true;
      }
      fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    }
    case CID_UNRAVEL: {
      std::vector<uint8_t> re;
      if (!unravel_encode(cur.data(), cur.size(), re)) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      if (rec.method == METH_DIRECT) {
        out = std::move(re);
        return true;
      }
      if (rec.method == METH_PATCH) {
        if (ext.size() < 4) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        uint32_t orig_len = ld32(ext.data());
        if (!apply_zstd_patch(ext.data() + 4, ext.size() - 4, re.data(), re.size(), orig_len, out))
          fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        return true;
      }
      fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    }
    default:
      fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  }
}

// ============================================================================
// Buffer-level codec entry points (for _PrecompFuncs Compress/Decompress)
// ============================================================================
namespace {
bool codec_compress_with_spec(const StageSpec& spec, const uint8_t* in, size_t in_len,
                              std::vector<uint8_t>& out, const std::vector<uint8_t>* dict_override,
                              const Options& opt, OodleLib* oodle) {
  out.clear();
  if (spec.codec == CID_DEFLATE) {
    uint32_t method = spec.param1 ? spec.param1 : 5u;
    std::vector<uint8_t> raw;
    if (method >= 18 && method <= 29 && method != 23) method = 23;
    if (!deflate_compress_method(method, in, in_len, raw)) {
      // fallback to zlib raw level 6
      if (!deflate_compress_method(5, in, in_len, raw)) return false;
    }
    uint8_t wrap = spec.flags & 3;
    if (wrap == WRAP_RAW) {
      out = std::move(raw);
      return true;
    }
    if (wrap == WRAP_ZLIB) {
      out.push_back(0x78);
      out.push_back(spec.param1 >= 9 && spec.param1 <= 17 ? 0xDA : 0x9C);
      if (spec.param1 == 0) out[1] = 0x01;
      else if (spec.param1 >= 1 && spec.param1 <= 8) {
        // derive FLG from zlib's own header convention (FCHECK) for the level
        static const uint8_t hdr[10][2] = {{0,0},{0x78,0x01},{0x78,0x5E},{0x78,0x9C},{0x78,0xDA},
                                           {0x78,0x9C},{0x78,0xDA},{0x78,0x9C},{0x78,0xDA},{0x78,0xDA}};
        int lv = (int)method + 1;
        if (lv >= 1 && lv <= 9) { out[0] = hdr[lv][0]; out[1] = hdr[lv][1]; }
      } else if (method >= 9 && method <= 17) {
        int lv = (int)method - 8;
        // zlib header for memLevel 9 generated by zlib itself below (recompress with wrapper)
        std::vector<uint8_t> zraw;
        if (!deflate_compress_method(method, in, in_len, zraw)) return false;
        out.clear();
        out.push_back(0x78);
        out.push_back(lv >= 9 ? 0xDA : (lv >= 6 ? 0x9C : (lv >= 2 ? 0x5E : 0x01)));
        out.insert(out.end(), zraw.begin(), zraw.end());
        uint32_t ad = adler32_calc(in, in_len);
        out.push_back((uint8_t)(ad >> 24)); out.push_back((uint8_t)(ad >> 16));
        out.push_back((uint8_t)(ad >> 8)); out.push_back((uint8_t)ad);
        return true;
      }
      out.insert(out.end(), raw.begin(), raw.end());
      uint32_t ad = adler32_calc(in, in_len);
      out.push_back((uint8_t)(ad >> 24)); out.push_back((uint8_t)(ad >> 16));
      out.push_back((uint8_t)(ad >> 8)); out.push_back((uint8_t)ad);
      return true;
    }
    if (wrap == WRAP_GZIP) {
      static const uint8_t gh[10] = {0x1f, 0x8b, 0x08, 0, 0, 0, 0, 0, 0, 3};
      out.insert(out.end(), gh, gh + 10);
      out.insert(out.end(), raw.begin(), raw.end());
      append_le32(out, crc32_calc(in, in_len, 0));
      append_le32(out, (uint32_t)in_len);
      return true;
    }
    return false;
  }
  if (spec.codec == CID_LZ4B) {
    return lz4_compress_block_level(in, in_len, (int)spec.param1, out);
  }
  if (spec.codec == CID_LZ4F) {
    Lz4fHeader h;
    if (spec.param2) lz4f_unpack_prefs(spec.param2, h);
    else {
      h.blockSizeId = 4; h.blockIndependent = false; h.contentChecksum = false;
      h.contentSizeFlag = true; h.blockChecksum = false;
    }
    int level = (int)spec.param1;
    if (!lz4f_compress_frame_ex(in, in_len, level, h, out)) {
      h.contentSizeFlag = true;
      if (!lz4f_compress_frame_ex(in, in_len, level, h, out)) return false;
    }
    return true;
  }
  if (spec.codec == CID_ZSTD) {
    int level = spec.param1 ? (int)spec.param1 : 3;
    const uint8_t* d = spec.dict.empty() ? (dict_override && !dict_override->empty() ? dict_override->data() : nullptr) : spec.dict.data();
    size_t dl = spec.dict.empty() ? (dict_override ? dict_override->size() : 0) : spec.dict.size();
    return zstd_compress_ex(in, in_len, level, false, true, d, dl, out);
  }
  if (spec.codec == CID_LZO1X) {
    return lzo_compress_block(in, in_len, out);
  }
  if (spec.codec == CID_GDEFLATE) {
    return gdeflate_stream_encode(in, in_len, spec.param1 ? (int)spec.param1 : 6, out);
  }
  if (spec.codec == CID_UNRAVEL) {
    return unravel_encode(in, in_len, out);
  }
  if (spec.codec == CID_OODLE) {
    if (!oodle || !oodle->loaded()) return false;
    int level, crc, tradeoff, dict_kb;
    unpack_oodle_params(spec.param2, level, crc, tradeoff, dict_kb);
    int cid = (int)spec.param1;
    return oodle->compress(cid, level, in, in_len, out, crc, tradeoff, dict_kb);
  }
  (void)opt;
  return false;
}
} // namespace

bool codec_compress_buffer(const std::string& codec_str, const uint8_t* in, size_t in_len,
                           uint8_t* out, size_t out_cap, size_t& out_len, const uint8_t* dict,
                           size_t dict_len, const Options& opt, OodleLib* oodle) {
  out_len = 0;
  StageSpec spec;
  std::vector<uint8_t> dict_vec;
  if (dict && dict_len) dict_vec.assign(dict, dict + dict_len);
  if (!parse_stage_string(codec_str, spec, opt, dict_vec.empty() ? nullptr : &dict_vec, nullptr))
    return false;
  if (!dict_vec.empty()) spec.dict = dict_vec;
  std::vector<uint8_t> res;
  if (!codec_compress_with_spec(spec, in, in_len, res, &dict_vec, opt, oodle)) return false;
  if (res.size() > out_cap) return false;
  if (out) memcpy(out, res.data(), res.size());
  out_len = res.size();
  return true;
}

bool codec_decompress_buffer(const std::string& codec_str, const uint8_t* in, size_t in_len,
                             uint8_t* out, size_t out_cap, size_t& out_len, const uint8_t* dict,
                             size_t dict_len, const Options& opt, OodleLib* oodle) {
  out_len = 0;
  StageSpec spec;
  std::vector<uint8_t> dict_vec;
  if (dict && dict_len) dict_vec.assign(dict, dict + dict_len);
  if (!parse_stage_string(codec_str, spec, opt, dict_vec.empty() ? nullptr : &dict_vec, nullptr))
    return false;
  if (!dict_vec.empty()) spec.dict = dict_vec;
  if (spec.new_size_hint < 0) spec.new_size_hint = (int64_t)out_cap;
  size_t consumed = 0;
  std::vector<uint8_t> res;
  if (!stage_decode(spec, in, in_len, consumed, res, opt, oodle)) return false;
  if (res.size() > out_cap) return false;
  if (out) memcpy(out, res.data(), res.size());
  out_len = res.size();
  return true;
}

} // namespace xtool
