// nest_filters.hpp - clean-room, zero-dependency lossless reversible filters
// for cls-nest (Apache-2.0 / MIT-compatible, no GPL code):
//   - Adobe Ascii85 / Base85 (<~...~>)
//   - Unix compress (.Z) LZW (9..16-bit LSB, optional block-mode clear 256)
//   - PCX RLE (8-bit planar)
//   - Reversible CRLF <-> LF normalization (bit-exact on mixed line endings)
//   - Reversible 16-bit byte swap (BE <-> LE)
#ifndef NEST_FILTERS_HPP
#define NEST_FILTERS_HPP

#include "nest_common.hpp"

namespace nest {

/* ---- varint helpers (LEB128 u32) --------------------------------------- */
static inline void append_varu32(Bytes& out, uint32_t v) {
  while (v >= 0x80u) {
    out.push_back((uint8_t)((v & 0x7Fu) | 0x80u));
    v >>= 7;
  }
  out.push_back((uint8_t)v);
}

static inline bool read_varu32(const uint8_t* p, size_t n, size_t& pos,
                                uint32_t& out) {
  uint32_t v = 0;
  int shift = 0;
  while (pos < n && shift <= 28) {
    uint8_t b = p[pos++];
    v |= (uint32_t)(b & 0x7Fu) << shift;
    if ((b & 0x80u) == 0) {
      out = v;
      return true;
    }
    shift += 7;
  }
  return false;
}

/* ---- 1. Adobe Ascii85 (<~...~>) ---------------------------------------- */
// flags: bit0 = use 'z' shorthand, bits 1..2 = eol (0=none, 1=LF, 2=CRLF),
//        bit3 = newline immediately before '~>'
static inline bool ascii85_encode_exact(const uint8_t* raw, size_t raw_len,
                                        uint8_t flags, uint16_t wrap_col,
                                        Bytes& out) {
  bool use_z = (flags & 1u) != 0;
  uint8_t eol = (uint8_t)((flags >> 1) & 3u);
  bool end_nl = (flags & 8u) != 0;
  if (eol > 2u) return false;
  if (eol == 0u && (wrap_col != 0u || end_nl)) return false;

  out.clear();
  out.reserve(raw_len * 5u / 4u + 32u);
  out.push_back('<');
  out.push_back('~');
  size_t col = 2u;

  auto emit_ch = [&](uint8_t ch) {
    if (wrap_col > 0u && col >= (size_t)wrap_col) {
      if (eol == 2u) out.push_back('\r');
      out.push_back('\n');
      col = 0u;
    }
    out.push_back(ch);
    col++;
  };

  size_t i = 0;
  while (i + 4u <= raw_len) {
    uint32_t v = ld32be(raw + i);
    if (v == 0u && use_z) {
      emit_ch('z');
    } else {
      uint8_t g[5];
      for (int k = 4; k >= 0; k--) {
        g[k] = (uint8_t)(v % 85u + 33u);
        v /= 85u;
      }
      for (int k = 0; k < 5; k++) emit_ch(g[k]);
    }
    i += 4u;
  }
  size_t rem = raw_len - i;
  if (rem > 0u) {
    uint32_t v = 0;
    for (size_t k = 0; k < rem; k++) v |= (uint32_t)raw[i + k] << (24u - 8u * k);
    uint8_t g[5];
    for (int k = 4; k >= 0; k--) {
      g[k] = (uint8_t)(v % 85u + 33u);
      v /= 85u;
    }
    for (size_t k = 0; k < rem + 1u; k++) emit_ch(g[k]);
  }
  if (end_nl) {
    if (eol == 2u) out.push_back('\r');
    out.push_back('\n');
  }
  out.push_back('~');
  out.push_back('>');
  return true;
}

static inline bool ascii85_decode_exact(const uint8_t* p, size_t n,
                                        uint64_t budget, Bytes& raw,
                                        size_t& consumed, uint8_t& out_flags,
                                        uint16_t& out_wrap) {
  if (n < 8u || p[0] != '<' || p[1] != '~') return false;
  size_t max_scan = std::min<size_t>(n, (size_t)std::min<uint64_t>(
                                            budget + budget / 2u + 1024u,
                                            64ULL << 20));
  raw.clear();
  uint64_t tuple = 0;
  int count = 0;
  bool saw_z = false;
  uint8_t eol = 0;
  uint16_t wrap_col = 0;
  size_t col = 2u;
  bool prev_nl = false;
  size_t pos = 2u;
  bool found_end = false;

  while (pos < max_scan) {
    uint8_t ch = p[pos];
    if (ch == '~') {
      if (pos + 1u >= max_scan || p[pos + 1u] != '>') return false;
      pos += 2u;
      found_end = true;
      break;
    }
    if (ch == '\r' || ch == '\n') {
      uint8_t this_eol = 1u;
      if (ch == '\r') {
        if (pos + 1u >= max_scan || p[pos + 1u] != '\n') return false;
        this_eol = 2u;
        pos += 2u;
      } else {
        pos += 1u;
      }
      if (eol == 0u) eol = this_eol;
      else if (eol != this_eol) return false;
      if (wrap_col == 0u) {
        if (col == 0u || col > 65535u) return false;
        wrap_col = (uint16_t)col;
      }
      col = 0u;
      prev_nl = true;
      continue;
    }
    prev_nl = false;
    if (ch == 'z') {
      if (count != 0) return false;
      if (raw.size() + 4u > budget) return false;
      raw.insert(raw.end(), 4u, 0u);
      saw_z = true;
      col++;
      pos++;
      continue;
    }
    if (ch < 33u || ch > 117u) return false;
    tuple = tuple * 85u + (uint64_t)(ch - 33u);
    count++;
    col++;
    pos++;
    if (count == 5) {
      if (tuple > 0xFFFFFFFFULL) return false;
      if (raw.size() + 4u > budget) return false;
      uint8_t b[4];
      st32be(b, (uint32_t)tuple);
      raw.insert(raw.end(), b, b + 4);
      tuple = 0;
      count = 0;
    }
  }
  if (!found_end || count == 1 || raw.size() < 4u) return false;
  if (count > 1) {
    for (int k = count; k < 5; k++) tuple = tuple * 85u + 84u;
    if (tuple > 0xFFFFFFFFULL) return false;
    size_t emit = (size_t)(count - 1);
    if (raw.size() + emit > budget) return false;
    uint8_t b[4];
    st32be(b, (uint32_t)tuple);
    raw.insert(raw.end(), b, b + emit);
  }
  if (raw.size() < 4u) return false;
  uint8_t end_nl = prev_nl ? 8u : 0u;
  // If no interior line wrap occurred before '~>', wrap_col stays 0.
  if (eol == 0u) wrap_col = 0u;
  // If only a trailing newline existed before '~>', wrap_col must be 0.
  bool only_end_nl = end_nl != 0u && pos >= (size_t)wrap_col + (eol == 2u ? 4u : 3u);
  if (end_nl != 0u && !only_end_nl) wrap_col = 0u;

  Bytes check;
  // Try with 'z' enabled first when 'z' appeared, else disabled.
  for (int try_z = saw_z ? 1 : 0; try_z >= 0; try_z--) {
    uint8_t fl = (uint8_t)((try_z ? 1u : 0u) | (uint8_t)(eol << 1) | end_nl);
    if (ascii85_encode_exact(raw.data(), raw.size(), fl, wrap_col, check) &&
        check.size() == pos && memcmp(check.data(), p, pos) == 0) {
      consumed = pos;
      out_flags = fl;
      out_wrap = wrap_col;
      return true;
    }
    if (wrap_col != 0u) {
      fl = (uint8_t)((try_z ? 1u : 0u) | (uint8_t)(eol << 1) | end_nl);
      if (ascii85_encode_exact(raw.data(), raw.size(), fl, 0u, check) &&
          check.size() == pos && memcmp(check.data(), p, pos) == 0) {
        consumed = pos;
        out_flags = fl;
        out_wrap = 0u;
        return true;
      }
    }
  }
  return false;
}

/* ---- 2. Unix compress (.Z) LZW (9..16-bit LSB, optional block mode) ---- */
static inline bool lzw_z_encode(const uint8_t* src, size_t len, uint8_t hdr_flags,
                                Bytes& out) {
  int max_bits = (int)(hdr_flags & 0x1Fu);
  bool block_mode = (hdr_flags & 0x80u) != 0;
  if (max_bits < 9 || max_bits > 16 || (hdr_flags & 0x60u) != 0) return false;
  uint32_t maxmaxcode = 1u << max_bits;
  constexpr uint32_t kHashSize = 69001u;

  out.clear();
  out.push_back(0x1Fu);
  out.push_back(0x9Du);
  out.push_back(hdr_flags);
  if (len == 0) return true;

  std::vector<int32_t> htab(kHashSize, -1);
  std::vector<uint16_t> codetab(kHashSize, 0);

  int n_bits = 9;
  uint32_t maxcode = (1u << n_bits) - 1u;
  uint32_t free_ent = block_mode ? 257u : 256u;
  bool clear_flg = false;

  uint64_t bitbuf = 0;
  int bitcnt = 0;
  uint32_t g_codes = 0;
  size_t in_count = 0;
  size_t checkpoint = 10000u;
  uint32_t ratio = 0;

  auto flush_bits = [&](bool final_flush) {
    while (bitcnt >= 8) {
      out.push_back((uint8_t)(bitbuf & 0xFFu));
      bitbuf >>= 8;
      bitcnt -= 8;
    }
    if (final_flush && bitcnt > 0) {
      out.push_back((uint8_t)(bitbuf & 0xFFu));
      bitbuf = 0;
      bitcnt = 0;
    }
  };

  auto flush_group = [&]() {
    if (g_codes > 0u) {
      flush_bits(true);
      g_codes = 0u;
    }
  };

  auto emit_code = [&](uint32_t code) {
    bitbuf |= ((uint64_t)code << bitcnt);
    bitcnt += n_bits;
    flush_bits(false);
    g_codes = (g_codes + 1u) & 7u;
    if (g_codes == 0u) flush_bits(true);
    if (clear_flg || free_ent > maxcode) {
      flush_group();
      if (clear_flg) {
        n_bits = 9;
        maxcode = (1u << n_bits) - 1u;
        clear_flg = false;
      } else {
        n_bits++;
        maxcode = (n_bits == max_bits) ? maxmaxcode : ((1u << n_bits) - 1u);
      }
    }
  };

  int32_t ent = (int32_t)src[0];
  in_count = 1u;
  for (size_t idx = 1u; idx < len; idx++) {
    uint8_t c = src[idx];
    in_count++;
    int32_t fcode = ((int32_t)c << max_bits) + ent;
    uint32_t h = (((uint32_t)c << (max_bits - 8)) ^ (uint32_t)ent) % kHashSize;
    if (htab[h] == fcode) {
      ent = codetab[h];
      continue;
    }
    bool found = false;
    if (htab[h] >= 0) {
      uint32_t disp = (h == 0u) ? 1u : (kHashSize - h);
      for (;;) {
        h = (h >= disp) ? (h - disp) : (h + kHashSize - disp);
        if (htab[h] == fcode) {
          ent = codetab[h];
          found = true;
          break;
        }
        if (htab[h] < 0) break;
      }
    }
    if (found) continue;
    emit_code((uint32_t)ent);
    ent = (int32_t)c;
    if (free_ent < maxmaxcode) {
      codetab[h] = (uint16_t)free_ent++;
      htab[h] = fcode;
    } else if (in_count >= checkpoint && block_mode) {
      checkpoint = in_count + 10000u;
      size_t bytes_out = out.size() - 3u;
      uint32_t rat = (bytes_out > 0u && in_count < (1u << 23))
                         ? (uint32_t)((in_count << 8) / bytes_out)
                         : 0x7FFFFFFFu;
      if (rat > ratio) {
        ratio = rat;
      } else {
        ratio = 0u;
        std::fill(htab.begin(), htab.end(), -1);
        free_ent = 257u;
        clear_flg = true;
        emit_code(256u);
      }
    }
  }
  emit_code((uint32_t)ent);
  flush_bits(true);
  return true;
}

static inline bool lzw_z_decode_exact(const uint8_t* p, size_t n,
                                      uint64_t budget, Bytes& plain,
                                      size_t& consumed, uint8_t& out_flags) {
  if (n < 4u || p[0] != 0x1Fu || p[1] != 0x9Du) return false;
  uint8_t flags = p[2];
  int max_bits = (int)(flags & 0x1Fu);
  bool block_mode = (flags & 0x80u) != 0;
  if (max_bits < 9 || max_bits > 16 || (flags & 0x60u) != 0) return false;
  uint32_t maxmaxcode = 1u << max_bits;

  std::vector<uint16_t> prefix(maxmaxcode, 0);
  std::vector<uint8_t> suffix(maxmaxcode, 0);
  std::vector<uint8_t> stack(maxmaxcode + 16u, 0);
  for (uint32_t i = 0; i < 256u; i++) suffix[i] = (uint8_t)i;

  int n_bits = 9;
  uint32_t maxcode = (1u << n_bits) - 1u;
  uint32_t free_ent = block_mode ? 257u : 256u;
  size_t pos = 3u;
  uint8_t grp[16];
  size_t grp_bits = 0;
  size_t grp_pos = 0;
  uint32_t last_code_bytes_end = 3u;

  auto refill_group = [&]() -> bool {
    if (pos >= n) return false;
    size_t take = std::min<size_t>((size_t)n_bits, n - pos);
    memcpy(grp, p + pos, take);
    pos += take;
    grp_bits = take * 8u;
    grp_pos = 0;
    last_code_bytes_end = (uint32_t)pos;
    return true;
  };

  auto get_code = [&](uint32_t& code) -> bool {
    if (grp_pos + (size_t)n_bits > grp_bits) {
      if (!refill_group()) return false;
      if (grp_pos + (size_t)n_bits > grp_bits) return false;
    }
    uint32_t c = 0;
    for (int i = 0; i < n_bits; i++) {
      size_t bp = grp_pos + (size_t)i;
      if ((grp[bp >> 3] >> (bp & 7u)) & 1u) c |= (1u << i);
    }
    grp_pos += (size_t)n_bits;
    code = c;
    return true;
  };

  plain.clear();
  uint32_t oldcode = 0;
  if (!get_code(oldcode)) return false;
  if (oldcode >= 256u) return false;
  uint8_t finchar = (uint8_t)oldcode;
  plain.push_back(finchar);

  uint32_t code = 0;
  while (get_code(code)) {
    if (code == 256u && block_mode) {
      // Clear dictionary and align to next group boundary.
      std::fill(prefix.begin(), prefix.begin() + 256, 0);
      free_ent = 256u;
      n_bits = 9;
      maxcode = (1u << n_bits) - 1u;
      grp_bits = 0;
      grp_pos = 0;
      if (!get_code(oldcode)) break;
      if (oldcode >= 256u) return false;
      finchar = (uint8_t)oldcode;
      if (plain.size() >= budget) return false;
      plain.push_back(finchar);
      free_ent = 257u;
      continue;
    }
    uint32_t incode = code;
    size_t sp = 0;
    if (code >= free_ent) {
      if (code != free_ent) return false;
      stack[sp++] = finchar;
      code = oldcode;
    }
    while (code >= 256u) {
      if (code >= maxmaxcode || sp >= stack.size()) return false;
      stack[sp++] = suffix[code];
      code = prefix[code];
    }
    finchar = suffix[code];
    stack[sp++] = finchar;
    if (plain.size() + sp > budget) return false;
    while (sp > 0u) plain.push_back(stack[--sp]);
    if (free_ent < maxmaxcode) {
      prefix[free_ent] = (uint16_t)oldcode;
      suffix[free_ent] = finchar;
      free_ent++;
      if (free_ent > maxcode && n_bits < max_bits) {
        n_bits++;
        maxcode = (n_bits == max_bits) ? maxmaxcode : ((1u << n_bits) - 1u);
        grp_bits = 0;
        grp_pos = 0;
      }
    }
    oldcode = incode;
  }

  // Re-encode canonically and verify byte-for-byte match.
  // Only accept if we consumed cleanly up to the exact re-encoded length.
  (void)last_code_bytes_end;
  Bytes reenc;
  if (!lzw_z_encode(plain.data(), plain.size(), flags, reenc)) return false;
  if (reenc.size() > n || memcmp(reenc.data(), p, reenc.size()) != 0)
    return false;
  if (reenc.size() < 4u || plain.size() <= reenc.size()) return false;
  consumed = reenc.size();
  out_flags = flags;
  return true;
}

/* ---- 3. PCX RLE (headered 8-bit RLE, subtype 1) ------------------------ */
static inline void pcx_rle_encode(const uint8_t* raw, size_t n,
                                  uint32_t row_bytes, Bytes& out) {
  out.clear();
  if (row_bytes == 0u || (n % row_bytes) != 0u) return;
  for (size_t off = 0; off < n; off += row_bytes) {
    size_t i = 0;
    while (i < row_bytes) {
      uint8_t v = raw[off + i];
      size_t run = 1u;
      while (i + run < row_bytes && raw[off + i + run] == v && run < 63u)
        run++;
      if (run > 1u || v >= 0xC0u) {
        out.push_back((uint8_t)(0xC0u | run));
        out.push_back(v);
      } else {
        out.push_back(v);
      }
      i += run;
    }
  }
}

static inline bool pcx_rle_decode_exact(const uint8_t* p, size_t n,
                                        uint64_t budget, Bytes& plain,
                                        size_t& hdr_len, size_t& span,
                                        uint32_t& out_row_bytes,
                                        size_t& out_tail_len) {
  if (n < 129u || p[0] != 0x0Au) return false;
  uint8_t ver = p[1];
  uint8_t enc = p[2];
  uint8_t bpp = p[3];
  if ((ver != 0u && ver != 2u && ver != 3u && ver != 5u) || enc != 1u ||
      bpp != 8u)
    return false;
  uint16_t x0 = ld16(p + 4), y0 = ld16(p + 6);
  uint16_t x1 = ld16(p + 8), y1 = ld16(p + 10);
  uint8_t nplanes = p[65];
  uint16_t bpl = ld16(p + 66);
  if (x1 < x0 || y1 < y0) return false;
  if (nplanes != 1u && nplanes != 3u && nplanes != 4u) return false;
  uint32_t width = (uint32_t)(x1 - x0) + 1u;
  uint32_t height = (uint32_t)(y1 - y0) + 1u;
  if (bpl < width || (bpl & 1u) != 0u) return false;
  uint64_t row_bytes64 = (uint64_t)bpl * (uint64_t)nplanes;
  uint64_t total_px = row_bytes64 * (uint64_t)height;
  if (total_px == 0u || total_px > budget || total_px > (64ULL << 20))
    return false;

  plain.clear();
  plain.reserve((size_t)total_px);
  size_t pos = 128u;
  for (uint32_t y = 0; y < height; y++) {
    size_t row_start = plain.size();
    while (plain.size() - row_start < (size_t)row_bytes64) {
      if (pos >= n) return false;
      uint8_t b = p[pos++];
      if ((b & 0xC0u) == 0xC0u) {
        size_t run = (size_t)(b & 0x3Fu);
        if (run == 0u || pos >= n) return false;
        uint8_t v = p[pos++];
        if (plain.size() - row_start + run > (size_t)row_bytes64) return false;
        plain.insert(plain.end(), run, v);
      } else {
        plain.push_back(b);
      }
    }
  }
  if (plain.size() != (size_t)total_px) return false;
  size_t rle_len = pos - 128u;
  if (rle_len <= 16u) return false;

  // Verify exact canonical PCX RLE re-encode.
  Bytes check;
  pcx_rle_encode(plain.data(), plain.size(), (uint32_t)row_bytes64, check);
  if (check.size() != rle_len || memcmp(check.data(), p + 128u, rle_len) != 0)
    return false;

  size_t tail = 0u;
  if (ver == 5u && nplanes == 1u && pos + 769u <= n && p[pos] == 0x0Cu)
    tail = 769u;
  hdr_len = 128u;
  span = pos + tail;
  out_row_bytes = (uint32_t)row_bytes64;
  out_tail_len = tail;
  return true;
}

/* ---- 4. Reversible CRLF <-> LF normalization --------------------------- */
// Encodes src -> lf_out (replacing every \r\n with \n).
// Stores delta-varint indices (in lf_out) of bare '\n' that were NOT preceded
// by '\r' in src, so decode converts every '\n' back to "\r\n" except those.
static inline bool eol_normalize_crlf_to_lf(const uint8_t* src, size_t n,
                                            Bytes& lf_out, Bytes& bare_meta) {
  lf_out.clear();
  bare_meta.clear();
  size_t crlf_count = 0;
  for (size_t i = 0; i + 1u < n; i++) {
    if (src[i] == '\r' && src[i + 1u] == '\n') {
      crlf_count++;
      i++;
    }
  }
  if (crlf_count == 0u) return false;
  lf_out.reserve(n - crlf_count);
  uint32_t prev_idx = 0;
  bool first = true;
  uint32_t bare_count = 0;
  Bytes tmp;
  for (size_t i = 0; i < n; i++) {
    if (src[i] == '\r' && i + 1u < n && src[i + 1u] == '\n') {
      lf_out.push_back('\n');
      i++;
    } else {
      if (src[i] == '\n') {
        uint32_t idx = (uint32_t)lf_out.size();
        append_varu32(tmp, first ? idx : (idx - prev_idx));
        prev_idx = idx;
        first = false;
        bare_count++;
      }
      lf_out.push_back(src[i]);
    }
  }
  append_varu32(bare_meta, bare_count);
  bare_meta.insert(bare_meta.end(), tmp.begin(), tmp.end());
  return bare_meta.size() < crlf_count;
}

static inline bool eol_restore_lf_to_crlf(const uint8_t* lf, size_t lf_len,
                                          const uint8_t* meta, size_t meta_len,
                                          uint64_t out_cap, Bytes& out) {
  size_t mp = 0;
  uint32_t bare_count = 0;
  if (!read_varu32(meta, meta_len, mp, bare_count)) return false;
  uint32_t next_bare = 0;
  bool has_bare = false;
  uint32_t prev = 0;
  uint32_t read_cnt = 0;
  auto advance_bare = [&]() -> bool {
    if (read_cnt >= bare_count) {
      has_bare = false;
      return true;
    }
    uint32_t d = 0;
    if (!read_varu32(meta, meta_len, mp, d)) return false;
    if (read_cnt == 0u) next_bare = d;
    else {
      if (d > UINT32_MAX - prev) return false;
      next_bare = prev + d;
    }
    prev = next_bare;
    read_cnt++;
    has_bare = true;
    return true;
  };
  if (!advance_bare()) return false;

  out.clear();
  out.reserve(lf_len);
  for (size_t i = 0; i < lf_len; i++) {
    if (lf[i] == '\n') {
      if (has_bare && next_bare == (uint32_t)i) {
        if (!advance_bare()) return false;
      } else {
        if (out.size() >= out_cap) return false;
        out.push_back('\r');
      }
    }
    if (out.size() >= out_cap) return false;
    out.push_back(lf[i]);
  }
  return !has_bare && mp == meta_len;
}

/* ---- 5. Reversible 16-bit byte swap (BE <-> LE) ------------------------ */
static inline void swap16_bytes(const uint8_t* src, size_t n, Bytes& out) {
  out.resize(n);
  size_t i = 0;
  for (; i + 1u < n; i += 2u) {
    out[i] = src[i + 1u];
    out[i + 1u] = src[i];
  }
  if (i < n) out[i] = src[i];
}

}  // namespace nest

#endif  // NEST_FILTERS_HPP

