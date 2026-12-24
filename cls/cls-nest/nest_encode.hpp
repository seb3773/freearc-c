// nest_encode.hpp - recursive lossless parse/transform encoder for cls-nest.
#ifndef NEST_ENCODE_HPP
#define NEST_ENCODE_HPP

#ifndef ZSTD_STATIC_LINKING_ONLY
#define ZSTD_STATIC_LINKING_ONLY
#endif
#include <zstd.h>

#include <algorithm>
#include <new>
#include <vector>

#include "nest_brunsli.hpp"
#include "nest_common.hpp"
#include "nest_deflate.hpp"
#include "nest_filters.hpp"
#include "preflate.h"

namespace nest {

struct EncCtx {
  explicit EncCtx(const NestOpts& o) : opts(o) {}
  const NestOpts& opts;
  Bytes st[3];  // 0 = data, 1 = meta, 2 = coded (flat mode uses st[0] only)
  uint64_t expanded = 0;
  uint64_t budget = 0;
  bool transformed = false;

  struct Snap {
    size_t s0, s1, s2;
    uint64_t exp;
    bool tr;
  };

  Snap save() const {
    Snap sn;
    sn.s0 = st[0].size();
    sn.s1 = st[1].size();
    sn.s2 = st[2].size();
    sn.exp = expanded;
    sn.tr = transformed;
    return sn;
  }

  void restore(const Snap& sn) {
    st[0].resize(sn.s0);
    st[1].resize(sn.s1);
    st[2].resize(sn.s2);
    expanded = sn.exp;
    transformed = sn.tr;
  }

  uint64_t remaining_budget() const {
    return expanded <= budget ? budget - expanded : 0;
  }

  bool add_expanded(uint64_t n) {
    if (expanded > budget || n > budget - expanded) return false;
    expanded += n;
    return true;
  }

  bool append_stream(int sid, const uint8_t* p, size_t n, RefInfo* out) {
    if (n > 0xFFFFFFFFu) return false;
    int target = opts.flat ? 0 : sid;
    Bytes& v = st[target];
    if (v.size() > 0xFFFFFFFFu) return false;
    if ((uint64_t)v.size() + (uint64_t)n > (uint64_t)kMaxPayload) return false;
    uint32_t off = (uint32_t)v.size();
    if (n > 0) v.insert(v.end(), p, p + n);
    if (out) {
      out->sid = (uint8_t)target;
      out->off = off;
      out->len = (uint32_t)n;
    }
    return true;
  }

