// cls-xtool - compression/decompression engine and XTPK v1 container.
#include "xtool_engine.hpp"
#include "xtool_precomp.hpp"

#include <cstring>
#include <limits>
#include <map>
#include <new>
#include <string>
#include <vector>

namespace xtool {
namespace {

constexpr uint8_t kXtpkVersion = 1;
constexpr uint32_t kXtpkHeaderSize = 32;
constexpr uint32_t kXtpkBlockHeaderSize = 40;
constexpr uint32_t kXtpkEndSize = 24;
constexpr uint8_t kMaxStageCount = 64;
constexpr int kMaxNestedDepth = 16;
constexpr uint32_t kMaxBlockStored = 512u * 1024u * 1024u;

bool deflate_target_on(const Options& opt, uint8_t wrap) {
  if (!opt.default_set) {
    if (opt.selected_builtins.count("deflate")) return true;
    if (wrap == WRAP_GZIP && opt.selected_builtins.count("gzip")) return true;
    if (wrap == WRAP_PNG && opt.selected_builtins.count("png")) return true;
    if (wrap == WRAP_RAW) return false;
    return false;
  }
  switch (wrap) {
    case WRAP_RAW: return opt.en_rawdeflate;
    case WRAP_ZLIB: return opt.en_zlib;
    case WRAP_GZIP: return opt.en_gzip;
    case WRAP_PNG: return opt.en_png;
    default: return false;
  }
}

bool family_on(const Options& opt, const char* fam) {
  if (std::string(fam) == "unravel") return opt.selected_builtins.count("unravel") > 0;
  if (!opt.default_set) return opt.selected_builtins.count(fam) > 0;
  std::string f(fam);
  if (f == "lz4") return opt.en_lz4 || opt.en_lz4hc || opt.en_lz4f;
  if (f == "zstd") return opt.en_zstd;
  if (f == "lzo") return opt.en_lzo;
  if (f == "gdeflate") return opt.en_gdeflate;
  if (f == "crilayla") return opt.en_crilayla;
  if (f == "oodle") return true; // availability checked by caller
  return false;
}

bool zlib_header_ok(uint8_t cmf, uint8_t flg) {
  if ((cmf & 0x0Fu) != 8u || (cmf >> 4) > 7u) return false;
  if (flg & 0x20u) return false;
  return (((uint32_t)cmf << 8) | flg) % 31u == 0u;
}

struct DeflateBitReader {
  const uint8_t* p;
  size_t n;
  size_t bitpos;
  bool ok;
  uint32_t get(int bits) {
    if (bits == 0) return 0;
    if (bitpos + (size_t)bits > n * 8) {
      ok = false;
      return 0;
    }
    uint32_t v = 0;
    for (int i = 0; i < bits; i++) {
      size_t bp = bitpos + (size_t)i;
      v |= (uint32_t)((p[bp >> 3] >> (bp & 7)) & 1u) << i;
    }
    bitpos += (size_t)bits;
    return v;
  }
};

// Complete validation of a dynamic DEFLATE block header (BTYPE=2).  Random
// data almost never passes the canonical code-length/literal tree checks, so
// the expensive inflate probe only runs on real candidate streams.
bool raw_deflate_prefilter(const uint8_t* p, size_t n) {
  if (n < 16) return false;
  if ((p[0] & 6) != 4) return false; // BTYPE = dynamic Huffman
  DeflateBitReader br{p, std::min<size_t>(n, 192), 0, true};
  (void)br.get(1); // BFINAL
  if (br.get(2) != 2) return false;
  int hlit = (int)br.get(5) + 257;
  int hdist = (int)br.get(5) + 1;
  int hclen = (int)br.get(4) + 4;
  if (!br.ok || hlit > 286 || hdist > 32) return false;
  static const int kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
  int clen[19] = {0};
  for (int i = 0; i < hclen; i++) clen[kOrder[i]] = (int)br.get(3);
  if (!br.ok) return false;
  int clcounts[8] = {0};
  int cltotal = 0;
  for (int i = 0; i < 19; i++) {
    if (clen[i] > 0) {
      clcounts[clen[i]]++;
      cltotal++;
    }
  }
  if (cltotal == 0) return false;
  int left = 1;
  for (int len = 1; len <= 7; len++) {
    left = (left << 1) - clcounts[len];
    if (left < 0) return false;
  }
  if (left != 0 && !(cltotal == 1 && clcounts[1] == 1)) return false;
  int syms[19];
  int nidx = 0;
  for (int len = 1; len <= 7; len++)
    for (int sym = 0; sym < 19; sym++)
      if (clen[sym] == len) syms[nidx++] = sym;
  int total_len = hlit + hdist;
  int lens[320];
  memset(lens, 0, sizeof(lens));
  int i = 0;
  while (i < total_len) {
    int code = 0, first = 0, index = 0, sym = -1;
    for (int len = 1; len <= 7; len++) {
      code = (code << 1) | (int)br.get(1);
      if (!br.ok) return false;
      int cnt = clcounts[len];
      if (code - first >= 0 && code - first < cnt) {
        sym = syms[index + (code - first)];
        break;
      }
      index += cnt;
      first = (first + cnt) << 1;
    }
    if (sym < 0) return false;
    if (sym < 16) {
      lens[i++] = sym;
    } else if (sym == 16) {
      if (i == 0) return false;
      int rep = (int)br.get(2) + 3;
      if (!br.ok || i + rep > total_len) return false;
      int prev = lens[i - 1];
      for (int k = 0; k < rep; k++) lens[i++] = prev;
    } else if (sym == 17) {
      int rep = (int)br.get(3) + 3;
      if (!br.ok || i + rep > total_len) return false;
      for (int k = 0; k < rep; k++) lens[i++] = 0;
    } else {
      int rep = (int)br.get(7) + 11;
      if (!br.ok || i + rep > total_len) return false;
      for (int k = 0; k < rep; k++) lens[i++] = 0;
    }
  }
  int lcounts[16] = {0};
  int ltotal = 0;
  for (int j = 0; j < hlit; j++) {
    int l = lens[j];
    if (l > 15) return false;
    if (l > 0) {
      lcounts[l]++;
      ltotal++;
    }
  }
  if (ltotal == 0 || lens[256] == 0) return false;
  int lleft = 1;
  for (int len = 1; len <= 15; len++) {
    lleft = (lleft << 1) - lcounts[len];
    if (lleft < 0) return false;
  }
  if (lleft != 0 && !(ltotal == 1 && lcounts[1] == 1)) return false;
  int dcounts[16] = {0};
  int dtotal = 0;
  for (int j = hlit; j < hlit + hdist; j++) {
    int l = lens[j];
    if (l > 15) return false;
    if (l > 0) {
      dcounts[l]++;
      dtotal++;
    }
  }
  if (dtotal > 0) {
    int dleft = 1;
    for (int len = 1; len <= 15; len++) {
      dleft = (dleft << 1) - dcounts[len];
      if (dleft < 0) return false;
    }
    if (dleft != 0 && !(dtotal == 1 && dcounts[1] == 1)) return false;
  }
  return true;
}

bool detect_inner_spec(const uint8_t* p, size_t n, StageSpec& sp) {
  sp = StageSpec();
  if (n >= 33 && png_quick_check(p, n)) {
    sp.codec = CID_DEFLATE;
    sp.flags = WRAP_PNG;
    sp.param1 = 5;
    return true;
  }
  if (n >= 3 && p[0] == 0x1F && p[1] == 0x8B && p[2] == 0x08) {
    sp.codec = CID_DEFLATE;
    sp.flags = WRAP_GZIP;
    sp.param1 = 5;
    return true;
  }
  if (n >= 2 && zlib_header_ok(p[0], p[1])) {
    sp.codec = CID_DEFLATE;
    sp.flags = WRAP_ZLIB;
    sp.param1 = 5;
    return true;
  }
  if (n >= 4 && ld32(p) == 0x184D2204u) {
    sp.codec = CID_LZ4F;
    sp.param1 = 0;
    return true;
  }
  if (n >= 4 && ld32(p) == 0xFD2FB528u) {
    sp.codec = CID_ZSTD;
    return true;
  }
  if (n >= 8 && p[0] == 4 && p[1] == 0xFB) {
    sp.codec = CID_GDEFLATE;
    sp.param1 = 0;
    return true;
  }
  if (n >= 16 && memcmp(p, "CRILAYLA", 8) == 0 && ld32(p + 8) > 0 && ld32(p + 12) > 0) {
    sp.codec = CID_CRILAYLA;
    sp.param1 = 6;
    return true;
  }
  return false;
}

void scan_generic(const uint8_t* data, size_t len, const Options& opt, Prepared& prep,
                  std::vector<Candidate>& out) {
  const bool do_png = deflate_target_on(opt, WRAP_PNG) && len >= 33;
  const bool do_gzip = deflate_target_on(opt, WRAP_GZIP) && len >= 18;
  const bool do_zlib = deflate_target_on(opt, WRAP_ZLIB) && len >= 8;
  const bool do_raw = deflate_target_on(opt, WRAP_RAW) && len >= 16;
  const bool do_lz4 = (family_on(opt, "lz4") || (!opt.default_set && family_on(opt, "lz4dunia"))) && len >= 4;
  const bool do_zstd = family_on(opt, "zstd") && len >= 4;
  const bool do_gdeflate = family_on(opt, "gdeflate") && len >= 8;
  const bool do_oodle = family_on(opt, "oodle") && prep.oodle.loaded() && len >= 16;
  const bool do_unravel = family_on(opt, "unravel") && len >= 16;
  const bool do_crilayla = family_on(opt, "crilayla") && len >= 16u + 0x100u + 1u;

  enum ScanBit : uint16_t {
    SB_PNG = 1u << 0,
    SB_GZIP = 1u << 1,
    SB_ZLIB = 1u << 2,
    SB_RAW = 1u << 3,
    SB_LZ4 = 1u << 4,
    SB_ZSTD = 1u << 5,
    SB_GDEFLATE = 1u << 6,
    SB_OODLE = 1u << 7,
    SB_CRILAYLA = 1u << 8,
  };

  uint16_t mask[256] = {};
  if (do_png) mask[0x89] |= SB_PNG;
  if (do_gzip) mask[0x1F] |= SB_GZIP;
  if (do_zlib) {
    for (int ci = 0; ci <= 7; ci++) mask[(ci << 4) | 8] |= SB_ZLIB;
  }
  if (do_raw) {
    for (int b = 0; b < 256; b++) {
      if ((b & 6) == 4) mask[b] |= SB_RAW;
    }
  }
  if (do_lz4) mask[0x04] |= SB_LZ4;
  if (do_zstd) mask[0x28] |= SB_ZSTD;
  if (do_gdeflate) mask[0x04] |= SB_GDEFLATE;
  if (do_oodle) {
    mask[0x8C] |= SB_OODLE;
    mask[0xCC] |= SB_OODLE;
  }
  if (do_crilayla) mask[(uint8_t)'C'] |= SB_CRILAYLA;

  bool any_mask = do_png || do_gzip || do_zlib || do_raw || do_lz4 || do_zstd || do_gdeflate ||
                  do_oodle || do_crilayla;
  if (any_mask || do_unravel) {
    size_t next_png = 0, next_gzip = 0, next_zlib = 0, next_raw = 0;
    size_t next_lz4 = 0, next_zstd = 0, next_gdeflate = 0, next_oodle = 0;
    size_t next_unravel = 0, next_crilayla = 0;

    DeflateProbeCtx dctx;
    std::vector<uint8_t> unp;
    size_t pos = 0;
    while (pos < len) {
      if (!do_unravel) {
        while (pos + 4 <= len &&
               (mask[data[pos]] | mask[data[pos + 1]] | mask[data[pos + 2]] | mask[data[pos + 3]]) == 0) {
          pos += 4;
        }
        while (pos < len && mask[data[pos]] == 0) pos++;
        if (pos >= len) break;
      }

      const uint16_t m = mask[data[pos]];
      const uint8_t* cur = data + pos;
      const size_t rem = len - pos;

      if ((m & SB_PNG) && pos >= next_png && rem >= 33 && png_quick_check(cur, rem)) {
        size_t consumed = 0;
        if (deflate_wrap_decode_fast(WRAP_PNG, cur, rem, unp, consumed, dctx) && consumed > 0 &&
            consumed <= rem && unp.size() > consumed && unp.size() <= kMaxStreamOut) {
          Candidate c;
          c.offset = pos;
          c.old_size = consumed;
          c.new_size = (int64_t)unp.size();
          StageSpec sp;
          sp.codec = CID_DEFLATE;
          sp.flags = WRAP_PNG;
          sp.param1 = 5;
          sp.new_size_hint = c.new_size;
          c.stages.push_back(sp);
          out.push_back(std::move(c));
          next_png = pos + consumed;
        }
      }
      if ((m & SB_GZIP) && pos >= next_gzip && rem >= 18 && cur[1] == 0x8B && cur[2] == 0x08) {
        size_t consumed = 0;
        if (deflate_wrap_decode_fast(WRAP_GZIP, cur, rem, unp, consumed, dctx) && consumed > 0 &&
            consumed <= rem && unp.size() > consumed && unp.size() <= kMaxStreamOut) {
          Candidate c;
          c.offset = pos;
          c.old_size = consumed;
          c.new_size = (int64_t)unp.size();
          StageSpec sp;
          sp.codec = CID_DEFLATE;
          sp.flags = WRAP_GZIP;
          sp.param1 = 5;
          sp.new_size_hint = c.new_size;
          c.stages.push_back(sp);
          out.push_back(std::move(c));
          next_gzip = pos + consumed;
        }
      }
      if ((m & SB_ZLIB) && pos >= next_zlib && rem >= 8 && zlib_header_ok(cur[0], cur[1])) {
        int btype = (cur[2] >> 1) & 3;
        bool pass = (btype != 3);
        if (pass && btype == 0) {
          pass = (rem >= 11 && ((cur[3] ^ cur[5]) == 0xFFu) && ((cur[4] ^ cur[6]) == 0xFFu));
        } else if (pass && btype == 2) {
          pass = raw_deflate_prefilter(cur + 2, rem - 2);
        }
        if (pass) {
          size_t consumed = 0;
          if (deflate_wrap_decode_fast(WRAP_ZLIB, cur, rem, unp, consumed, dctx) && consumed >= 6 &&
              consumed <= rem && unp.size() > consumed && unp.size() <= kMaxStreamOut) {
            Candidate c;
            c.offset = pos;
            c.old_size = consumed;
            c.new_size = (int64_t)unp.size();
            StageSpec sp;
            sp.codec = CID_DEFLATE;
            sp.flags = WRAP_ZLIB;
            sp.param1 = 5;
            sp.new_size_hint = c.new_size;
            c.stages.push_back(sp);
            out.push_back(std::move(c));
            next_zlib = pos + consumed;
          }
        }
      }
      if ((m & SB_RAW) && pos >= next_raw && rem >= 16 && raw_deflate_prefilter(cur, rem)) {
        size_t consumed = 0;
        if (deflate_wrap_decode_fast(WRAP_RAW, cur, rem, unp, consumed, dctx) && consumed >= 16 &&
            consumed <= rem && unp.size() > consumed + 16 && unp.size() <= kMaxStreamOut) {
          Candidate c;
          c.offset = pos;
          c.old_size = consumed;
          c.new_size = (int64_t)unp.size();
          StageSpec sp;
          sp.codec = CID_DEFLATE;
          sp.flags = WRAP_RAW;
          sp.param1 = 5;
          sp.new_size_hint = c.new_size;
          c.stages.push_back(sp);
          out.push_back(std::move(c));
          next_raw = pos + consumed;
        }
      }
      if ((m & SB_LZ4) && pos >= next_lz4 && rem >= 4 && ld32(cur) == 0x184D2204u) {
        StageSpec sp;
        sp.codec = CID_LZ4F;
        sp.param1 = 0;
        size_t consumed = 0;
        if (stage_decode(sp, cur, rem, consumed, unp, opt, &prep.oodle) && consumed > 0 &&
            consumed <= rem && unp.size() > consumed && unp.size() <= kMaxStreamOut) {
          Candidate c;
          c.offset = pos;
          c.old_size = consumed;
          c.new_size = (int64_t)unp.size();
          sp.new_size_hint = c.new_size;
          c.stages.push_back(sp);
          out.push_back(std::move(c));
          next_lz4 = pos + consumed;
        }
      }
      if ((m & SB_ZSTD) && pos >= next_zstd && rem >= 4 && ld32(cur) == 0xFD2FB528u) {
        StageSpec sp;
        sp.codec = CID_ZSTD;
        size_t consumed = 0;
        if (stage_decode(sp, cur, rem, consumed, unp, opt, &prep.oodle) && consumed > 0 &&
            consumed <= rem && unp.size() > consumed && unp.size() <= kMaxStreamOut) {
          Candidate c;
          c.offset = pos;
          c.old_size = consumed;
          c.new_size = (int64_t)unp.size();
          sp.new_size_hint = c.new_size;
          c.stages.push_back(sp);
          out.push_back(std::move(c));
          next_zstd = pos + consumed;
        }
      }
      if ((m & SB_GDEFLATE) && pos >= next_gdeflate && rem >= 8 && cur[1] == 0xFB) {
        size_t consumed = 0;
        if (gdeflate_stream_decode(cur, rem, consumed, unp) && consumed > 0 && consumed <= rem &&
            unp.size() > consumed && unp.size() <= kMaxStreamOut) {
          Candidate c;
          c.offset = pos;
          c.old_size = consumed;
          c.new_size = (int64_t)unp.size();
          StageSpec sp;
          sp.codec = CID_GDEFLATE;
          sp.param1 = 0;
          sp.new_size_hint = c.new_size;
          c.stages.push_back(sp);
          out.push_back(std::move(c));
          next_gdeflate = pos + consumed;
        }
      }
      if ((m & SB_OODLE) && pos >= next_oodle && rem >= 16) {
        size_t csize = 0, dsize = 0;
        int group = 0;
        bool has_crc = false;
        if (oodle_get_si(cur, rem, csize, dsize, group, has_crc) && csize >= 16 && csize <= rem &&
            dsize > 0 && dsize <= kMaxStreamOut) {
          unp.resize(dsize);
          size_t got = prep.oodle.decompress(cur, csize, unp.data(), unp.size());
          if (got > csize && got <= unp.size()) {
            Candidate c;
            c.offset = pos;
            c.old_size = csize;
            c.new_size = (int64_t)got;
            StageSpec sp;
            sp.codec = CID_OODLE;
            sp.param1 = 0;
            sp.param2 = 0;
            sp.new_size_hint = c.new_size;
            c.stages.push_back(sp);
            out.push_back(std::move(c));
            next_oodle = pos + csize;
          }
        }
      }
      if (do_unravel && pos >= next_unravel && rem >= 5 && cur[3] == 0 && cur[2] <= 1) {
        uint32_t bsz = ld32(cur);
        if (bsz > 0 && bsz <= 65800 && (size_t)bsz <= rem - 4) {
          size_t consumed = 0, dsize = 0;
          if (unravel_probe_at(cur, rem, consumed, dsize) && consumed > 0 && dsize > consumed &&
              dsize <= kMaxStreamOut) {
            Candidate c;
            c.offset = pos;
            c.old_size = consumed;
            c.new_size = (int64_t)dsize;
            StageSpec sp;
            sp.codec = CID_UNRAVEL;
            sp.new_size_hint = c.new_size;
            sp.name = "unravel";
            c.stages.push_back(sp);
            out.push_back(std::move(c));
            next_unravel = pos + consumed;
          }
        }
      }
      if ((m & SB_CRILAYLA) && pos >= next_crilayla && rem >= 16u + 0x100u + 1u) {
        size_t stream_len = 0, out_len = 0;
        if (crilayla_quick_check(cur, rem, stream_len, out_len) && out_len > stream_len) {
          size_t consumed = 0;
          if (crilayla_decode(cur, rem, unp, consumed) && consumed == stream_len &&
              unp.size() > consumed && unp.size() <= kMaxStreamOut) {
            Candidate c;
            c.offset = pos;
            c.old_size = consumed;
            c.new_size = (int64_t)unp.size();
            StageSpec sp;
            sp.codec = CID_CRILAYLA;
            sp.param1 = 6;
            sp.new_size_hint = c.new_size;
            sp.name = "crilayla";
            c.stages.push_back(sp);
            out.push_back(std::move(c));
            next_crilayla = pos + consumed;
          }
        }
      }
      pos++;
    }
  }
  // Whole-chunk fallback for standalone codecs when explicitly requested with
  // no enabled .ini / .iniEx / .xtl rules overriding them.
  bool any_ini_enabled = false;
  for (const auto& st : prep.ini.streams)
    if (st.enabled && st.valid) { any_ini_enabled = true; break; }
  if (!any_ini_enabled) {
    for (const auto& sl : prep.ini.stream_lists)
      if (sl.enabled && sl.valid) { any_ini_enabled = true; break; }
  }
  if (!any_ini_enabled) {
    for (const auto& xf : prep.xtl.files)
      if (xf.enabled) { any_ini_enabled = true; break; }
  }
  if (!opt.default_set && !any_ini_enabled && len >= 8 && len <= kMaxStreamOut) {
    struct WholeProbe {
      const char* name;
      uint8_t cid;
      uint32_t param1;
    };
    static const WholeProbe kProbes[] = {
        {"lz4dunia", CID_LZ4DUNIA, 9},
        {"lzo2a", CID_LZO2A, 999},
        {"lzo1c", CID_LZO1C, 999},
    };
    for (const auto& wp : kProbes) {
      if (!family_on(opt, wp.name)) continue;
      Candidate c;
      c.offset = 0;
      c.old_size = len;
      c.new_size = -1;
      StageSpec sp;
      sp.codec = wp.cid;
      sp.param1 = wp.param1;
      sp.name = wp.name;
      c.stages.push_back(std::move(sp));
      c.priority = 40;
      out.push_back(std::move(c));
    }
  }
  // LZO1x: collect end-marker positions (11 00 00) once using memchr, then test
  // each start position against the next marker (avoids O(n^2) rescans).
  if (family_on(opt, "lzo") && len >= 260) {
    std::vector<size_t> markers;
    size_t scan = 0;
    while (scan + 2 < len) {
      const void* hit = memchr(data + scan, 0x11, len - 2 - scan);
      if (!hit) break;
      size_t idx = (size_t)((const uint8_t*)hit - data);
      if (data[idx + 1] == 0x00 && data[idx + 2] == 0x00) markers.push_back(idx);
      scan = idx + 1;
    }
    if (!markers.empty()) {
      std::vector<uint8_t> scratch(16u << 20);
      size_t mi = 0;
      size_t pos = 0;
      while (pos + 257 <= len) {
        while (mi < markers.size() && markers[mi] < pos + 254) mi++;
        if (mi >= markers.size()) break;
        size_t m = markers[mi];
        size_t csize = m + 3 - pos;
        if (csize > 256 && csize <= len - pos && ld16(data + pos) != 0) {
          size_t dsize = 0;
          if (lzo_probe_at(data + pos, csize, scratch, dsize) && dsize > csize &&
              dsize <= scratch.size()) {
            Candidate c;
            c.offset = pos;
            c.old_size = csize;
            c.new_size = (int64_t)dsize;
            StageSpec sp;
            sp.codec = CID_LZO1X;
            sp.param1 = 1;
            sp.new_size_hint = c.new_size;
            c.stages.push_back(sp);
            out.push_back(std::move(c));
            pos += csize;
            continue;
          }
        }
        pos++;
      }
    }
  }
}

// CLI crypto pre-scan: detect known inner compressed streams inside XOR/RC4/AES data.
void scan_crypto_seeds(const Prepared& prep, const uint8_t* data, size_t len,
                       std::vector<Candidate>& out) {
  const Options& opt = prep.opt;
  for (const StageSpec& seed : prep.crypto_seeds) {
    if (seed.codec == CID_XOR || seed.codec == CID_RC4) {
      const std::vector<uint8_t>& key = seed.key;
      if (key.empty()) continue;
      std::vector<uint8_t> ks;
      const uint8_t* keytab = nullptr;
      size_t keylen = key.size();
      if (seed.codec == CID_RC4) {
        ks.assign(len, 0);
        rc4_apply(ks.data(), ks.size(), key.data(), key.size());
        keytab = ks.data();
        keylen = 1;
      } else {
        keytab = key.data();
      }
      size_t pos = 0;
      while (pos + 4 <= len) {
        uint8_t tmp[16];
        size_t tl = std::min<size_t>(len - pos, sizeof(tmp));
        for (size_t i = 0; i < tl; i++) {
          uint8_t k = (seed.codec == CID_RC4) ? keytab[i] : key[i % keylen];
          tmp[i] = (uint8_t)(data[pos + i] ^ k);
        }
        StageSpec inner;
        if (detect_inner_spec(tmp, tl, inner)) {
          size_t remain = len - pos;
          std::vector<uint8_t> plain(remain);
          for (size_t i = 0; i < remain; i++) {
            uint8_t k = (seed.codec == CID_RC4) ? keytab[i] : key[i % keylen];
            plain[i] = (uint8_t)(data[pos + i] ^ k);
          }
          size_t consumed = 0;
          std::vector<uint8_t> unp;
          if (stage_decode(inner, plain.data(), plain.size(), consumed, unp, opt, nullptr) &&
              consumed > 0 && consumed <= remain && unp.size() > consumed &&
              unp.size() <= kMaxStreamOut) {
            Candidate c;
            c.offset = pos;
            c.old_size = consumed;
            c.new_size = (int64_t)unp.size();
            c.stages.push_back(seed);
            inner.new_size_hint = c.new_size;
            c.stages.push_back(inner);
            out.push_back(std::move(c));
            pos += consumed;
            continue;
          }
        }
        pos++;
      }
    } else if (seed.codec == CID_AES) {
      int mode = seed.flags & 3;
      if (seed.key.empty()) continue;
      if (mode == 0 || mode == 1) {
        size_t limit = len >= 16 ? len - 15 : 0;
        if (limit > (2u << 20)) limit = (2u << 20);
        for (size_t pos = 0; pos < limit; pos++) {
          uint8_t blk[16];
          memcpy(blk, data + pos, 16);
          if (!aes_apply(blk, 16, seed.key.data(), seed.key.size(), seed.iv.data(), seed.iv.size(), mode,
                         true))
            continue;
          StageSpec inner;
          if (!detect_inner_spec(blk, 16, inner)) continue;
          std::vector<uint8_t> plain(data + pos, data + len);
          if (!aes_apply(plain.data(), plain.size(), seed.key.data(), seed.key.size(), seed.iv.data(),
                         seed.iv.size(), mode, true))
            continue;
          size_t consumed = 0;
          std::vector<uint8_t> unp;
          if (stage_decode(inner, plain.data(), plain.size(), consumed, unp, opt, nullptr) &&
              consumed > 0 && consumed <= plain.size() && unp.size() > consumed &&
              unp.size() <= kMaxStreamOut) {
            Candidate c;
            c.offset = pos;
            c.old_size = consumed;
            c.new_size = (int64_t)unp.size();
            c.stages.push_back(seed);
            inner.new_size_hint = c.new_size;
            c.stages.push_back(inner);
            out.push_back(std::move(c));
            pos += consumed - 1;
          }
        }
      } else {
        if (!seed.iv.empty()) {
          std::vector<uint8_t> ks(len, 0);
          if (!aes_apply(ks.data(), ks.size(), seed.key.data(), seed.key.size(), seed.iv.data(),
                         seed.iv.size(), 2, true))
            continue;
          size_t pos = 0;
          while (pos + 4 <= len) {
            uint8_t tmp[16];
            size_t tl = std::min<size_t>(len - pos, sizeof(tmp));
            for (size_t i = 0; i < tl; i++) tmp[i] = (uint8_t)(data[pos + i] ^ ks[i]);
            StageSpec inner;
            if (detect_inner_spec(tmp, tl, inner)) {
              size_t remain = len - pos;
              std::vector<uint8_t> plain(remain);
              for (size_t i = 0; i < remain; i++) plain[i] = (uint8_t)(data[pos + i] ^ ks[i]);
              size_t consumed = 0;
              std::vector<uint8_t> unp;
              if (stage_decode(inner, plain.data(), plain.size(), consumed, unp, opt, nullptr) &&
                  consumed > 0 && consumed <= remain && unp.size() > consumed &&
                  unp.size() <= kMaxStreamOut) {
                Candidate c;
                c.offset = pos;
                c.old_size = consumed;
                c.new_size = (int64_t)unp.size();
                c.stages.push_back(seed);
                inner.new_size_hint = c.new_size;
                c.stages.push_back(inner);
                out.push_back(std::move(c));
                pos += consumed;
                continue;
              }
            }
            pos++;
          }
        }
      }
    }
  }
}

bool stage_needs_hint(uint8_t codec) {
  return codec == CID_LZ4B || codec == CID_BSA || codec == CID_UNRAVEL;
}

bool reconstruct_stage_dispatch(const StageRecord& rec, const std::vector<uint8_t>& ext,
                                const std::vector<uint8_t>& cur, std::vector<uint8_t>& out,
                                const Options& opt, Prepared& prep) {
  if (rec.codec == CID_PLUGIN) {
    return prep.plugins.reconstruct_plugin(rec, ext, cur, out, opt);
  }
  if (rec.codec == CID_PRECOMPEXE) {
    return precomp_stage_reconstruct(rec, ext, cur, out, opt, &prep.ini);
  }
  return stage_reconstruct(rec, ext, cur, out, opt, &prep.oodle);
}

bool analyze_one_stage(const StageSpec& spec, const uint8_t* in, size_t in_len, size_t& consumed,
                       std::vector<uint8_t>& unpacked, StageRecord& rec, std::vector<uint8_t>& ext,
                       const Options& opt, Prepared& prep, bool& is_plugin) {
  is_plugin = (spec.codec == CID_PLUGIN || spec.codec == CID_PRECOMPEXE);
  if (spec.codec == CID_PRECOMPEXE) {
    if (!precomp_stage_analyze(spec, in, in_len, consumed, unpacked, rec, ext, opt)) return false;
    return true;
  }
  if (spec.codec == CID_PLUGIN) {
    Candidate tmp;
    tmp.stages.push_back(spec);
    tmp.new_size = -1;
    if (!prep.plugins.analyze_plugin(tmp, in, in_len, unpacked, rec, ext, opt, &prep.oodle))
      return false;
    consumed = in_len;
    return true;
  }
  return stage_analyze(spec, in, in_len, consumed, unpacked, rec, ext, opt, &prep.oodle);
}

struct AcceptedRec {
  size_t offset = 0;
  size_t old_size = 0;
  std::vector<StageRecord> recs;
  std::vector<std::vector<uint8_t>> exts;
  std::vector<uint8_t> unpacked;
  int priority = 0;
};

bool analyze_candidate(const Candidate& cand0, const uint8_t* data, size_t len, const Options& opt,
                       Prepared& prep, AcceptedRec& acc) {
  if (cand0.offset >= len || cand0.stages.empty()) return false;
  size_t off = cand0.offset;
  size_t old = cand0.old_size;
  if (cand0.infer_old_size || old == 0) {
    StageSpec sp = cand0.stages[0];
    if (sp.codec == CID_PLUGIN) return false;
    if (cand0.stages.size() == 1 && cand0.new_size > 0 && sp.new_size_hint < 0)
      sp.new_size_hint = cand0.new_size;
    size_t consumed = 0;
    std::vector<uint8_t> tmp;
    if (!stage_decode(sp, data + off, len - off, consumed, tmp, opt, &prep.oodle) || consumed == 0 ||
        consumed > len - off)
      return false;
    old = consumed;
  }
  if (old == 0 || off + old > len) return false;
  const uint8_t* raw = data + off;
  std::vector<uint8_t> cur(raw, raw + old);
  std::vector<StageRecord> recs;
  std::vector<std::vector<uint8_t>> exts;
  bool has_plugin = false;
  size_t n = cand0.stages.size();
  for (size_t i = 0; i < n; i++) {
    StageSpec sp = cand0.stages[i];
    if (i + 1 == n && cand0.new_size > 0 && sp.new_size_hint < 0)
      sp.new_size_hint = cand0.new_size;
    if (!cand0.explicit_size && sp.codec != CID_PLUGIN && stage_needs_hint(sp.codec) &&
        sp.new_size_hint <= 0) {
      if (i + 1 == n && cand0.new_size > 0)
        sp.new_size_hint = cand0.new_size;
      else
        return false;
    }
    StageRecord rec;
    std::vector<uint8_t> ext, next;
    size_t consumed = 0;
    bool is_plugin = false;
    if (!analyze_one_stage(sp, cur.data(), cur.size(), consumed, next, rec, ext, opt, prep,
                           is_plugin))
      return false;
    if (is_plugin) has_plugin = true;
    if (consumed != cur.size()) return false;
    if (next.size() > kMaxStreamOut) return false;
    recs.push_back(rec);
    exts.push_back(std::move(ext));
    cur.swap(next);
  }
  size_t new_size = cur.size();
  if (new_size == 0) return false;
  if (!(new_size > old || cand0.allow_new_eq_old || has_plugin)) return false;
  // Verify bit-exact reverse reconstruction before accepting.
  std::vector<uint8_t> chk = cur;
  for (size_t i = n; i > 0; i--) {
    std::vector<uint8_t> prev;
    bool ok = false;
    try {
      ok = reconstruct_stage_dispatch(recs[i - 1], exts[i - 1], chk, prev, opt, prep);
    } catch (Error&) {
      ok = false;
    }
    if (!ok) return false;
    if (prev.size() > kMaxStreamOut) return false;
    chk.swap(prev);
  }
  if (chk.size() != old || memcmp(chk.data(), raw, old) != 0) return false;
  acc.offset = off;
  acc.old_size = old;
  acc.recs = std::move(recs);
  acc.exts = std::move(exts);
  acc.unpacked = std::move(cur);
  acc.priority = cand0.priority;
  return true;
}

void scan_data(const uint8_t* data, size_t len, int level, const Options& opt, Prepared& prep,
               std::vector<Candidate>& out) {
  scan_generic(data, len, opt, prep, out);
  if (!opt.crypto_specs.empty() && level == 0) scan_crypto_seeds(prep, data, len, out);
  run_parsers(opt, &prep.oodle, data, len, level, out);
  if (level == 0) {
    for (const auto& st : prep.ini.streams) {
      if (!st.enabled || !st.valid || st.stages.empty()) continue;
      if (st.precomp_whole) continue; // whole-chunk candidate emitted below
      ini_scan_stream(st, data, len, opt, prep.ini.resources, out);
    }
    for (const auto& sl : prep.ini.stream_lists) {
      if (!sl.enabled || !sl.valid || sl.stages.empty()) continue;
      ini_scan_stream_list(sl, data, len, opt, prep.ini.resources, out);
    }
    prep.xtl.scan_chunk(data, len, level, out);
    // Whole-chunk PrecompEXE candidates (standalone declarations and
    // PrecompEXE-only stream sections without a Structure).
    for (const auto& st : prep.ini.streams) {
      if (!st.enabled || !st.valid || !st.precomp_whole || st.stages.empty()) continue;
      if (len == 0) continue;
      Candidate c;
      c.offset = 0;
      c.old_size = len;
      c.new_size = -1;
      c.stages = st.stages;
      c.allow_new_eq_old = true;
      c.explicit_size = true;
      c.priority = 65;
      out.push_back(std::move(c));
    }
    for (const auto& d : prep.ini.precomp_exes) {
      if (!d.standalone || !d.selected || !d.cfg.resolved || d.cfg.exe_path.empty()) continue;
      if (len == 0) continue;
      Candidate c;
      c.offset = 0;
      c.old_size = len;
      c.new_size = -1;
      StageSpec sp;
      sp.codec = CID_PRECOMPEXE;
      sp.name = d.cfg.name;
      sp.precomp = std::make_shared<PrecompExeConfig>(d.cfg);
      c.stages.push_back(std::move(sp));
      c.allow_new_eq_old = true;
      c.explicit_size = true;
      c.priority = 65;
      out.push_back(std::move(c));
    }
  }
  prep.plugins.scan_chunk(data, len, level, out);
}

std::string dedup_key(const uint8_t* data, size_t len) {
  uint8_t buf[24];
  hash_xxh3_128(data, len, buf);
  st64(buf + 16, (uint64_t)len);
  return std::string((const char*)buf, 24);
}

void pack_buffer(const uint8_t* data, size_t len, int level, const Options& opt, Prepared& prep,
                 std::vector<uint8_t>& out, bool& changed);

void emit_literal_record(std::vector<uint8_t>& body, uint32_t& rec_count, const uint8_t* data,
                         size_t n) {
  if (n == 0) return;
  uint8_t hdr[32];
  memset(hdr, 0, sizeof(hdr));
  hdr[0] = 0;
  st16(hdr + 2, 0);
  st32(hdr + 4, (uint32_t)n);
  st32(hdr + 8, (uint32_t)n);
  st32(hdr + 12, 0);
  st64(hdr + 16, 0);
  st32(hdr + 24, 0);
  body.insert(body.end(), hdr, hdr + 32);
  body.insert(body.end(), data, data + n);
  rec_count++;
}

void pack_buffer(const uint8_t* data, size_t len, int level, const Options& opt, Prepared& prep,
                 std::vector<uint8_t>& out, bool& changed) {
  changed = false;
  std::vector<AcceptedRec> accs;
  uint64_t next_id = 1;
  std::map<std::string, uint64_t> dedup_map;
  size_t dedup_total = 0;
  if (level < opt.depth) {
    std::vector<Candidate> cands;
    scan_data(data, len, level, opt, prep, cands);
    std::stable_sort(cands.begin(), cands.end(), [](const Candidate& a, const Candidate& b) {
      if (a.offset != b.offset) return a.offset < b.offset;
      if (a.priority != b.priority) return a.priority > b.priority;
      return a.old_size > b.old_size;
    });
    size_t cursor = 0;
    for (const auto& cand : cands) {
      if (cand.offset < cursor || cand.offset >= len) continue;
      AcceptedRec ar;
      if (!analyze_candidate(cand, data, len, opt, prep, ar)) continue;
      if (ar.offset < cursor) continue;
      cursor = ar.offset + ar.old_size;
      accs.push_back(std::move(ar));
    }
  }
  std::vector<uint8_t> body;
  body.reserve(len + 64);
  uint32_t rec_count = 0;
  size_t pos = 0;
  for (auto& ar : accs) {
    if (ar.offset > pos) emit_literal_record(body, rec_count, data + pos, ar.offset - pos);
    bool dup = false;
    uint64_t dup_id = 0;
    std::string key;
    if (opt.dedup) {
      key = dedup_key(data + ar.offset, ar.old_size);
      auto it = dedup_map.find(key);
      if (it != dedup_map.end()) {
        dup = true;
        dup_id = it->second;
      }
    }
    uint8_t kind = 1;
    std::vector<uint8_t> data_bytes;
    if (dup) {
      kind = 2;
    } else {
      if (level + 1 < opt.depth) {
        std::vector<uint8_t> nested;
        bool nchanged = false;
        pack_buffer(ar.unpacked.data(), ar.unpacked.size(), level + 1, opt, prep, nested, nchanged);
        if (nchanged) {
          kind = 3;
          data_bytes = std::move(nested);
        }
      }
      if (kind == 1) data_bytes = ar.unpacked;
    }
    uint64_t sid = 0;
    if (kind == 2) {
      sid = dup_id;
    } else {
      sid = next_id++;
      if (opt.dedup) {
        if (dedup_total + ar.old_size > kDedupCacheCap) {
          dedup_map.clear();
          dedup_total = 0;
        }
        dedup_map[key] = sid;
        dedup_total += ar.old_size;
      }
    }
    uint32_t ext_total = 0;
    if (kind != 2) {
      for (const auto& e : ar.exts) ext_total += (uint32_t)e.size();
    }
    uint8_t hdr[32];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = kind;
    st16(hdr + 2, (uint16_t)(kind == 2 ? 0 : ar.recs.size()));
    st32(hdr + 4, (uint32_t)ar.old_size);
    st32(hdr + 8, (uint32_t)data_bytes.size());
    st32(hdr + 12, ext_total);
    st64(hdr + 16, sid);
    st32(hdr + 24, 0);
    body.insert(body.end(), hdr, hdr + 32);
    if (kind != 2) {
      for (size_t i = 0; i < ar.recs.size(); i++) {
        const StageRecord& r = ar.recs[i];
        uint8_t m[16];
        m[0] = r.codec;
        m[1] = r.method;
        st16(m + 2, r.flags);
        st32(m + 4, r.param1);
        st32(m + 8, r.param2);
        st32(m + 12, (uint32_t)ar.exts[i].size());
        body.insert(body.end(), m, m + 16);
      }
      for (const auto& e : ar.exts) body.insert(body.end(), e.begin(), e.end());
    }
    body.insert(body.end(), data_bytes.begin(), data_bytes.end());
    rec_count++;
    changed = true;
    pos = ar.offset + ar.old_size;
  }
  if (pos < len) emit_literal_record(body, rec_count, data + pos, len - pos);
  out.clear();
  size_t total = 16 + body.size();
  if (total > kMaxBlockStored) fail(CLS_ERROR_NOT_ENOUGH_MEMORY);
  out.resize(total);
  memcpy(out.data(), "XPK1", 4);
  st32(out.data() + 4, rec_count);
  st32(out.data() + 8, (uint32_t)len);
  st32(out.data() + 12, 0);
  memcpy(out.data() + 16, body.data(), body.size());
}

bool unpack_buffer(const uint8_t* packed, size_t packed_len, bool has_expected, size_t expected,
                   int level, const Options& opt, Prepared& prep, std::vector<uint8_t>& out) {
  out.clear();
  if (level > kMaxNestedDepth) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  if (packed_len < 16) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  if (memcmp(packed, "XPK1", 4) != 0) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  uint32_t rec_count = ld32(packed + 4);
  uint32_t raw_size = ld32(packed + 8);
  uint32_t reserved = ld32(packed + 12);
  if (reserved != 0) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  if (raw_size > kMaxStreamOut) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  if (has_expected && (size_t)raw_size != expected) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  out.reserve(raw_size);
  size_t pos = 16;
  std::map<uint64_t, std::vector<uint8_t>> cache;
  size_t cache_total = 0;
  for (uint32_t ri = 0; ri < rec_count; ri++) {
    if (pos + 32 > packed_len) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    const uint8_t* h = packed + pos;
    pos += 32;
    uint8_t kind = h[0];
    if (h[1] != 0) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    uint16_t stage_count = ld16(h + 2);
    uint32_t old_size = ld32(h + 4);
    uint32_t data_size = ld32(h + 8);
    uint32_t ext_total = ld32(h + 12);
    uint64_t stream_id = ld64(h + 16);
    uint32_t res2 = ld32(h + 24);
    if (res2 != 0 || kind > 3 || stage_count > kMaxStageCount) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    if (old_size == 0 || old_size > kMaxStreamOut) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    if ((size_t)stage_count * 16 > packed_len - pos) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    std::vector<StageRecord> recs;
    uint64_t ext_sum = 0;
    for (uint16_t j = 0; j < stage_count; j++) {
      const uint8_t* m = packed + pos + (size_t)j * 16;
      StageRecord r;
      r.codec = m[0];
      r.method = m[1];
      r.flags = ld16(m + 2);
      r.param1 = ld32(m + 4);
      r.param2 = ld32(m + 8);
      r.ext_size = ld32(m + 12);
      if (r.codec < CID_DEFLATE || r.codec > CID_MAX) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      if (r.method > METH_PATCH) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      ext_sum += r.ext_size;
      recs.push_back(r);
    }
    pos += (size_t)stage_count * 16;
    if (ext_sum != ext_total) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    if ((size_t)ext_total > packed_len - pos) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    std::vector<std::vector<uint8_t>> exts;
    for (uint16_t j = 0; j < stage_count; j++) {
      exts.emplace_back(packed + pos, packed + pos + recs[j].ext_size);
      pos += recs[j].ext_size;
    }
    if ((uint64_t)data_size > packed_len - pos) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    const uint8_t* dat = packed + pos;
    pos += data_size;
    if (kind == 0) {
      if (stage_count != 0 || ext_total != 0 || data_size != old_size)
        fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      if (out.size() + old_size > raw_size) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      out.insert(out.end(), dat, dat + data_size);
    } else if (kind == 2) {
      if (stage_count != 0 || ext_total != 0 || data_size != 0 || stream_id == 0)
        fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      auto it = cache.find(stream_id);
      if (it == cache.end()) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      if (it->second.size() != old_size) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      if (out.size() + old_size > raw_size) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      out.insert(out.end(), it->second.begin(), it->second.end());
    } else {
      if (stage_count == 0 || stream_id == 0 || data_size == 0)
        fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      if (out.size() + old_size > raw_size) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      std::vector<uint8_t> unp;
      if (kind == 1) {
        unp.assign(dat, dat + data_size);
      } else {
        unpack_buffer(dat, data_size, false, 0, level + 1, opt, prep, unp);
      }
      if (unp.size() > kMaxStreamOut) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      std::vector<uint8_t> cur = std::move(unp);
      for (size_t i = stage_count; i > 0; i--) {
        std::vector<uint8_t> prev;
        bool ok = false;
        try {
          ok = reconstruct_stage_dispatch(recs[i - 1], exts[i - 1], cur, prev, opt, prep);
        } catch (Error& e) {
          if (e.code == CLS_ERROR_GENERAL || e.code == CLS_ERROR_NOT_ENOUGH_MEMORY) throw;
          fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        }
        if (!ok) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        if (prev.size() > kMaxStreamOut) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
        cur.swap(prev);
      }
      if (cur.size() != old_size) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      out.insert(out.end(), cur.begin(), cur.end());
      if (cache_total + cur.size() > kDedupCacheCap) {
        cache.clear();
        cache_total = 0;
      }
      cache[stream_id] = cur;
      cache_total += cur.size();
    }
  }
  if (pos != packed_len) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  if ((size_t)raw_size != out.size()) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  return true;
}

bool read_exact_vec(ClsIO& io, size_t n, std::vector<uint8_t>& out) {
  out.clear();
  if (n > kMaxBlockStored) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  out.reserve(std::min<size_t>(n, 1u << 20));
  while (out.size() < n) {
    size_t remain = n - out.size();
    uint32_t want = (uint32_t)std::min<size_t>(remain, 1u << 20);
    std::vector<uint8_t> part;
    int err = 0;
    bool eof = false;
    if (!io.read_chunk(part, want, err, eof)) fail(err);
    if (!part.empty()) out.insert(out.end(), part.begin(), part.end());
    if (eof) {
      if (out.size() != n) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      break;
    }
  }
  if (out.size() != n) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  return true;
}

void write_xtpk_header(ClsIO& io, uint32_t block_size) {
  uint8_t h[kXtpkHeaderSize];
  memset(h, 0, sizeof(h));
  memcpy(h, "XTPK", 4);
  h[4] = kXtpkVersion;
  h[5] = 0;
  st16(h + 6, 0);
  st32(h + 8, block_size);
  st32(h + 12, 0);
  st32(h + 16, kXtpkHeaderSize);
  st32(h + 20, 0);
  st32(h + 24, crc32_calc(h, 24));
  st32(h + 28, 0);
  io.write_all(h, sizeof(h));
}

} // namespace

int engine_prepare(const std::string& param_str, Prepared& p, bool for_decompress) {
  p.opt = Options();
  p.crypto_seeds.clear();
  if (!parse_options(param_str, p.opt)) return CLS_ERROR_INVALID_COMPRESSOR;
  std::vector<std::string> dirs = default_plugin_dirs(p.opt, false);
  bool oloaded = p.oodle.load(p.opt.oodle_path, dirs);
  p.opt.oodle_lib_available = oloaded;
  if (!p.opt.oodle_path.empty() && !oloaded) return CLS_ERROR_INVALID_COMPRESSOR;
  if (p.opt.oodle_explicit && !oloaded) return CLS_ERROR_INVALID_COMPRESSOR;
  if (!for_decompress) {
    if (!p.ini.load(p.opt)) return CLS_ERROR_INVALID_COMPRESSOR;
    if (!p.xtl.load(p.opt, p.ini)) return CLS_ERROR_INVALID_COMPRESSOR;
    p.plugins.load(p.opt, &p.oodle);
    for (const auto& tok : p.opt.selected_names) {
      bool m1 = false, m2 = false, m3 = false;
      p.ini.select_token(tok, m1);
      p.xtl.select_token(tok, m2);
      p.plugins.select_token(tok, m3);
      if (!m1 && !m2 && !m3) return CLS_ERROR_INVALID_COMPRESSOR;
    }
    if (!p.ini.finalize(p.opt)) return CLS_ERROR_GENERAL;
    if (!p.xtl.finalize(p.opt, p.ini)) return CLS_ERROR_GENERAL;
  } else {
    p.decomp_opt = p.opt;
    Options& decomp_opt = p.decomp_opt;
    decomp_opt.db_paths.clear();
    decomp_opt.ini_paths.erase(
        std::remove_if(decomp_opt.ini_paths.begin(), decomp_opt.ini_paths.end(),
                       [](const std::string& path) {
                         return !file_exists(path) && !dir_exists(path);
                       }),
        decomp_opt.ini_paths.end());
    p.ini.load(decomp_opt, false);
    p.plugins.load(decomp_opt, &p.oodle, true);
    for (const auto& tok : decomp_opt.selected_names) {
      bool m1 = false, m3 = false;
      p.ini.select_token(tok, m1);
      p.plugins.select_token(tok, m3);
    }
    p.ini.finalize(decomp_opt);
  }
  for (const auto& cs : p.opt.crypto_specs) {
    StageSpec sp;
    if (!parse_stage_string(cs, sp, p.opt, nullptr, &p.ini.resources))
      return CLS_ERROR_INVALID_COMPRESSOR;
    p.crypto_seeds.push_back(std::move(sp));
  }
  return CLS_OK;
}

void engine_compress(Prepared& p, CLS_CALLBACK* cb, void* inst) {
  ClsIO io(cb, inst);
  const Options& opt = p.opt;
  uint32_t block_size = opt.chunk_size;
  write_xtpk_header(io, block_size);
  uint32_t block_index = 0;
  uint64_t total_size = 0;
  bool eof = false;
  for (;;) {
    std::vector<uint8_t> chunk;
    int err = 0;
    if (!io.read_chunk(chunk, block_size, err, eof)) fail(err);
    if (chunk.empty()) break;
    std::vector<uint8_t> payload;
    bool changed = false;
    pack_buffer(chunk.data(), chunk.size(), 0, opt, p, payload, changed);
    uint8_t bh[kXtpkBlockHeaderSize];
    memset(bh, 0, sizeof(bh));
    memcpy(bh, "XBLK", 4);
    st32(bh + 4, block_index);
    st32(bh + 8, (uint32_t)chunk.size());
    st32(bh + 12, (uint32_t)payload.size());
    st32(bh + 16, 0);
    st32(bh + 20, 0);
    st64(bh + 24, hash_xxh64(chunk.data(), chunk.size()));
    st32(bh + 32, crc32_calc(chunk.data(), chunk.size()));
    st32(bh + 36, 0);
    io.write_all(bh, sizeof(bh));
    io.write_all(payload.data(), payload.size());
    block_index++;
    total_size += chunk.size();
    if (eof) break;
  }
  uint8_t end[kXtpkEndSize];
  memset(end, 0, sizeof(end));
  memcpy(end, "XEND", 4);
  st32(end + 4, block_index);
  st64(end + 8, total_size);
  st32(end + 16, 0);
  st32(end + 20, 0);
  io.write_all(end, sizeof(end));
}

void engine_decompress(Prepared& p, CLS_CALLBACK* cb, void* inst) {
  ClsIO io(cb, inst);
  const Options& opt = p.opt;
  std::vector<uint8_t> hdr;
  read_exact_vec(io, kXtpkHeaderSize, hdr);
  if (memcmp(hdr.data(), "XTPK", 4) != 0) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  if (hdr[4] != kXtpkVersion || hdr[5] != 0) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  if (ld16(hdr.data() + 6) != 0) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  uint32_t block_size = ld32(hdr.data() + 8);
  if (block_size < kMinChunkSize || block_size > kMaxChunkSize)
    fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  if (ld32(hdr.data() + 12) != 0) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  if (ld32(hdr.data() + 16) != kXtpkHeaderSize) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  if (ld32(hdr.data() + 20) != 0) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  if (ld32(hdr.data() + 24) != crc32_calc(hdr.data(), 24)) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  if (ld32(hdr.data() + 28) != 0) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  uint32_t block_index = 0;
  uint64_t total_size = 0;
  for (;;) {
    std::vector<uint8_t> magic;
    read_exact_vec(io, 4, magic);
    if (memcmp(magic.data(), "XEND", 4) == 0) {
      std::vector<uint8_t> rest;
      read_exact_vec(io, kXtpkEndSize - 4, rest);
      uint32_t bc = ld32(rest.data());
      uint64_t ts = ld64(rest.data() + 4);
      if (ld32(rest.data() + 12) != 0 || ld32(rest.data() + 16) != 0)
        fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      if (bc != block_index || ts != total_size) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      std::vector<uint8_t> extra;
      int err = 0;
      bool eof = false;
      if (!io.read_chunk(extra, 1, err, eof)) fail(err);
      if (!extra.empty()) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
      break;
    }
    if (memcmp(magic.data(), "XBLK", 4) != 0) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    std::vector<uint8_t> brest;
    read_exact_vec(io, kXtpkBlockHeaderSize - 4, brest);
    uint32_t idx = ld32(brest.data());
    uint32_t raw_size = ld32(brest.data() + 4);
    uint32_t stored_size = ld32(brest.data() + 8);
    uint32_t flags = ld32(brest.data() + 12);
    uint32_t res1 = ld32(brest.data() + 16);
    uint64_t xxh = ld64(brest.data() + 20);
    uint32_t crc = ld32(brest.data() + 28);
    uint32_t res2 = ld32(brest.data() + 32);
    if (idx != block_index || flags != 0 || res1 != 0 || res2 != 0)
      fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    if (raw_size == 0 || raw_size > block_size) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    if (stored_size < 16 || stored_size > kMaxBlockStored) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    std::vector<uint8_t> payload;
    read_exact_vec(io, stored_size, payload);
    std::vector<uint8_t> raw;
    unpack_buffer(payload.data(), payload.size(), true, raw_size, 0, opt, p, raw);
    if (raw.size() != raw_size) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    if (crc32_calc(raw.data(), raw.size()) != crc) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    if (hash_xxh64(raw.data(), raw.size()) != xxh) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    io.write_all(raw.data(), raw.size());
    block_index++;
    total_size += raw_size;
  }
}

} // namespace xtool
