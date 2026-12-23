// cls-xtool - ports of xtool-plugins parsers (unity, ue3/ue4, bsa, hitman3,
// sr22, spidey, hpk, anvil, daysgone, kakt, madness).
#include "xtool_parsers.hpp"
#include "xtool_oodle.hpp"

#include <cstring>
extern "C" {
#include "lz4.h"
}

namespace xtool {

bool parser_enabled(const Options& opt, const char* name, bool oodle_available) {
  if (opt.default_set) {
    std::string n = name;
    if (n == "anvil" || n == "daysgone" || n == "kakt" || n == "madness") return oodle_available;
    return true;
  }
  return opt.parsers.count(name) > 0;
}

namespace {

StageSpec make_lz4b(int level, int64_t new_hint) {
  StageSpec s;
  s.codec = CID_LZ4B;
  s.param1 = (uint32_t)level;
  s.new_size_hint = new_hint;
  s.name = level > 0 ? "lz4hc" : "lz4";
  return s;
}
StageSpec make_lz4f(int level, uint32_t block_id, int64_t new_hint) {
  StageSpec s;
  s.codec = CID_LZ4F;
  s.param1 = (uint32_t)level;
  s.param2 = block_id & 7u;
  s.new_size_hint = new_hint;
  s.name = "lz4f";
  return s;
}
StageSpec make_oodle(const char* name, int codec_id, int level, int tradeoff, int64_t new_hint) {
  StageSpec s;
  s.codec = CID_OODLE;
  s.param1 = (uint32_t)codec_id;
  int lvl = level;
  if (lvl < 1 || lvl > 9) lvl = 6;
  uint32_t p2 = (uint32_t)(lvl & 0xF);
  if (tradeoff > 0) p2 |= ((uint32_t)(tradeoff & 0x7FF) << 8);
  s.param2 = p2;
  s.new_size_hint = new_hint;
  s.name = name;
  return s;
}
StageSpec make_xor(const uint8_t* key, size_t klen) {
  StageSpec s;
  s.codec = CID_XOR;
  s.key.assign(key, key + klen);
  s.name = "xor";
  return s;
}
StageSpec make_aes_ecb(const std::vector<uint8_t>& key) {
  StageSpec s;
  s.codec = CID_AES;
  s.flags = 0; // ECB
  s.key = key;
  s.name = "aes";
  return s;
}

// ============================ Unity ============================
void parse_unity(const uint8_t* data, size_t len, std::vector<Candidate>& out) {
  if (len < 64) return;
  size_t pos = 0;
  size_t guard = 0;
  while (pos + 8 < len && guard++ < 1000000) {
    // Search for "Unit"
    if (!(data[pos] == 'U' && data[pos + 1] == 'n' && data[pos + 2] == 'i' && data[pos + 3] == 't')) {
      const void* p = memchr(data + pos + 1, 'U', len - pos - 1);
      if (!p) break;
      pos = (size_t)((const uint8_t*)p - data);
      if (pos + 8 >= len) break;
    }
    // "UnityFS\0"
    if (pos + 8 > len || memcmp(data + pos, "UnityFS\0", 8) != 0) {
      pos++;
      continue;
    }
    size_t p1 = 8;
    auto read_cstr = [&](std::string& s) -> bool {
      size_t start = pos + p1;
      while (pos + p1 < len && data[pos + p1] != 0) p1++;
      if (pos + p1 >= len) return false;
      s.assign((const char*)data + start, (pos + p1) - start);
      p1++; // skip NUL
      return true;
    };
    if (p1 + 4 > len - pos) { pos++; continue; }
    uint32_t file_ver = bd32(data + pos + p1);
    p1 += 4;
    std::string sig;
    if (!read_cstr(sig) || sig != "5.x.x") { pos++; continue; }
    std::string verstr;
    if (!read_cstr(verstr)) { pos++; continue; }
    if (p1 + 8 + 4 + 4 + 4 > len - pos) { pos++; continue; }
    uint64_t full_size = bd64(data + pos + p1);
    p1 += 8;
    uint32_t x = bd32(data + pos + p1);
    p1 += 4;
    uint32_t y = bd32(data + pos + p1);
    p1 += 4;
    uint32_t flags = bd32(data + pos + p1);
    p1 += 4;
    if ((flags & 0x3F) != 2 && (flags & 0x3F) != 3) { pos++; continue; }
    if (full_size > len - pos) { pos++; continue; }
    if (file_ver >= 7) p1 = (p1 + 15) & ~(size_t)15;
    if (p1 > len - pos || p1 > full_size) { pos++; continue; }
    if (x == 0 || y == 0 || y > kMaxStreamOut) { pos++; continue; }
    const bool dir_at_end = (flags & 0x80u) != 0;
    size_t meta_off = p1;
    if (dir_at_end) {
      if (x > full_size - p1) { pos++; continue; }
      meta_off = (size_t)(full_size - x);
    } else {
      if (x > len - (pos + p1)) { pos++; continue; }
      p1 += x;
    }
    if (x > len - (pos + meta_off)) { pos++; continue; }
    std::vector<uint8_t> buf(y);
    int r = LZ4_decompress_safe((const char*)data + pos + meta_off, (char*)buf.data(), (int)x, (int)y);
    if (r != (int)y) { pos++; continue; }
    if (buf.size() < 20) { pos++; continue; }
    uint32_t count = bd32(buf.data() + 16);
    if (count > (1u << 24)) { pos++; continue; }
    // Validate directory size: 20 + count*10 <= y
    if (20 + (uint64_t)count * 10 > y) { pos++; continue; }
    uint64_t sum_comp = 0;
    for (uint32_t i = 0; i < count; i++) {
      const uint8_t* e = buf.data() + 20 + (size_t)i * 10;
      sum_comp += bd32(e + 4);
    }
    if (sum_comp > full_size) { pos++; continue; }
    size_t p = 0;
    if (dir_at_end) {
      if (sum_comp > meta_off || p1 > meta_off - sum_comp) { pos++; continue; }
      p = p1;
    } else {
      if (file_ver >= 7 && (flags & 0x200u) != 0) {
        size_t aligned = (p1 + 15) & ~(size_t)15;
        if (aligned <= full_size - sum_comp) p1 = aligned;
      }
      if (sum_comp > full_size - p1) { pos++; continue; }
      p = (size_t)(full_size - sum_comp);
    }
    for (uint32_t i = 0; i < count; i++) {
      const uint8_t* e = buf.data() + 20 + (size_t)i * 10;
      uint32_t new_sz = bd32(e);
      uint32_t old_sz = bd32(e + 4);
      uint16_t bflags = (uint16_t)(((uint16_t)e[8] << 8) | e[9]);
      uint16_t bcomp = bflags & 0x3Fu;
      if ((bcomp == 2 || bcomp == 3) && new_sz > old_sz && old_sz > 0 &&
          p <= len - pos && old_sz <= len - (pos + p) && new_sz <= kMaxStreamOut) {
        Candidate c;
        c.offset = pos + p;
        c.old_size = old_sz;
        c.new_size = new_sz;
        int level = (bcomp == 3) ? 9 : 0;
        c.stages.push_back(make_lz4b(level, (int64_t)new_sz));
        c.explicit_size = true;
        c.priority = 80;
        out.push_back(std::move(c));
      }
      p += old_sz;
    }
    pos = pos + (full_size > 0 ? (size_t)full_size : (p > 0 ? p : 1));
  }
}

// ============================ BSA / Skyrim ============================
void parse_bsa(const uint8_t* data, size_t len, std::vector<Candidate>& out) {
  if (len < 36) return;
  const size_t lsize = len - 36;
  for (size_t pos = 0; pos < lsize; pos++) {
    if (!(data[pos] == 'B' && data[pos + 1] == 'S' && data[pos + 2] == 'A' && data[pos + 3] == 0))
      continue;
    uint32_t version = ld32(data + pos + 4);
    if (version <= 0x67) continue;
    uint32_t folder_off = ld32(data + pos + 8);
    uint32_t flags = ld32(data + pos + 12);
    uint32_t folder_count = ld32(data + pos + 16);
    uint32_t file_count = ld32(data + pos + 20);
    uint32_t total_folder_name_len = ld32(data + pos + 24);
    uint32_t total_file_name_len = ld32(data + pos + 28);
    if (flags & 0x40) continue;
    if (flags & 0x200) continue;
    if (!(flags & 0x4)) continue; // COMPRESSFILES
    uint64_t folders_size = (version >= 0x69) ? 24 : 12;
    uint64_t folder_file_pos = (uint64_t)folder_off + (uint64_t)folder_count * folders_size;
    uint64_t folder_file_blob = (uint64_t)folder_count + total_folder_name_len + (uint64_t)file_count * 16;
    uint64_t end_of_dir = (uint64_t)folder_count * folders_size + folder_file_blob + total_file_name_len;
    if (end_of_dir > len - pos) continue;
    if (folder_file_pos > len - pos) continue;
    if ((uint64_t)folder_off + (uint64_t)folder_count * folders_size > len - pos) continue;
    // PtrStruct2 relative to pos
    uint64_t struct2 = folder_file_pos;
    bool prefix_flag = ((flags & 0x2) != 0) && ((flags & 0x100) != 0);
    for (uint32_t i = 0; i < folder_count; i++) {
      if (struct2 >= len - pos) break;
      if (flags & 0x1) { // PATHNAMES
        uint8_t n = data[pos + struct2];
        struct2 += (uint64_t)n + 1;
        if (struct2 > len - pos) break;
      }
      uint64_t rec = (uint64_t)folder_off + (uint64_t)i * folders_size;
      if (rec + folders_size > len - pos) break;
      uint64_t cnt;
      if (version >= 0x69) cnt = ld64(data + pos + rec + 8);
      else cnt = ld32(data + pos + rec + 8);
      for (uint64_t j = 0; j < cnt; j++) {
        if (struct2 + 16 > len - pos) break;
        uint32_t fsize = ld32(data + pos + struct2 + 8);
        uint32_t foff = ld32(data + pos + struct2 + 12);
        struct2 += 16;
        if (fsize < 16) continue;
        if ((uint64_t)foff + fsize > len - pos) continue;
        const uint8_t* fp = data + pos + foff;
        size_t off = 0;
        if (prefix_flag) {
          size_t plen = (size_t)fp[0] + 1;
          if (plen > fsize) continue;
          off += plen;
        }
        if (off + 4 > fsize) continue;
        uint32_t dsize = ld32(fp + off);
        off += 4;
        if (version >= 0x69) {
          if (off + 11 > fsize) continue;
          off += 11;
        }
        if (off + 4 >= fsize) continue;
        size_t csize = fsize - off - 4;
        if (csize == 0 || dsize == 0 || dsize > kMaxStreamOut) continue;
        Candidate c;
        c.offset = pos + foff;
        c.old_size = fsize;
        c.new_size = dsize;
        StageSpec s;
        s.codec = CID_BSA;
        s.param1 = 9;
        s.bsa_prefix.assign(fp, fp + off);
        s.bsa_trailer.assign(fp + fsize - 4, fp + fsize);
        s.new_size_hint = (int64_t)dsize;
        s.name = "bsa";
        c.stages.push_back(std::move(s));
        c.explicit_size = true;
        c.priority = 80;
        out.push_back(std::move(c));
      }
    }
  }
}

// ============================ Hitman 3 ============================
void parse_hitman3(const uint8_t* data, size_t len, std::vector<Candidate>& out) {
  if (len < 25) return;
  const uint8_t xorkey[8] = {0xDC, 0x45, 0xA6, 0x9C, 0xD3, 0x72, 0x4C, 0xAB};
  const size_t lsize = len - 25;
  for (size_t pos = 0; pos < lsize; pos++) {
    if (ld32(data + pos) != 0x52504B32u) continue;
    if (ld16(data + pos + 11) != 0x7878) continue;
    int32_t count = (int32_t)ld32(data + pos + 13);
    uint32_t tab_off = ld32(data + pos + 17);
    if (count <= 0 || count > 200000) continue;
    if ((uint64_t)pos + 25 + tab_off > len) continue;
    size_t struct1_base = pos + 25;
    if (struct1_base + (uint64_t)count * 20 > len) continue;
    size_t struct2 = pos + 25 + tab_off;
    for (int32_t i = 0; i < count; i++) {
      if (struct2 + 16 > len) break;
      const uint8_t* s1 = data + struct1_base + (size_t)i * 20;
      uint32_t offset = ld32(s1 + 8);
      uint32_t orig = ld32(s1 + 16);
      uint32_t unp = ld32(data + struct2 + 12);
      uint32_t overhead = ld32(data + struct2 + 4);
      struct2 += 24 + (size_t)overhead;
      uint32_t old_size = orig & 0x3FFFFFFFu;
      bool compressed = old_size > 0;
      bool encrypted = (orig & 0x80000000u) != 0;
      uint32_t new_size = unp;
      if (encrypted) {
        if (!compressed) old_size = unp;
        new_size = old_size;
      }
      if (old_size < 256) continue;
      if (new_size == 0 || new_size > kMaxStreamOut) continue;
      if ((uint64_t)pos + offset + old_size > len) continue;
      if (encrypted) {
        Candidate c;
        c.offset = pos + offset;
        c.old_size = old_size;
        if (compressed) {
          c.new_size = unp;
          c.stages.push_back(make_xor(xorkey, sizeof(xorkey)));
          c.stages.push_back(make_lz4b(12, (int64_t)unp));
        } else {
          c.new_size = old_size;
          c.stages.push_back(make_xor(xorkey, sizeof(xorkey)));
          c.allow_new_eq_old = true;
        }
        c.explicit_size = true;
        c.priority = 80;
        out.push_back(std::move(c));
      } else if (compressed) {
        Candidate c;
        c.offset = pos + offset;
        c.old_size = old_size;
        c.new_size = unp;
        c.stages.push_back(make_lz4b(12, (int64_t)unp));
        c.explicit_size = true;
        c.priority = 80;
        out.push_back(std::move(c));
      }
    }
  }
}

// ============================ SR22 ============================
void parse_sr22(const uint8_t* data, size_t len, std::vector<Candidate>& out) {
  if (len < 16) return;
  const size_t lsize = len - 16;
  for (size_t pos = 0; pos < lsize; pos++) {
    if (ld64(data + pos) != 0x1151890ACEull) continue;
    if (pos + 128 > len) continue;
    int32_t stream_count = (int32_t)ld32(data + pos + 20);
    int64_t start_pos = (int64_t)ld64(data + pos + 64);
    if (stream_count <= 0 || stream_count > 100000) continue;
    if ((uint64_t)stream_count * 48 > len - pos - 128) continue;
    if (start_pos <= 0 || (uint64_t)pos + (uint64_t)start_pos > len) continue;
    for (int32_t i = 0; i < stream_count; i++) {
      const uint8_t* s2 = data + pos + 128 + (size_t)i * 48;
      int64_t stream_pos = (int64_t)ld64(s2 + 8);
      int64_t decomp = (int64_t)ld64(s2 + 16);
      int64_t comp = (int64_t)ld64(s2 + 24);
      int32_t block_info = (int32_t)ld32(s2 + 32);
      uint32_t bi = (uint32_t)(block_info - 1);
      int x = 4;
      uint32_t iv = bi >> 17;
      while (iv > 0) { iv >>= 2; x++; }
      if ((uint32_t)(block_info & 0xFF) != 1 || x < 4 || x > 7) continue;
      if (decomp <= comp || comp <= 0 || decomp > (int64_t)kMaxStreamOut) continue;
      int64_t off = (int64_t)pos + start_pos + stream_pos;
      if (off < 0 || (uint64_t)off + (uint64_t)comp > len) continue;
      Candidate c;
      c.offset = (size_t)off;
      c.old_size = (size_t)comp;
      c.new_size = decomp;
      c.stages.push_back(make_lz4f(9, (uint32_t)x, decomp));
      c.explicit_size = true;
      c.priority = 80;
      out.push_back(std::move(c));
    }
    // Original continues scanning after start_pos; skip to avoid duplicates
    size_t next = (size_t)((uint64_t)pos + (uint64_t)start_pos);
    if (next <= pos) next = pos + 1;
    pos = next - 1;
  }
}

// ============================ Spider-Man ============================
void parse_spidey(const uint8_t* data, size_t len, std::vector<Candidate>& out) {
  if (len < 16) return;
  const size_t lsize = len - 16;
  for (size_t pos = 0; pos < lsize; pos++) {
    if (ld64(data + pos) != 0x1000352415344ull) continue;
    if (pos + 32 > len) continue;
    int32_t count = (int32_t)ld32(data + pos + 8);
    int32_t header_size = (int32_t)ld32(data + pos + 12);
    if (count <= 0 || count > 200000 || header_size <= 0) continue;
    size_t p = 32;
    if ((uint64_t)p + (uint64_t)count * 32 > len - pos) continue;
    for (int32_t i = 0; i < count; i++) {
      const uint8_t* s = data + pos + p + (size_t)i * 32;
      int64_t comp_pos = (int64_t)ld64(s + 8);
      int64_t decomp_sz = (int64_t)ld64(s + 0); // placeholder; actual below
      (void)decomp_sz;
      int32_t comp_size = (int32_t)ld32(s + 16);   // DecompSize
      int32_t dsize_field = (int32_t)ld32(s + 20);// CompSize
      int32_t decomp_size = comp_size;
      int32_t compressed_size = dsize_field;
      // Struct fields: DecompPos(i64), CompPos(i64), DecompSize(i32), CompSize(i32), Padding(i64)
      int64_t comp_pos_real = (int64_t)ld64(s + 8);
      (void)comp_pos;
      int64_t off = (int64_t)pos + comp_pos_real;
      if (decomp_size > compressed_size && compressed_size > 0 && decomp_size <= (int32_t)kMaxStreamOut &&
          off >= 0 && (uint64_t)off + (uint64_t)compressed_size <= len) {
        Candidate c;
        c.offset = (size_t)off;
        c.old_size = (size_t)compressed_size;
        c.new_size = decomp_size;
        c.stages.push_back(make_lz4b(0, decomp_size));
        c.explicit_size = true;
        c.priority = 80;
        out.push_back(std::move(c));
      }
    }
    size_t next = pos + (size_t)header_size;
    if (next <= pos) next = pos + 1;
    pos = next - 1;
  }
}

// ============================ HPK ============================
bool lz4_raw_decode_consumed(const uint8_t* src, size_t src_cap, uint8_t* dst, size_t dst_expect,
                             size_t& consumed) {
  consumed = 0;
  size_t ip = 0, op = 0;
  if (dst_expect == 0) return false;
  while (ip < src_cap) {
    uint8_t token = src[ip++];
    size_t litlen = token >> 4;
    if (litlen == 15) {
      uint8_t s;
      do {
        if (ip >= src_cap) return false;
        s = src[ip++];
        litlen += s;
        if (litlen > (1u << 30)) return false;
      } while (s == 255);
    }
    if (litlen > src_cap - ip || litlen > dst_expect - op) return false;
    if (litlen) memcpy(dst + op, src + ip, litlen);
    ip += litlen;
    op += litlen;
    if (op == dst_expect) {
      consumed = ip;
      return true;
    }
    if (ip + 2 > src_cap) return false;
    uint16_t offset = ld16(src + ip);
    ip += 2;
    if (offset == 0 || offset > op) return false;
    size_t matchlen = token & 0x0F;
    if (matchlen == 15) {
      uint8_t s;
      do {
        if (ip >= src_cap) return false;
        s = src[ip++];
        matchlen += s;
        if (matchlen > (1u << 30)) return false;
      } while (s == 255);
    }
    matchlen += 4;
    if (matchlen > dst_expect - op) return false;
    for (size_t i = 0; i < matchlen; i++) dst[op + i] = dst[op + i - offset];
    op += matchlen;
    if (op == dst_expect) {
      consumed = ip;
      return true;
    }
  }
  return false;
}

void parse_hpk(const uint8_t* data, size_t len, std::vector<Candidate>& out) {
  if (len < 16) return;
  const size_t lsize = len - 12;
  for (size_t pos = 0; pos < lsize; pos++) {
    if (ld32(data + pos) != 0x20345A4Cu) continue;
    int32_t isize = (int32_t)ld32(data + pos + 4);
    uint32_t block = ld32(data + pos + 8);
    uint32_t start = ld32(data + pos + 12);
    if (block == 0 || block > 524288 || start < 16 || isize <= 0) continue;
    size_t p = start;
    if (pos + p > len) continue;
    std::vector<uint8_t> buf(block);
    int64_t remaining = isize;
    int guard = 0;
    bool any = false;
    while (remaining > 0 && guard++ < 100000) {
      if (pos + p > len) break;
      uint32_t dsize = (uint32_t)std::min<int64_t>(remaining, (int64_t)block);
      size_t csize = 0;
      if (!lz4_raw_decode_consumed(data + pos + p, len - (pos + p), buf.data(), dsize, csize))
        break;
      if (csize == 0 || p + csize > len - pos) break;
      if (dsize > csize) {
        Candidate c;
        c.offset = pos + p;
        c.old_size = csize;
        c.new_size = dsize;
        c.stages.push_back(make_lz4b(9, (int64_t)dsize));
        c.explicit_size = true;
        c.priority = 80;
        out.push_back(std::move(c));
        any = true;
      }
      p += csize;
      remaining -= dsize;
    }
    if (any) {
      size_t next = pos + p;
      if (next <= pos) next = pos + 1;
      pos = next - 1;
    }
  }
}

// ============================ Unreal Engine 3/4 ============================
void parse_unreal(const uint8_t* data, size_t len, const Options& opt, bool do_ue3, bool do_ue4,
                  std::vector<Candidate>& out) {
  const int64_t kMinSize = 256;
  if (do_ue3) {
    // Method 1: 64-bit header, lzna blocks max 0x20000
    if (len >= 56) {
      const size_t lsize = len - 56;
      for (size_t pos = 0; pos < lsize; pos++) {
        if (ld64(data + pos) != 0x000000009E2A83C1ull) continue;
        if (ld64(data + pos + 8) != 0x0000000000020000ull) continue;
        int64_t csize = (int64_t)ld64(data + pos + 16);
        int64_t dsize = (int64_t)ld64(data + pos + 24);
        if (csize <= 0 || dsize <= 0 || dsize > (int64_t)kMaxStreamOut * 4) continue;
        int64_t a = 0, b = 0;
        size_t block_count = 0;
        size_t stream_pos = 32;
        bool bad = false;
        while (b < dsize) {
          if (pos + 32 + (block_count + 1) * 16 > len) { bad = true; break; }
          const uint8_t* e = data + pos + 32 + block_count * 16;
          int64_t ec = (int64_t)ld64(e);
          int64_t ed = (int64_t)ld64(e + 8);
          if (ed > 0x20000 || ec <= 0 || ed <= 0) { bad = true; break; }
          a += ec;
          b += ed;
          block_count++;
          stream_pos += 16;
          if (block_count > 1000000) { bad = true; break; }
        }
        if (bad || a != csize || b != dsize) continue;
        if (pos + stream_pos + (uint64_t)csize > len) continue;
        for (size_t i = 0; i < block_count; i++) {
          const uint8_t* e = data + pos + 32 + i * 16;
          uint64_t ec = ld64(e);
          uint64_t ed = ld64(e + 8);
          if (pos + stream_pos + ec > len) break;
          if (ed > ec && ed <= kMaxStreamOut) {
            Candidate c;
            c.offset = pos + stream_pos;
            c.old_size = (size_t)ec;
            c.new_size = (int64_t)ed;
            c.stages.push_back(make_oodle("lzna", 7, 7, -1, (int64_t)ed));
            c.explicit_size = true;
            c.priority = 80;
            out.push_back(std::move(c));
          }
          stream_pos += (size_t)ec;
        }
        size_t next = pos + stream_pos;
        if (next <= pos) next = pos + 1;
        pos = next - 1;
      }
    }
    // Method 2: 32-bit header, leviathan blocks max 0x40000
    if (len >= 28) {
      const size_t lsize = len - 28;
      for (size_t pos = 0; pos < lsize; pos++) {
        if (ld32(data + pos) != 0x9E2A83C1u) continue;
        if (ld32(data + pos + 4) != 0x00040000u) continue;
        int32_t csize = (int32_t)ld32(data + pos + 8);
        int32_t dsize = (int32_t)ld32(data + pos + 12);
        if (csize <= 0 || dsize <= 0 || dsize > (int32_t)kMaxStreamOut * 4) continue;
        int64_t a = 0, b = 0;
        size_t block_count = 0;
        size_t stream_pos = 16;
        bool bad = false;
        while (b < dsize) {
          if (pos + 16 + (block_count + 1) * 8 > len) { bad = true; break; }
          const uint8_t* e = data + pos + 16 + block_count * 8;
          int32_t ec = (int32_t)ld32(e);
          int32_t ed = (int32_t)ld32(e + 4);
          if (ed > 0x40000 || ec <= 0 || ed <= 0) { bad = true; break; }
          a += ec;
          b += ed;
          block_count++;
          stream_pos += 8;
          if (block_count > 1000000) { bad = true; break; }
        }
        if (bad || a != csize || b != dsize) continue;
        if (pos + stream_pos + (uint64_t)csize > len) continue;
        for (size_t i = 0; i < block_count; i++) {
          const uint8_t* e = data + pos + 16 + i * 8;
          uint32_t ec = ld32(e);
          uint32_t ed = ld32(e + 4);
          if (pos + stream_pos + ec > len) break;
          if (ed > ec && ed <= kMaxStreamOut) {
            Candidate c;
            c.offset = pos + stream_pos;
            c.old_size = ec;
            c.new_size = (int64_t)ed;
            c.stages.push_back(make_oodle("leviathan", 13, 4, -1, (int64_t)ed));
            c.explicit_size = true;
            c.priority = 80;
            out.push_back(std::move(c));
          }
          stream_pos += ec;
        }
        size_t next = pos + stream_pos;
        if (next <= pos) next = pos + 1;
        pos = next - 1;
      }
    }
  }
  if (do_ue4) {
    std::vector<uint8_t> key;
    if (opt.has_ue4_key && !opt.ue4_key.empty()) key = opt.ue4_key;
    else key.assign(32, 0);
    if (key.size() != 16 && key.size() != 24 && key.size() != 32) key.assign(32, 0);
    if (len < 45) return;
    const size_t lsize = len - 45;
    for (size_t pos = 0; pos < lsize; pos++) {
      if (ld64(data + pos) != 0) continue;
      int64_t csize = (int64_t)ld64(data + pos + 8);
      int64_t dsize = (int64_t)ld64(data + pos + 16);
      if (csize < kMinSize || csize > dsize || dsize <= 0) continue;
      if (csize > (int64_t)kMaxStreamOut) continue;
      // CompressionType24 at +25..27
      bool type24_zero = (data[pos + 25] == 0 && data[pos + 26] == 0 && data[pos + 27] == 0);
      int hdr_case = type24_zero ? 1 : 2;
      int64_t block_count = 0;
      size_t stream_pos = 0;
      uint32_t compression_type = 0;
      const uint8_t* hash_ptr = nullptr;
      if (hdr_case == 1) {
        if (pos + 48 > len) continue;
        compression_type = data[pos + 24];
        hash_ptr = data + pos + 28;
        if (compression_type == 0) {
          if (csize != dsize) continue;
          stream_pos = 48 + 5;
        } else {
          block_count = (int32_t)ld32(data + pos + 48);
          if (block_count < 0 || block_count > (int64_t)(len - pos) / 16) continue;
          stream_pos = 48 + 4 + (size_t)block_count * 16 + 5;
        }
      } else {
        compression_type = data[pos + 24];
        hash_ptr = data + pos + 25;
        if (compression_type == 0) {
          if (csize != dsize) continue;
          stream_pos = 45 + 5;
        } else {
          block_count = (int32_t)ld32(data + pos + 45);
          if (block_count < 0 || block_count > (int64_t)(len - pos) / 16) continue;
          stream_pos = 45 + 4 + (size_t)block_count * 16 + 5;
        }
      }
      if (stream_pos < 5) continue;
      if ((uint64_t)pos + stream_pos + (uint64_t)csize > len) continue;
      uint8_t encrypted = data[pos + stream_pos - 5];
      int32_t block_size = (int32_t)ld32(data + pos + stream_pos - 4);
      if (encrypted != 1) continue;
      if (!((block_size >= 64 && block_size <= 0x100000) || (int64_t)compression_type == (int64_t)block_size))
        continue;
      uint8_t digest[20];
      sha1_calc(data + pos + stream_pos, (size_t)csize, digest);
      if (memcmp(digest, hash_ptr, 20) != 0) continue;
      Candidate c;
      c.offset = pos + stream_pos;
      c.old_size = (size_t)csize;
      c.new_size = csize;
      c.stages.push_back(make_aes_ecb(key));
      c.allow_new_eq_old = true;
      c.explicit_size = true;
      c.priority = 80;
      out.push_back(std::move(c));
      pos = pos + stream_pos + (size_t)csize - 1;
    }
  }
}

// ============================ Anvil ============================
void parse_anvil(const uint8_t* data, size_t len, std::vector<Candidate>& out) {
  if (len < 19) return;
  const size_t lsize = len - 16;
  for (size_t pos = 0; pos < lsize && pos + 19 <= len; pos++) {
    if (ld64(data + pos) != 0x1004FA9957FBAA33ull) continue;
    int16_t version = (int16_t)ld16(data + pos + 8);
    uint8_t codec = data[pos + 10];
    uint16_t w17 = ld16(data + pos + 17);
    int32_t C = (w17 > 0) ? (int16_t)ld16(data + pos + 15) : (int32_t)ld32(data + pos + 15);
    if (C < 0 || C > 200000) continue;
    if (version != 1 && version != 2 && version != 3) continue;
    int64_t p1 = 15, p2 = 15;
    if (version == 1) {
      if (w17 == 0) p1 += 2;
      p1 += (int64_t)C * 4;
      p1 += 2;
    } else {
      p1 += (int64_t)C * 8;
      p1 += 4;
    }
    if (w17 == 0 && version == 1) p2 += 2;
    bool bad = false;
    for (int32_t y = 0; y < C; y++) {
      p1 += 4;
      int64_t newsz = 0, oldsz = 0;
      if (version == 1) {
        p2 += 2;
        if (pos + p2 + 2 > len) { bad = true; break; }
        newsz = (uint16_t)ld16(data + pos + p2);
        p2 += 2;
        if (pos + p2 + 2 > len) { bad = true; break; }
        oldsz = (uint16_t)ld16(data + pos + p2);
      } else {
        p2 += 4;
        if (pos + p2 + 4 > len) { bad = true; break; }
        newsz = (int32_t)ld32(data + pos + p2);
        p2 += 4;
        if (pos + p2 + 4 > len) { bad = true; break; }
        oldsz = (int32_t)ld32(data + pos + p2);
      }
      if (newsz > oldsz && oldsz > 0 && pos + p1 + (uint64_t)oldsz <= len &&
          newsz <= (int64_t)kMaxStreamOut) {
        if (codec == 0 || codec == 1) {
          Candidate c;
          c.offset = pos + (size_t)p1;
          c.old_size = (size_t)oldsz;
          c.new_size = newsz;
          StageSpec s;
          s.codec = CID_LZO1X;
          s.param1 = 1;
          s.new_size_hint = newsz;
          s.name = "lzo1x";
          c.stages.push_back(std::move(s));
          c.explicit_size = true;
          c.priority = 80;
          out.push_back(std::move(c));
        } else if (codec == 8) {
          Candidate c;
          c.offset = pos + (size_t)p1;
          c.old_size = (size_t)oldsz;
          c.new_size = newsz;
          int lvl = (version == 2) ? 6 : 7;
          c.stages.push_back(make_oodle("mermaid", 9, lvl, -1, newsz));
          c.explicit_size = true;
          c.priority = 80;
          out.push_back(std::move(c));
        }
      }
      if (oldsz < 0) { bad = true; break; }
      p1 += oldsz;
    }
    if (bad) continue;
    size_t next = pos + (size_t)std::max<int64_t>(p1, 1);
    if (next <= pos) next = pos + 1;
    pos = next - 1;
  }
}

// ============================ Days Gone ============================
void parse_daysgone(const uint8_t* data, size_t len, std::vector<Candidate>& out) {
  if (len < 56) return;
  const size_t lsize = len - 28;
  for (size_t pos = 0; pos < lsize; pos++) {
    if (ld64(data + pos) != 0) continue;
    if (ld32(data + pos + 24) != 4) continue;
    int64_t total_csize = (int64_t)ld64(data + pos + 8);
    int64_t total_dsize = (int64_t)ld64(data + pos + 16);
    (void)total_csize;
    int32_t count = (int32_t)ld32(data + pos + 48);
    if (count <= 0 || count > 100000) continue;
    uint64_t need = 52 + (uint64_t)count * 16 + 5;
    if (need > len - pos) continue;
    int32_t max_block = (int32_t)ld32(data + pos + 52 + (uint64_t)count * 16 + 1);
    if (max_block <= 0) continue;
    int64_t start_pos = 52 + (int64_t)count * 16 + 5;
    int64_t rem_d = total_dsize;
    for (int32_t i = 0; i < count; i++) {
      const uint8_t* e = data + pos + 52 + (size_t)i * 16;
      int64_t st = (int64_t)ld64(e);
      int64_t en = (int64_t)ld64(e + 8);
      int64_t old_sz = en - st;
      int64_t new_sz = std::min<int64_t>(max_block, rem_d);
      if (rem_d < 0) break;
      if (old_sz > 0 && new_sz > old_sz && (uint64_t)(pos + start_pos) + (uint64_t)old_sz <= len &&
          new_sz <= (int64_t)kMaxStreamOut) {
        Candidate c;
        c.offset = pos + (size_t)start_pos;
        c.old_size = (size_t)old_sz;
        c.new_size = new_sz;
        c.stages.push_back(make_oodle("kraken", 8, 4, 384, new_sz));
        c.explicit_size = true;
        c.priority = 80;
        out.push_back(std::move(c));
      }
      start_pos += old_sz;
      rem_d -= new_sz;
    }
    // Original advances Pos by 28 after processing
    size_t next = pos + 28;
    if (next <= pos) next = pos + 1;
    pos = next - 1;
  }
}

// ============================ KAKT ============================
void parse_kakt(const uint8_t* data, size_t len, std::vector<Candidate>& out) {
  const size_t kStructSize = 72;
  if (len < kStructSize) return;
  const size_t lsize = len - kStructSize;
  for (size_t pos = 0; pos < lsize; pos++) {
    if (ld64(data + pos) != 0x656C646F6Full) continue;
    if ((int32_t)ld32(data + pos + 24) != 0x0D) continue;
    int64_t decomp_size = (int64_t)ld64(data + pos + 32);
    int32_t stream_count = (int32_t)ld32(data + pos + 48);
    int32_t block_size = (int32_t)ld32(data + pos + 52);
    if (stream_count <= 0 || stream_count > 200000 || block_size <= 0 || decomp_size <= 0) continue;
    if (pos + kStructSize + (uint64_t)stream_count * 4 > len) continue;
    int64_t p1 = (int64_t)kStructSize;
    int64_t p2 = (int64_t)kStructSize + (int64_t)stream_count * 4;
    int64_t y = decomp_size;
    bool bad = false;
    for (int32_t i = 0; i < stream_count; i++) {
      if (pos + (uint64_t)p1 + 4 > len) { bad = true; break; }
      uint32_t old_sz = ld32(data + pos + p1);
      p1 += 4;
      int64_t new_sz = std::min<int64_t>(y, block_size);
      if (y <= 0) { bad = true; break; }
      if (new_sz > (int64_t)old_sz && old_sz > 0 && pos + (uint64_t)p2 + old_sz <= len &&
          new_sz <= (int64_t)kMaxStreamOut) {
        Candidate c;
        c.offset = pos + (size_t)p2;
        c.old_size = old_sz;
        c.new_size = new_sz;
        c.stages.push_back(make_oodle("leviathan", 13, 6, -1, new_sz));
        c.explicit_size = true;
        c.priority = 80;
        out.push_back(std::move(c));
      }
      p2 += old_sz;
      y -= new_sz;
    }
    if (bad) continue;
    size_t next = pos + (size_t)std::max<int64_t>(p2, 1);
    if (next <= pos) next = pos + 1;
    pos = next - 1;
  }
}

// ============================ Madness ============================
void parse_madness(const uint8_t* data, size_t len, std::vector<Candidate>& out) {
  static const char* const kKeys[18] = {
      "N5[Z)XD^w{1u_b]?2@HTA4", "VbU4H!GZfYVdXAY+6(muS4", "vNva6iM!Cj3DWbVf0OKA0v",
      "5B{7NUE~)Q-e+8V%HA24*i", "OdcerxQtQJIbxoLBKV7pPe", "dGfOiCdfS2MlHVUzyzcHIe",
      "Pjr6*b6#*?qw{LqzO?1HS$", "Ekkug2CwAhYQJ2hvnpFsB1", "ZugTkzkOXWoYTvqXpDLJtn",
      "5RHFHER9G72eQGlkxhFMln", "0hwDZ1$s(yPZ]t@BLDJVq8", "}Z.c+lk%3jY8p4QC0_2`x6",
      "4AmRyL4lJJcBVs7r6vjOvW", "WK8wQXRqWpSwGYZCSxxIvo", "yX#jkHDet]t?*3SMniL68!",
      "9x+Q0xg+v69.f|b-PKD2kD", "Fk|?mR[1QDfK6(r$-*y]{b", "EVjo6FF{6Qdp[w|_,f`KV$]"};
  const int kMinSize = 256;
  if (len < (size_t)kMinSize + 2) return;
  for (int j = 0; j < 18; j++) {
    const uint8_t* kp = (const uint8_t*)kKeys[j];
    size_t klen = strlen(kKeys[j]);
    uint8_t hdr[2] = {0x78, 0x9C};
    rc4_apply(hdr, 2, kp, klen);
    std::vector<size_t> positions;
    size_t search = 0;
    while (search + 2 <= len) {
      const void* p = memchr(data + search, hdr[0], len - search - 1);
      if (!p) break;
      size_t ppos = (size_t)((const uint8_t*)p - data);
      if (ppos >= len - 1) break;
      if (data[ppos + 1] == hdr[1] && ppos + kMinSize <= len) {
        // Validate zlib prefix after RC4 decryption
        std::vector<uint8_t> probe(kMinSize);
        memcpy(probe.data(), data + ppos, kMinSize);
        rc4_apply(probe.data(), probe.size(), kp, klen);
        // Check zlib header validity first, then test full prefix decode cleanly
        if (probe[0] == 0x78 && (((probe[0] << 8) | probe[1]) % 31) == 0 && !(probe[1] & 0x20)) {
          positions.push_back(ppos);
        }
      }
      search = ppos + 1;
    }
    for (size_t xi = 0; xi < positions.size(); xi++) {
      size_t ppos = positions[xi];
      size_t ssize = len - ppos;
      if (ssize < (size_t)kMinSize) continue;
      std::vector<uint8_t> buf(ssize);
      memcpy(buf.data(), data + ppos, ssize);
      rc4_apply(buf.data(), ssize, kp, klen);
      std::vector<uint8_t> unpacked;
      size_t consumed = 0;
      if (!deflate_wrap_decode(WRAP_ZLIB, buf.data(), buf.size(), unpacked, consumed)) continue;
      if (consumed < (size_t)kMinSize) continue;
      if (unpacked.size() <= consumed) continue;
      Candidate c;
      c.offset = ppos;
      c.old_size = consumed;
      c.new_size = (int64_t)unpacked.size();
      StageSpec s1;
      s1.codec = CID_RC4;
      s1.key.assign(kp, kp + klen);
      s1.name = "rc4";
      StageSpec s2;
      s2.codec = CID_DEFLATE;
      s2.flags = WRAP_ZLIB;
      s2.param1 = 0;
      s2.new_size_hint = (int64_t)unpacked.size();
      s2.name = "zlib";
      c.stages.push_back(std::move(s1));
      c.stages.push_back(std::move(s2));
      c.explicit_size = true;
      c.priority = 80;
      out.push_back(std::move(c));
    }
  }
}

} // namespace

void run_parsers(const Options& opt, OodleLib* oodle, const uint8_t* data, size_t len, int depth,
                 std::vector<Candidate>& out) {
  (void)depth;
  bool oodle_avail = (oodle && oodle->loaded());
  if (parser_enabled(opt, "unity", oodle_avail)) parse_unity(data, len, out);
  if (parser_enabled(opt, "bsa", oodle_avail)) parse_bsa(data, len, out);
  if (parser_enabled(opt, "hitman3", oodle_avail)) parse_hitman3(data, len, out);
  if (parser_enabled(opt, "sr22", oodle_avail)) parse_sr22(data, len, out);
  if (parser_enabled(opt, "spidey", oodle_avail)) parse_spidey(data, len, out);
  if (parser_enabled(opt, "hpk", oodle_avail)) parse_hpk(data, len, out);
  bool ue3 = parser_enabled(opt, "ue3", oodle_avail);
  bool ue4 = parser_enabled(opt, "ue4", oodle_avail);
  if (ue3 || ue4) parse_unreal(data, len, opt, ue3, ue4, out);
  if (oodle_avail) {
    if (parser_enabled(opt, "anvil", oodle_avail)) parse_anvil(data, len, out);
    if (parser_enabled(opt, "daysgone", oodle_avail)) parse_daysgone(data, len, out);
    if (parser_enabled(opt, "kakt", oodle_avail)) parse_kakt(data, len, out);
    if (parser_enabled(opt, "madness", oodle_avail)) parse_madness(data, len, out);
  }
}

} // namespace xtool