  bool emit_ref(int sid, const uint8_t* p, size_t n, Bytes& node) {
    if (n == 0) {
      node = mk_empty_node();
      return true;
    }
    RefInfo r;
    if (!append_stream(sid, p, n, &r)) return false;
    node = mk_ref_node(r.sid, r.off, r.len);
    return true;
  }
};

static bool encode_region(EncCtx& c, const uint8_t* p, size_t n, int depth,
                          Bytes& recipe);

static inline bool is_candidate_byte(uint8_t b) {
  switch (b) {
    case 'P':
    case 0x1F:
    case 0x89:
    case 0x28:
    case 0xFF:
    case 'u':
    case '<':
    case 0x0A:
      return true;
    default:
      return false;
  }
}

static inline bool is_zero_block(const uint8_t* p, size_t n) {
  for (size_t i = 0; i < n; i++)
    if (p[i] != 0) return false;
  return true;
}

static inline bool zlib_header_ok(uint8_t cmf, uint8_t flg) {
  if ((cmf & 0x0Fu) != 8u) return false;
  if ((cmf >> 4) > 7u) return false;
  if (((((uint32_t)cmf << 8) | (uint32_t)flg) % 31u) != 0u) return false;
  if (flg & 0x20u) return false;  // FDICT unsupported
  return true;
}

/* ---- JPEG leaf transform (Brunsli -> coded stream) --------------------- */
static bool try_jpeg(EncCtx& c, const uint8_t* p, size_t n, int depth,
                     size_t& span, Bytes& recipe) {
  if (!c.opts.jpeg || depth >= c.opts.depth) return false;
  size_t jlen = 0;
  if (scan_jpeg_bounds(p, n, &jlen) != kJpegFound) return false;
  if (jlen < 64 || jlen > n) return false;
  bool use_brotli = c.opts.brotli != 0;
  Bytes brn;
  if (!brunsli_encode_vec(p, jlen, use_brotli, brn)) return false;
  if (c.opts.verify) {
    Bytes back;
    if (!brunsli_decode_vec(brn.data(), brn.size(), use_brotli, back))
      return false;
    if (back.size() != jlen || memcmp(back.data(), p, jlen) != 0) return false;
  }
  if (!c.add_expanded(jlen)) return false;
  Bytes cref;
  if (!c.emit_ref(2, brn.data(), brn.size(), cref)) return false;
  recipe.clear();
  recipe.reserve(2 + cref.size());
  recipe.push_back(kTagBrunsli);
  recipe.push_back(use_brotli ? (uint8_t)1 : (uint8_t)0);
  recipe.insert(recipe.end(), cref.begin(), cref.end());
  c.transformed = true;
  span = jlen;
  return true;
}

/* ---- ZIP local-file-header stream -------------------------------------- */
static bool try_zip(EncCtx& c, const uint8_t* p, size_t n, int depth,
                    size_t& span, Bytes& recipe) {
  if (!c.opts.zip || depth >= c.opts.depth) return false;
  if (n < 30 || memcmp(p, "PK\x03\x04", 4) != 0) return false;
  std::vector<Bytes> parts;
  size_t pos = 0;
  size_t entries = 0;
  while (pos + 4 <= n && memcmp(p + pos, "PK\x03\x04", 4) == 0) {
    if (pos + 30 > n) return false;
    uint16_t flags = ld16(p + pos + 6);
    uint16_t method = ld16(p + pos + 8);
    uint32_t csize = ld32(p + pos + 18);
    uint32_t usize = ld32(p + pos + 22);
    uint16_t nlen = ld16(p + pos + 26);
    uint16_t elen = ld16(p + pos + 28);
    if (flags & 0x0009u) return false;  // encrypted or data descriptor
    if (csize == 0xFFFFFFFFu || usize == 0xFFFFFFFFu) return false;
    uint64_t data_off = (uint64_t)pos + 30u + (uint64_t)nlen + (uint64_t)elen;
    if (data_off > (uint64_t)n) return false;
    if ((uint64_t)csize > (uint64_t)n - data_off) return false;
    Bytes href;
    if (!c.emit_ref(1, p + pos, (size_t)data_off - pos, href)) return false;
    parts.push_back(std::move(href));
    const uint8_t* data = p + (size_t)data_off;
    if (method == 0) {
      if (csize != usize) return false;
      Bytes child;
      if (!encode_region(c, data, (size_t)csize, depth + 1, child))
        return false;
      parts.push_back(std::move(child));
    } else if (method == 8) {
      if (csize == 0) return false;
      size_t consumed = 0;
      uint64_t out_len = 0;
      if (!deflate_scan(data, csize, c.remaining_budget(), &consumed, &out_len))
        return false;
      if (consumed != csize) return false;
      if (!c.add_expanded(out_len)) return false;
      Bytes comp(data, data + csize), unpacked, diff, check;
      if (!preflate_decode(unpacked, diff, comp)) return false;
      if (unpacked.size() != out_len) return false;
      if (!preflate_reencode(check, diff, unpacked) || check.size() != csize ||
          memcmp(check.data(), data, csize) != 0)
        return false;
      Bytes diff_ref;
      if (!c.emit_ref(1, diff.data(), diff.size(), diff_ref)) return false;
      Bytes plain_child;
      if (!encode_region(c, unpacked.data(), unpacked.size(), depth + 1,
                         plain_child))
        return false;
      Bytes node;
      node.reserve(1 + plain_child.size() + diff_ref.size());
      node.push_back(kTagDeflate);
      node.insert(node.end(), plain_child.begin(), plain_child.end());
      node.insert(node.end(), diff_ref.begin(), diff_ref.end());
      parts.push_back(std::move(node));
    } else {
      return false;
    }
    pos = (size_t)(data_off + csize);
    entries++;
  }
  if (entries == 0) return false;
  size_t cd_start = pos;
  size_t cpos = pos;
  bool saw_eocd = false;
  while (cpos + 4 <= n && memcmp(p + cpos, "PK\x01\x02", 4) == 0) {
    if (cpos + 46 > n) break;
    uint16_t nl = ld16(p + cpos + 28);
    uint16_t el = ld16(p + cpos + 30);
    uint16_t cl = ld16(p + cpos + 32);
    uint64_t total = 46ULL + (uint64_t)nl + (uint64_t)el + (uint64_t)cl;
    if (total > (uint64_t)n - cpos) break;
    cpos += (size_t)total;
  }
  if (cpos + 22 <= n && memcmp(p + cpos, "PK\x05\x06", 4) == 0) {
    uint16_t cl = ld16(p + cpos + 20);
    uint64_t total = 22ULL + (uint64_t)cl;
    if (total <= (uint64_t)n - cpos) {
      cpos += (size_t)total;
      saw_eocd = true;
    }
  }
  if (saw_eocd) {
    Bytes cd_ref;
    if (!c.emit_ref(1, p + cd_start, cpos - cd_start, cd_ref)) return false;
    parts.push_back(std::move(cd_ref));
    pos = cpos;
  }
  recipe = mk_concat(std::move(parts));
  c.transformed = true;
  span = pos;
  return true;
}

/* ---- GZIP (RFC 1952), concatenated members ----------------------------- */
static bool try_gzip(EncCtx& c, const uint8_t* p, size_t n, int depth,
                     size_t& span, Bytes& recipe) {
  if (!c.opts.gz || depth >= c.opts.depth) return false;
  if (n < 18 || p[0] != 0x1F || p[1] != 0x8B || p[2] != 8) return false;
  std::vector<Bytes> parts;
  size_t start = 0;
  int members = 0;
  while (start + 18 <= n && p[start] == 0x1F && p[start + 1] == 0x8B &&
         p[start + 2] == 8) {
    EncCtx::Snap sn = c.save();
    size_t save_parts = parts.size();
    bool ok = false;
    size_t mspan = 0;
    Bytes node;
    do {
      const uint8_t* m = p + start;
      size_t avail = n - start;
      uint8_t flg = m[3];
      if (flg & 0xE0u) break;
      size_t hpos = 10;
      bool hdr_ok = true;
      if (flg & 0x04u) {
        if (hpos + 2 > avail) {
          hdr_ok = false;
        } else {
          uint16_t xlen = ld16(m + hpos);
          hpos += 2;
          if ((uint64_t)hpos + xlen > avail)
            hdr_ok = false;
          else
            hpos += xlen;
        }
      }
      if (hdr_ok && (flg & 0x08u)) {
        const void* z = memchr(m + hpos, 0, avail - hpos);
        if (!z)
          hdr_ok = false;
        else
          hpos = (size_t)((const uint8_t*)z - m) + 1;
      }
      if (hdr_ok && (flg & 0x10u)) {
        const void* z = memchr(m + hpos, 0, avail - hpos);
        if (!z)
          hdr_ok = false;
        else
          hpos = (size_t)((const uint8_t*)z - m) + 1;
      }
      if (hdr_ok && (flg & 0x02u)) {
        if (hpos + 2 > avail)
          hdr_ok = false;
        else
          hpos += 2;
      }
      if (!hdr_ok) break;
      size_t consumed = 0;
      uint64_t out_len = 0;
      if (!deflate_scan(m + hpos, avail - hpos, c.remaining_budget(),
                        &consumed, &out_len))
        break;
      if (consumed == 0 || hpos + consumed + 8 > avail) break;
      uint32_t tcrc = ld32(m + hpos + consumed);
      uint32_t isize = ld32(m + hpos + consumed + 4);
      if (isize != (uint32_t)(out_len & 0xFFFFFFFFu)) break;
      if (!c.add_expanded(out_len)) break;
      Bytes comp(m + hpos, m + hpos + consumed), unpacked, diff, check;
      if (!preflate_decode(unpacked, diff, comp)) break;
      if (unpacked.size() != out_len) break;
      if (!preflate_reencode(check, diff, unpacked) ||
          check.size() != consumed ||
          memcmp(check.data(), m + hpos, consumed) != 0)
        break;
      if (crc32_update(0u, unpacked.data(), unpacked.size()) != tcrc) break;
      Bytes hdr_ref, diff_ref, trl_ref;
      if (!c.emit_ref(1, m, hpos, hdr_ref)) break;
      if (!c.emit_ref(1, diff.data(), diff.size(), diff_ref)) break;
      Bytes plain_child;
      if (!encode_region(c, unpacked.data(), unpacked.size(), depth + 1,
                         plain_child))
        break;
      if (!c.emit_ref(1, m + hpos + consumed, 8, trl_ref)) break;
      node.clear();
      node.reserve(1 + 4 + hdr_ref.size() + 1 + plain_child.size() +
                   diff_ref.size() + trl_ref.size());
      node.push_back(kTagConcat);
      append_u32(node, 3);
      node.insert(node.end(), hdr_ref.begin(), hdr_ref.end());
      node.push_back(kTagDeflate);
      node.insert(node.end(), plain_child.begin(), plain_child.end());
      node.insert(node.end(), diff_ref.begin(), diff_ref.end());
      node.insert(node.end(), trl_ref.begin(), trl_ref.end());
      mspan = hpos + consumed + 8;
      ok = true;
    } while (false);
    if (!ok) {
      c.restore(sn);
      parts.resize(save_parts);
      break;
    }
    parts.push_back(std::move(node));
    start += mspan;
    members++;
  }
  if (members == 0) return false;
  recipe = mk_concat(std::move(parts));
  c.transformed = true;
  span = start;
  return true;
}

/* ---- TAR (POSIX ustar / GNU header scan) ------------------------------- */
static bool parse_octal(const uint8_t* p, size_t len, uint64_t* out) {
  size_t i = 0;
  while (i < len && (p[i] == ' ' || p[i] == 0)) i++;
  uint64_t v = 0;
  size_t digits = 0;
  while (i < len && p[i] >= '0' && p[i] <= '7') {
    if (v > (UINT64_MAX >> 3)) return false;
    v = (v << 3) | (uint64_t)(p[i] - '0');
    i++;
    digits++;
  }
  if (digits == 0) return false;
  while (i < len && (p[i] == ' ' || p[i] == 0)) i++;
  if (i != len) return false;
  *out = v;
  return true;
}

static inline bool tar_header_quick(const uint8_t* h) {
  if (h[0] == 0) return false;
  if (memcmp(h + 257, "ustar", 5) != 0) return false;
  uint8_t tf = h[156];
  if (!(tf == 0 || tf == '0' || (tf >= '1' && tf <= '7') || tf == 'x' ||
        tf == 'g' || tf == 'L' || tf == 'K' || tf == 'S'))
    return false;
  uint8_t sc = h[124];
  if (!(sc == ' ' || (sc >= '0' && sc <= '7'))) return false;
  uint8_t cc = h[148];
  if (!(cc == ' ' || (cc >= '0' && cc <= '7'))) return false;
  return true;
}

static bool tar_header_ok(const uint8_t* h, uint64_t* size_out) {
  if (!tar_header_quick(h)) return false;
  uint64_t cksum = 0, size = 0;
  if (!parse_octal(h + 148, 8, &cksum)) return false;
  if (!parse_octal(h + 124, 12, &size)) return false;
  if (size > (1ULL << 40)) return false;
  uint64_t usum = 0;
  int64_t ssum = 0;
  for (int i = 0; i < 512; i++) {
    uint8_t b = (i >= 148 && i < 156) ? (uint8_t)' ' : h[i];
    usum += b;
    ssum += (int8_t)b;
  }
  if (cksum != usum && (ssum >= 0 && (int64_t)cksum != ssum)) return false;
  *size_out = size;
  return true;
}

static bool try_tar(EncCtx& c, const uint8_t* p, size_t n, int depth,
                    size_t& span, Bytes& recipe) {
  if (!c.opts.tar || depth >= c.opts.depth) return false;
  if (n < 512) return false;
  uint64_t size0 = 0;
  if (!tar_header_ok(p, &size0)) return false;
  std::vector<Bytes> parts;
  size_t cursor = 0;
  size_t entries = 0;
  while (cursor + 512 <= n) {
    const uint8_t* h = p + cursor;
    if (is_zero_block(h, 512)) {
      if (entries == 0) return false;
      size_t zstart = cursor;
      while (cursor + 512 <= n && is_zero_block(p + cursor, 512))
        cursor += 512;
      Bytes zref;
      if (!c.emit_ref(1, p + zstart, cursor - zstart, zref)) return false;
      parts.push_back(std::move(zref));
      break;
    }
    uint64_t fsize = 0;
    if (!tar_header_ok(h, &fsize)) {
      if (entries == 0) return false;
      break;
    }
    uint64_t padded = (fsize + 511ULL) & ~511ULL;
    if (fsize > (uint64_t)n || padded > (uint64_t)n - cursor - 512ULL) {
      if (entries == 0) return false;
      break;
    }
    Bytes href;
    if (!c.emit_ref(1, h, 512, href)) return false;
    parts.push_back(std::move(href));
    size_t data_off = cursor + 512;
    if (fsize > 0) {
      Bytes child;
      if (!encode_region(c, p + data_off, (size_t)fsize, depth + 1, child))
        return false;
      parts.push_back(std::move(child));
    }
    size_t pad_len = (size_t)(padded - fsize);
    if (pad_len > 0) {
      Bytes pref;
      if (!c.emit_ref(1, p + data_off + (size_t)fsize, pad_len, pref))
        return false;
      parts.push_back(std::move(pref));
    }
    cursor = data_off + (size_t)padded;
    entries++;
  }
  if (entries == 0) return false;
  recipe = mk_concat(std::move(parts));
  c.transformed = true;
  span = cursor;
  return true;
}

/* ---- PNG IDAT unfolding ------------------------------------------------ */
static bool try_png(EncCtx& c, const uint8_t* p, size_t n, int depth,
                    size_t& span, Bytes& recipe) {
  if (!c.opts.png || depth >= c.opts.depth) return false;
  static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  if (n < 8 + 12 + 12 + 12 || memcmp(p, sig, 8) != 0) return false;
  size_t pos = 8;
  size_t meta_run = 0;
  bool saw_ihdr = false, saw_iend = false, saw_idat = false;
  std::vector<Bytes> parts;
  while (pos + 12 <= n) {
    uint32_t clen = ld32be(p + pos);
    if (clen > 0x7FFFFFFFu || (uint64_t)pos + 12ULL + clen > (uint64_t)n)
      return false;
    const uint8_t* type = p + pos + 4;
    const uint8_t* data = p + pos + 8;
    uint32_t stored_crc = ld32be(p + pos + 8 + clen);
    uint32_t calc = crc32_update(0u, type, 4);
    calc = crc32_update(calc, data, clen);
    if (calc != stored_crc) return false;
    if (pos == 8) {
      if (memcmp(type, "IHDR", 4) != 0 || clen != 13) return false;
      saw_ihdr = true;
    }
    if (memcmp(type, "IDAT", 4) == 0) {
      if (!saw_ihdr) return false;
      size_t run_start = pos;
      std::vector<uint32_t> sizes;
      Bytes zdata;
      size_t q = pos;
      for (;;) {
        if (q + 12 > n) return false;
        uint32_t l2 = ld32be(p + q);
        if (l2 > 0x7FFFFFFFu || (uint64_t)q + 12ULL + l2 > (uint64_t)n)
          return false;
        if (memcmp(p + q + 4, "IDAT", 4) != 0) break;
        uint32_t c2 = crc32_update(0u, p + q + 4, 4);
        c2 = crc32_update(c2, p + q + 8, l2);
        if (c2 != ld32be(p + q + 8 + l2)) return false;
        sizes.push_back(l2);
        if (l2 > 0)
          zdata.insert(zdata.end(), p + q + 8, p + q + 8 + l2);
        q += 12 + (size_t)l2;
      }
      size_t run_end = q;
      Bytes idat_node;
      bool ok = false;
      if (zdata.size() >= 6) {
        EncCtx::Snap sn = c.save();
        do {
          if (!zlib_header_ok(zdata[0], zdata[1])) break;
          size_t body_len = zdata.size() - 6;
          const uint8_t* body = zdata.data() + 2;
          size_t consumed = 0;
          uint64_t out_len = 0;
          if (!deflate_scan(body, body_len, c.remaining_budget(), &consumed,
                            &out_len))
            break;
          if (consumed != body_len) break;
          if (!c.add_expanded(out_len)) break;
          Bytes comp(body, body + body_len), unpacked, diff, check;
          if (!preflate_decode(unpacked, diff, comp)) break;
          if (unpacked.size() != out_len) break;
          if (!preflate_reencode(check, diff, unpacked) ||
              check.size() != body_len ||
              memcmp(check.data(), body, body_len) != 0)
            break;
          uint32_t want_adler = ld32be(zdata.data() + 2 + body_len);
          if (adler32_calc(unpacked.data(), unpacked.size()) != want_adler)
            break;
          Bytes plain_ref, diff_ref;
          if (!c.emit_ref(0, unpacked.data(), unpacked.size(), plain_ref))
            break;
          if (!c.emit_ref(1, diff.data(), diff.size(), diff_ref)) break;
          Bytes deflate_node;
          deflate_node.reserve(1 + plain_ref.size() + diff_ref.size());
          deflate_node.push_back(kTagDeflate);
          deflate_node.insert(deflate_node.end(), plain_ref.begin(),
                              plain_ref.end());
          deflate_node.insert(deflate_node.end(), diff_ref.begin(),
                              diff_ref.end());
          idat_node.clear();
          idat_node.push_back(kTagPngIdat);
          append_u32(idat_node, (uint32_t)sizes.size());
          for (uint32_t sz : sizes) append_u32(idat_node, sz);
          idat_node.push_back(zdata[0]);
          idat_node.push_back(zdata[1]);
          for (int i = 0; i < 4; i++)
            idat_node.push_back(zdata[2 + body_len + (size_t)i]);
          idat_node.insert(idat_node.end(), deflate_node.begin(),
                           deflate_node.end());
          ok = true;
        } while (false);
        if (!ok) c.restore(sn);
      }
      if (ok) {
        if (run_start > meta_run) {
          Bytes mref;
          if (!c.emit_ref(1, p + meta_run, run_start - meta_run, mref))
            return false;
          parts.push_back(std::move(mref));
        }
        parts.push_back(std::move(idat_node));
        meta_run = run_end;
        saw_idat = true;
      }
      pos = run_end;
      continue;
    }
    if (memcmp(type, "IEND", 4) == 0) {
      if (clen != 0) return false;
      saw_iend = true;
      pos += 12;
      break;
    }
    pos += 12 + (size_t)clen;
  }
  if (!saw_ihdr || !saw_iend || !saw_idat) return false;
  if (pos > meta_run) {
    Bytes mref;
    if (!c.emit_ref(1, p + meta_run, pos - meta_run, mref)) return false;
    parts.push_back(std::move(mref));
  }
  recipe = mk_concat(std::move(parts));
  c.transformed = true;
  span = pos;
  return true;
}

/* ---- Zstandard frames -------------------------------------------------- */
static bool zstd_decompress_bounded(const uint8_t* frame, size_t frame_size,
                                    uint64_t budget_rem, Bytes& out) {
  out.clear();
  if (frame_size == 0) return false;
  unsigned long long cs = ZSTD_getFrameContentSize(frame, frame_size);
  if (cs != ZSTD_CONTENTSIZE_UNKNOWN && cs != ZSTD_CONTENTSIZE_ERROR) {
    if (cs > budget_rem || cs > (1ULL << 31)) return false;
    out.resize((size_t)cs);
    ZSTD_DCtx* d = ZSTD_createDCtx();
    if (!d) return false;
    size_t r = ZSTD_decompressDCtx(d, out.data(), out.size(), frame, frame_size);
    ZSTD_freeDCtx(d);
    if (ZSTD_isError(r) || r != (size_t)cs) {
      out.clear();
      return false;
    }
    return true;
  }
  if (cs == ZSTD_CONTENTSIZE_ERROR) return false;
  ZSTD_DStream* ds = ZSTD_createDStream();
  if (!ds) return false;
  size_t init = ZSTD_initDStream(ds);
  if (ZSTD_isError(init)) {
    ZSTD_freeDStream(ds);
    return false;
  }
  ZSTD_inBuffer inb{frame, frame_size, 0};
  std::vector<uint8_t> tmp(256u * 1024u);
  bool ok = false;
  for (;;) {
    ZSTD_outBuffer outb{tmp.data(), tmp.size(), 0};
    size_t before = inb.pos;
    size_t ret = ZSTD_decompressStream(ds, &outb, &inb);
    if (ZSTD_isError(ret)) break;
    if (outb.pos > 0) {
      if ((uint64_t)out.size() + outb.pos > budget_rem) break;
      out.insert(out.end(), tmp.data(), tmp.data() + outb.pos);
    }
    if (ret == 0) {
      ok = (inb.pos == inb.size);
      break;
    }
    if (inb.pos == before && outb.pos == 0) break;
  }
  ZSTD_freeDStream(ds);
  if (!ok) out.clear();
  return ok;
}

static bool try_zstd(EncCtx& c, const uint8_t* p, size_t n, int depth,
                     size_t& span, Bytes& recipe) {
  if (!c.opts.zstd || depth >= c.opts.depth) return false;
  if (n < 8 || p[0] != 0x28 || p[1] != 0xB5 || p[2] != 0x2F || p[3] != 0xFD)
    return false;
  size_t fsz = ZSTD_findFrameCompressedSize(p, n);
  if (ZSTD_isError(fsz) || fsz < 8 || fsz > n) return false;
  uint8_t fhd = p[4];
  if (fhd & 0x08u) return false;
  int checksum = (fhd >> 2) & 1;
  int fcs_flag = (fhd >> 6) & 3;
  int single_seg = (fhd >> 5) & 1;
  bool has_fcs = (fcs_flag != 0) || single_seg;
  ZSTD_frameHeader fh;
  bool have_fh = (ZSTD_getFrameHeader(&fh, p, fsz) == 0);
  Bytes plain;
  if (!zstd_decompress_bounded(p, fsz, c.remaining_budget(), plain))
    return false;
  static const int levels[] = {3,  1,  6,  9,  12, 15, 19, 2,  4,  5,  7,
                               8,  10, 11, 13, 14, 16, 17, 18, 20, 21, 22};
  ZSTD_CCtx* cctx = ZSTD_createCCtx();
  if (!cctx) return false;
  size_t cap = ZSTD_compressBound(plain.size());
  if (cap == 0) cap = 64;
  Bytes tmp(cap);
  const void* src = plain.empty() ? (const void*)"" : (const void*)plain.data();
  int matched_level = 0;
  int matched_flags = 0;
  int cs_opts[2];
  int ncs = 0;
  if (!single_seg) {
    /* For multi-segment frames, fcs_flag uniquely determines contentSizeFlag. */
    cs_opts[ncs++] = (fcs_flag != 0) ? 1 : 0;
  } else {
    cs_opts[ncs++] = has_fcs ? 1 : 0;
    cs_opts[ncs++] = has_fcs ? 0 : 1;
  }
  for (size_t li = 0; li < sizeof(levels) / sizeof(levels[0]) && !matched_level;
       li++) {
    int lv = levels[li];
    if (have_fh && !single_seg && fh.windowSize > 0) {
      ZSTD_compressionParameters cp = ZSTD_getCParams(lv, plain.size(), 0);
      if (cp.windowLog < 64 && (1ULL << cp.windowLog) < fh.windowSize)
        continue;
    }
    for (int ci = 0; ci < ncs && !matched_level; ci++) {
      if (ZSTD_isError(
              ZSTD_CCtx_reset(cctx, ZSTD_reset_session_and_parameters)))
        continue;
      if (ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel,
                                              lv)))
        continue;
      if (ZSTD_isError(
              ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, checksum)))
        continue;
      if (ZSTD_isError(
              ZSTD_CCtx_setParameter(cctx, ZSTD_c_contentSizeFlag, cs_opts[ci])))
        continue;
      size_t got = ZSTD_compress2(cctx, tmp.data(), tmp.size(), src, plain.size());
      if (ZSTD_isError(got)) continue;
      if (got == fsz && memcmp(tmp.data(), p, fsz) == 0) {
        matched_level = lv;
        matched_flags = (checksum ? 1 : 0) | (cs_opts[ci] ? 2 : 0);
      }
    }
  }
  ZSTD_freeCCtx(cctx);
  if (matched_level == 0) {
    Bytes cref;
    if (!c.emit_ref(2, p, fsz, cref)) return false;
    recipe = std::move(cref);
    c.transformed = true;
    span = fsz;
    return true;
  }
  if (!c.add_expanded(plain.size())) return false;
  Bytes child;
  if (!encode_region(c, plain.data(), plain.size(), depth + 1, child))
    return false;
  recipe.clear();
  recipe.reserve(3 + child.size());
  recipe.push_back(kTagZstd);
  recipe.push_back((uint8_t)matched_flags);
  recipe.push_back((uint8_t)matched_level);
  recipe.insert(recipe.end(), child.begin(), child.end());
  c.transformed = true;
  span = fsz;
  return true;
}

