// nest_decode.hpp - safe recipe evaluator / 3-stream decoder for cls-nest.
#ifndef NEST_DECODE_HPP
#define NEST_DECODE_HPP

#ifndef ZSTD_STATIC_LINKING_ONLY
#define ZSTD_STATIC_LINKING_ONLY
#endif
#include <zstd.h>

#include <algorithm>
#include <new>
#include <vector>

#include "nest_brunsli.hpp"
#include "nest_common.hpp"
#include "nest_filters.hpp"
#include "preflate.h"

namespace nest {

struct DecCtx {
  const uint8_t* s[3] = {nullptr, nullptr, nullptr};
  uint64_t slen[3] = {0, 0, 0};
  const uint8_t* rec = nullptr;
  uint64_t rlen = 0;
  uint64_t rpos = 0;
  uint64_t budget = 0;
  uint64_t expanded = 0;
  uint64_t nodes = 0;
};

static inline bool dec_add_exp(DecCtx& c, uint64_t n) {
  if (c.expanded > c.budget || n > c.budget - c.expanded) return false;
  c.expanded += n;
  return true;
}

static bool eval_node(DecCtx& c, int depth, uint64_t out_cap, Bytes& out) {
  if (depth > kMaxRecipeDepth) return false;
  if (++c.nodes > kMaxRecipeNodes) return false;
  if (c.rpos >= c.rlen) return false;
  uint8_t tag = c.rec[c.rpos++];
  switch (tag) {
    case kTagEmpty:
      out.clear();
      return true;

    case kTagRef: {
      if (c.rlen - c.rpos < 9) return false;
      uint8_t sid = c.rec[c.rpos];
      uint32_t off = ld32(c.rec + c.rpos + 1);
      uint32_t len = ld32(c.rec + c.rpos + 5);
      c.rpos += 9;
      if (sid > 2) return false;
      if ((uint64_t)off + (uint64_t)len > c.slen[sid]) return false;
      if ((uint64_t)len > out_cap) return false;
      out.assign(c.s[sid] + off, c.s[sid] + off + len);
      return true;
    }

    case kTagConcat: {
      if (c.rlen - c.rpos < 4) return false;
      uint32_t n = ld32(c.rec + c.rpos);
      c.rpos += 4;
      if (n > kMaxConcatChildren) return false;
      if ((uint64_t)n > c.rlen - c.rpos) return false;
      out.clear();
      for (uint32_t i = 0; i < n; i++) {
        if ((uint64_t)out.size() > out_cap) return false;
        uint64_t rem = out_cap - (uint64_t)out.size();
        Bytes child;
        if (!eval_node(c, depth + 1, rem, child)) return false;
        if ((uint64_t)child.size() > rem) return false;
        if (!dec_add_exp(c, (uint64_t)child.size())) return false;
        out.insert(out.end(), child.begin(), child.end());
      }
      return true;
    }

    case kTagDeflate: {
      Bytes plain, diff;
      if (!eval_node(c, depth + 1, c.budget, plain)) return false;
      if (!eval_node(c, depth + 1, c.budget, diff)) return false;
      if (!dec_add_exp(c, plain.size())) return false;
      Bytes raw;
      if (!preflate_reencode(raw, diff, plain)) return false;
      if ((uint64_t)raw.size() > out_cap) return false;
      out = std::move(raw);
      return true;
    }

    case kTagPngIdat: {
      if (c.rlen - c.rpos < 4) return false;
      uint32_t n = ld32(c.rec + c.rpos);
      c.rpos += 4;
      if (n == 0 || n > 1000000u) return false;
      uint64_t need = (uint64_t)n * 4ULL + 6ULL;
      if (c.rlen - c.rpos < need) return false;
      std::vector<uint32_t> sizes(n);
      uint64_t sum = 0;
      for (uint32_t i = 0; i < n; i++) {
        sizes[i] = ld32(c.rec + c.rpos);
        c.rpos += 4;
        sum += sizes[i];
        if (sum > c.budget) return false;
      }
      uint8_t hdr[2];
      hdr[0] = c.rec[c.rpos];
      hdr[1] = c.rec[c.rpos + 1];
      c.rpos += 2;
      uint8_t adler[4];
      for (int i = 0; i < 4; i++) adler[i] = c.rec[c.rpos + (uint64_t)i];
      c.rpos += 4;
      Bytes rawdef;
      if (!eval_node(c, depth + 1, c.budget, rawdef)) return false;
      uint64_t total = 2ULL + (uint64_t)rawdef.size() + 4ULL;
      if (sum != total) return false;
      if (total > c.budget) return false;
      Bytes zlibb;
      zlibb.reserve((size_t)total);
      zlibb.push_back(hdr[0]);
      zlibb.push_back(hdr[1]);
      zlibb.insert(zlibb.end(), rawdef.begin(), rawdef.end());
      for (int i = 0; i < 4; i++) zlibb.push_back(adler[i]);
      out.clear();
      size_t zp = 0;
      for (uint32_t i = 0; i < n; i++) {
        uint32_t l = sizes[i];
        if ((uint64_t)zp + l > zlibb.size()) return false;
        uint64_t add = 12ULL + l;
        if ((uint64_t)out.size() + add > out_cap) return false;
        uint8_t lb[4];
        st32be(lb, l);
        out.insert(out.end(), lb, lb + 4);
        out.insert(out.end(), (const uint8_t*)"IDAT",
                   (const uint8_t*)"IDAT" + 4);
        if (l > 0)
          out.insert(out.end(), zlibb.data() + zp, zlibb.data() + zp + l);
        uint32_t crc = crc32_update(0u, (const uint8_t*)"IDAT", 4);
        if (l > 0) crc = crc32_update(crc, zlibb.data() + zp, l);
        uint8_t cb[4];
        st32be(cb, crc);
        out.insert(out.end(), cb, cb + 4);
        zp += l;
      }
      return zp == zlibb.size();
    }

    case kTagBrunsli: {
      if (c.rlen - c.rpos < 1) return false;
      uint8_t fl = c.rec[c.rpos++];
      if (fl > 1) return false;
      Bytes coded;
      if (!eval_node(c, depth + 1, c.budget, coded)) return false;
      Bytes jpg;
      if (!brunsli_decode_vec(coded.data(), coded.size(), fl != 0, jpg))
        return false;
      if (!dec_add_exp(c, jpg.size())) return false;
      if ((uint64_t)jpg.size() > out_cap) return false;
      out = std::move(jpg);
      return true;
    }

    case kTagZstd: {
      if (c.rlen - c.rpos < 2) return false;
      uint8_t flags = c.rec[c.rpos++];
      uint8_t level = c.rec[c.rpos++];
      if ((flags & ~3u) != 0 || level < 1 || level > 22) return false;
      Bytes plain;
      if (!eval_node(c, depth + 1, c.budget, plain)) return false;
      if (!dec_add_exp(c, plain.size())) return false;
      ZSTD_CCtx* cctx = ZSTD_createCCtx();
      if (!cctx) return false;
      bool ok = false;
      do {
        if (ZSTD_isError(
                ZSTD_CCtx_reset(cctx, ZSTD_reset_session_and_parameters)))
          break;
        if (ZSTD_isError(
                ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, level)))
          break;
        if (ZSTD_isError(ZSTD_CCtx_setParameter(
                cctx, ZSTD_c_checksumFlag, flags & 1)))
          break;
        if (ZSTD_isError(ZSTD_CCtx_setParameter(
                cctx, ZSTD_c_contentSizeFlag, (flags >> 1) & 1)))
          break;
        size_t cap = ZSTD_compressBound(plain.size());
        if (cap == 0) cap = 64;
        Bytes tmp(cap);
        const void* src =
            plain.empty() ? (const void*)"" : (const void*)plain.data();
        size_t got =
            ZSTD_compress2(cctx, tmp.data(), tmp.size(), src, plain.size());
        if (ZSTD_isError(got)) break;
        if ((uint64_t)got > out_cap) break;
        tmp.resize(got);
        out = std::move(tmp);
        ok = true;
      } while (false);
      ZSTD_freeCCtx(cctx);
      return ok;
    }

    case kTagBase85: {
      if (c.rlen - c.rpos < 3) return false;
      uint8_t flags = c.rec[c.rpos++];
      uint16_t wrap = ld16(c.rec + c.rpos);
      c.rpos += 2;
      Bytes raw;
      if (!eval_node(c, depth + 1, c.budget, raw)) return false;
      if (!dec_add_exp(c, raw.size())) return false;
      Bytes enc;
      if (!ascii85_encode_exact(raw.data(), raw.size(), flags, wrap, enc))
        return false;
      if ((uint64_t)enc.size() > out_cap) return false;
      out = std::move(enc);
      return true;
    }

    case kTagLzw: {
      if (c.rlen - c.rpos < 1) return false;
      uint8_t flags = c.rec[c.rpos++];
      Bytes plain;
      if (!eval_node(c, depth + 1, c.budget, plain)) return false;
      if (!dec_add_exp(c, plain.size())) return false;
      Bytes enc;
      if (!lzw_z_encode(plain.data(), plain.size(), flags, enc)) return false;
      if ((uint64_t)enc.size() > out_cap) return false;
      out = std::move(enc);
      return true;
    }

    case kTagPcxRle: {
      if (c.rlen - c.rpos < 4) return false;
      uint32_t row_bytes = ld32(c.rec + c.rpos);
      c.rpos += 4;
      Bytes hdr, plain, tail;
      if (!eval_node(c, depth + 1, c.budget, hdr)) return false;
      if (!eval_node(c, depth + 1, c.budget, plain)) return false;
      if (!eval_node(c, depth + 1, c.budget, tail)) return false;
      if (hdr.size() != 128u || row_bytes == 0u ||
          (plain.size() % row_bytes) != 0u)
        return false;
      if (!dec_add_exp(c, plain.size())) return false;
      Bytes rle;
      pcx_rle_encode(plain.data(), plain.size(), row_bytes, rle);
      if ((uint64_t)hdr.size() + rle.size() + tail.size() > out_cap)
        return false;
      out.clear();
      out.reserve(hdr.size() + rle.size() + tail.size());
      out.insert(out.end(), hdr.begin(), hdr.end());
      out.insert(out.end(), rle.begin(), rle.end());
      out.insert(out.end(), tail.begin(), tail.end());
      return true;
    }

    case kTagEol: {
      Bytes meta, lf;
      if (!eval_node(c, depth + 1, c.budget, meta)) return false;
      if (!eval_node(c, depth + 1, c.budget, lf)) return false;
      if (!dec_add_exp(c, lf.size())) return false;
      return eol_restore_lf_to_crlf(lf.data(), lf.size(), meta.data(),
                                    meta.size(), out_cap, out);
    }

    case kTagSwap16: {
      Bytes inner;
      if (!eval_node(c, depth + 1, out_cap, inner)) return false;
      swap16_bytes(inner.data(), inner.size(), out);
      return true;
    }

    default:
      return false;
  }
}