/* ---- recursive region encoder ------------------------------------------ */
static bool flush_raw(EncCtx& c, const uint8_t* base, size_t start, size_t end,
                      std::vector<Bytes>& parts) {
  if (end <= start) return true;
  Bytes node;
  if (!c.emit_ref(0, base + start, end - start, node)) return false;
  parts.push_back(std::move(node));
  return true;
}

static bool encode_region(EncCtx& c, const uint8_t* p, size_t n, int depth,
                          Bytes& recipe) {
  if (n == 0) {
    recipe = mk_empty_node();
    return true;
  }
  if (depth >= c.opts.depth) {
    return c.emit_ref(0, p, n, recipe);
  }
  std::vector<Bytes> parts;
  size_t raw_start = 0;
  size_t pos = 0;
  while (pos < n) {
    uint8_t b = p[pos];
    if (!is_candidate_byte(b)) {
      pos++;
      continue;
    }
    bool matched = false;
    size_t tstart = pos;
    size_t span = 0;
    Bytes rec;
    EncCtx::Snap sn;
    bool tried = false;

    if (b == 'P' && pos + 4 <= n && memcmp(p + pos, "PK\x03\x04", 4) == 0 &&
        c.opts.zip && depth < c.opts.depth) {
      sn = c.save();
      tried = true;
      matched = try_zip(c, p + pos, n - pos, depth, span, rec);
    } else if (b == 0x1F && pos + 3 <= n && p[pos + 1] == 0x8B &&
               p[pos + 2] == 8 && c.opts.gz && depth < c.opts.depth) {
      sn = c.save();
      tried = true;
      matched = try_gzip(c, p + pos, n - pos, depth, span, rec);
    } else if (b == 0x89 && pos + 8 <= n &&
               memcmp(p + pos, "\x89PNG\r\n\x1a\n", 8) == 0 && c.opts.png &&
               depth < c.opts.depth) {
      sn = c.save();
      tried = true;
      matched = try_png(c, p + pos, n - pos, depth, span, rec);
    } else if (b == 0x28 && pos + 4 <= n && p[pos + 1] == 0xB5 &&
               p[pos + 2] == 0x2F && p[pos + 3] == 0xFD && c.opts.zstd &&
               depth < c.opts.depth) {
      sn = c.save();
      tried = true;
      matched = try_zstd(c, p + pos, n - pos, depth, span, rec);
    } else if (b == 0xFF && pos + 3 <= n && p[pos + 1] == 0xD8 &&
               p[pos + 2] == 0xFF && c.opts.jpeg && depth < c.opts.depth) {
      sn = c.save();
      tried = true;
      matched = try_jpeg(c, p + pos, n - pos, depth, span, rec);
    } else if (b == 0x1F && pos + 3 <= n && p[pos + 1] == 0x9D &&
               c.opts.lzw && depth < c.opts.depth) {
      sn = c.save();
      tried = true;
      Bytes plain;
      size_t consumed = 0;
      uint8_t flags = 0;
      if (lzw_z_decode_exact(p + pos, n - pos, c.remaining_budget(), plain,
                             consumed, flags) &&
          c.add_expanded(plain.size())) {
        Bytes child;
        if (encode_region(c, plain.data(), plain.size(), depth + 1, child)) {
          rec.clear();
          rec.reserve(2 + child.size());
          rec.push_back(kTagLzw);
          rec.push_back(flags);
          rec.insert(rec.end(), child.begin(), child.end());
          c.transformed = true;
          span = consumed;
          matched = true;
        }
      }
    } else if (b == '<' && pos + 8 <= n && p[pos + 1] == '~' &&
               c.opts.base85 && depth < c.opts.depth) {
      sn = c.save();
      tried = true;
      Bytes raw;
      size_t consumed = 0;
      uint8_t flags = 0;
      uint16_t wrap = 0;
      if (ascii85_decode_exact(p + pos, n - pos, c.remaining_budget(), raw,
                               consumed, flags, wrap) &&
          c.add_expanded(raw.size())) {
        Bytes child;
        if (encode_region(c, raw.data(), raw.size(), depth + 1, child)) {
          rec.clear();
          rec.reserve(4 + child.size());
          rec.push_back(kTagBase85);
          rec.push_back(flags);
          rec.push_back((uint8_t)(wrap & 0xFFu));
          rec.push_back((uint8_t)(wrap >> 8));
          rec.insert(rec.end(), child.begin(), child.end());
          c.transformed = true;
          span = consumed;
          matched = true;
        }
      }
    } else if (b == 0x0A && pos + 129 <= n && c.opts.rle &&
               depth < c.opts.depth) {
      sn = c.save();
      tried = true;
      Bytes plain;
      size_t hdr_len = 0, pspan = 0, tail_len = 0;
      uint32_t row_bytes = 0;
      if (pcx_rle_decode_exact(p + pos, n - pos, c.remaining_budget(), plain,
                               hdr_len, pspan, row_bytes, tail_len) &&
          c.add_expanded(plain.size())) {
        Bytes hdr_ref, plain_rec, tail_ref;
        if (c.emit_ref(1, p + pos, hdr_len, hdr_ref) &&
            c.emit_ref(0, plain.data(), plain.size(), plain_rec) &&
            c.emit_ref(1, p + pos + pspan - tail_len, tail_len, tail_ref)) {
          rec.clear();
          rec.push_back(kTagPcxRle);
          append_u32(rec, row_bytes);
          rec.insert(rec.end(), hdr_ref.begin(), hdr_ref.end());
          rec.insert(rec.end(), plain_rec.begin(), plain_rec.end());
          rec.insert(rec.end(), tail_ref.begin(), tail_ref.end());
          c.transformed = true;
          span = pspan;
          matched = true;
        }
      }
    } else if (b == 'u' && pos >= 257 && c.opts.tar &&
               depth < c.opts.depth) {
      size_t hstart = pos - 257;
      if (hstart >= raw_start && hstart + 512 <= n) {
        sn = c.save();
        tried = true;
        if (tar_header_quick(p + hstart)) {
          matched = try_tar(c, p + hstart, n - hstart, depth, span, rec);
          if (matched) tstart = hstart;
        }
      }
    }

    if (matched) {
      if (!flush_raw(c, p, raw_start, tstart, parts)) return false;
      parts.push_back(std::move(rec));
      pos = tstart + span;
      raw_start = pos;
      continue;
    }
    if (tried) c.restore(sn);
    pos++;
  }
  if (!flush_raw(c, p, raw_start, n, parts)) return false;
  recipe = mk_concat(std::move(parts));
  return true;
}

}  // namespace nest

#endif  // NEST_ENCODE_HPP