static bool decode_nest_payload(const uint8_t* pay, size_t pay_len,
                                uint32_t expect_raw_len, Bytes& out) {
  out.clear();
  if (!pay || pay_len < 16) return false;
  uint32_t dlen = ld32(pay);
  uint32_t mlen = ld32(pay + 4);
  uint32_t clen = ld32(pay + 8);
  uint32_t rlen = ld32(pay + 12);
  if ((uint64_t)16 + dlen + mlen + clen + rlen != (uint64_t)pay_len)
    return false;
  if (rlen == 0 || rlen > kMaxRecipe) return false;
  if (expect_raw_len > kMaxChunkSize) return false;
  DecCtx c;
  c.s[0] = pay + 16;
  c.slen[0] = dlen;
  c.s[1] = pay + 16 + dlen;
  c.slen[1] = mlen;
  c.s[2] = pay + 16 + dlen + mlen;
  c.slen[2] = clen;
  c.rec = pay + 16 + (uint64_t)dlen + mlen + clen;
  c.rlen = rlen;
  c.rpos = 0;
  c.budget = decode_budget(expect_raw_len);
  c.expanded = 0;
  c.nodes = 0;
  Bytes result;
  if (!eval_node(c, 0, expect_raw_len, result)) return false;
  if (c.rpos != c.rlen) return false;
  if (result.size() != expect_raw_len) return false;
  out = std::move(result);
  return true;
}

}  // namespace nest

#endif  // NEST_DECODE_HPP
