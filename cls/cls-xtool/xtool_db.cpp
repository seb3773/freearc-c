// cls-xtool - .xtl pattern/stream database loader and scanner (PrecompSearch port).
#include "xtool_db.hpp"
#include "xtool_precomp.hpp"

#include <limits>

namespace xtool {
namespace {

bool parse_xtl_bytes(const std::vector<uint8_t>& raw, std::vector<XtlRecord>& out) {
  out.clear();
  if (raw.size() < 4) return false;
  if (ld32(raw.data()) != kXtlMagic) return false;
  size_t pos = 4;
  const size_t n = raw.size();
  while (pos < n) {
    if (n - pos < 16) return false;
    XtlRecord r;
    r.search_int1 = ld32(raw.data() + pos);
    r.search_int2 = ld32(raw.data() + pos + 4);
    r.hash = ld32(raw.data() + pos + 8);
    uint32_t hash_cnt = ld32(raw.data() + pos + 12);
    pos += 16;
    if (hash_cnt > 1000000u || (uint64_t)hash_cnt * 8u > n - pos) return false;
    r.hash_list.resize(hash_cnt);
    for (uint32_t i = 0; i < hash_cnt; i++) {
      r.hash_list[i].size = (int32_t)ld32(raw.data() + pos);
      r.hash_list[i].crc = ld32(raw.data() + pos + 4);
      pos += 8;
    }
    if (n - pos < 4) return false;
    uint32_t codec_len = ld32(raw.data() + pos);
    pos += 4;
    if (codec_len > 65536u || codec_len > n - pos) return false;
    r.codec_str.assign(reinterpret_cast<const char*>(raw.data() + pos), codec_len);
    r.codec_str = trim_str(r.codec_str);
    pos += codec_len;
    if (n - pos < 4) return false;
    uint32_t entry_cnt = ld32(raw.data() + pos);
    pos += 4;
    if (entry_cnt > 50000000u || (uint64_t)entry_cnt * 20u > n - pos) return false;
    r.entries.resize(entry_cnt);
    for (uint32_t i = 0; i < entry_cnt; i++) {
      const uint8_t* ep = raw.data() + pos;
      r.entries[i].position = (int64_t)ld64(ep);
      r.entries[i].old_size = (int32_t)ld32(ep + 8);
      r.entries[i].new_size = (int32_t)ld32(ep + 12);
      r.entries[i].depth_size = (int32_t)ld32(ep + 16);
      pos += 20;
    }
    out.push_back(std::move(r));
  }
  return true;
}

bool ends_with_xtl(const std::string& base_lower) {
  return base_lower.size() >= 4 && base_lower.substr(base_lower.size() - 4) == ".xtl";
}

} // namespace

bool XtlDB::load(const Options& opt, const IniDB& ini) {
  files.clear();
  buckets.clear();

  struct CandPath {
    std::string path;
    bool explicit_inc;
  };
  std::vector<CandPath> list;
  auto add_file = [&](const std::string& p, bool expl) {
    for (auto& existing : list) {
      if (existing.path == p) {
        if (expl) existing.explicit_inc = true;
        return;
      }
    }
    list.push_back({p, expl});
  };
  auto scan_dir = [&](const std::string& dir, bool expl) {
    std::vector<std::string> entries = list_directory(dir);
    for (const auto& e : entries) {
      if (ends_with_xtl(to_lower(path_basename(e)))) add_file(e, expl);
    }
  };

  for (const auto& p : opt.db_paths) {
    if (dir_exists(p)) scan_dir(p, true);
    else if (file_exists(p)) add_file(p, true);
    else return false;
  }
  std::vector<std::string> dirs = default_plugin_dirs(opt);
  for (const auto& d : ini.ini_dirs) {
    bool seen = false;
    for (const auto& x : dirs)
      if (x == d) { seen = true; break; }
    if (!seen) dirs.push_back(d);
  }
  for (const auto& d : dirs) scan_dir(d, false);

  for (const auto& cp : list) {
    std::vector<uint8_t> raw;
    if (!read_file_bytes(cp.path, raw)) {
      if (cp.explicit_inc) return false;
      continue;
    }
    std::vector<XtlRecord> recs;
    if (!parse_xtl_bytes(raw, recs)) {
      if (cp.explicit_inc) return false;
      continue;
    }
    XtlFile xf;
    xf.path = cp.path;
    xf.stem = path_stem(cp.path);
    xf.explicitly_included = cp.explicit_inc;
    xf.enabled = cp.explicit_inc;
    xf.records = std::move(recs);
    files.push_back(std::move(xf));
  }

  for (const auto& tok_raw : opt.selected_names) {
    std::string tok = to_lower(trim_str(tok_raw));
    if (tok.empty()) continue;
    for (auto& xf : files) {
      if (tok == to_lower(xf.stem) || tok == to_lower(path_basename(xf.path)))
        xf.enabled = true;
    }
  }
  return true;
}

bool XtlDB::finalize(const Options& opt, const IniDB& ini) {
  bool failed = false;
  auto find_decl = [&](const std::string& name) -> const PrecompExeDecl* {
    for (const auto& d : ini.precomp_exes) {
      for (const auto& n : d.names)
        if (iequals(n, name)) return &d;
    }
    return nullptr;
  };

  bool any_enabled = false;
  for (auto& xf : files) {
    if (!xf.enabled) continue;
    any_enabled = true;
    for (auto& rec : xf.records) {
      rec.stages.clear();
      rec.valid = false;
      if (rec.codec_str.empty() || rec.entries.empty()) continue;
      std::vector<std::string> parts;
      size_t p = 0;
      while (p <= rec.codec_str.size()) {
        size_t q = rec.codec_str.find('/', p);
        if (q == std::string::npos) q = rec.codec_str.size();
        std::string part = trim_str(rec.codec_str.substr(p, q - p));
        if (!part.empty()) parts.push_back(part);
        if (q == rec.codec_str.size()) break;
        p = q + 1;
      }
      if (parts.empty()) continue;
      bool ok = true;
      for (const auto& part : parts) {
        std::string low = to_lower(part);
        const PrecompExeDecl* decl = find_decl(low);
        if (!decl && (low == "precomp" || low == "precompexe" || low == "precompcli" || low == "cli")) {
          for (const auto& d : ini.precomp_exes) {
            if (d.standalone) { decl = &d; break; }
          }
        }
        StageSpec spec;
        if (decl) {
          auto cfg = std::make_shared<PrecompExeConfig>(decl->cfg);
          if (!precomp_resolve(*cfg, opt, ini.ini_dirs)) {
            failed = true;
            ok = false;
            break;
          }
          spec.codec = CID_PRECOMPEXE;
          spec.name = low;
          spec.precomp = cfg;
          rec.stages.push_back(std::move(spec));
          continue;
        }
        if (!parse_stage_string(part, spec, opt, nullptr, &ini.resources)) {
          ok = false;
          break;
        }
        rec.stages.push_back(std::move(spec));
      }
      if (ok && !rec.stages.empty()) rec.valid = true;
      else rec.stages.clear();
    }
  }

  buckets.clear();
  if (any_enabled) {
    buckets.resize(65536);
    for (size_t fi = 0; fi < files.size(); fi++) {
      if (!files[fi].enabled) continue;
      for (size_t ri = 0; ri < files[fi].records.size(); ri++) {
        const XtlRecord& rec = files[fi].records[ri];
        if (!rec.valid || rec.stages.empty()) continue;
        uint16_t b = (uint16_t)(rec.search_int1 & 0xFFFFu);
        buckets[b].push_back({fi, ri});
      }
    }
  }
  return !failed;
}

bool XtlDB::select_token(const std::string& tok_raw, bool& matched) {
  matched = false;
  std::string tok = to_lower(trim_str(tok_raw));
  if (tok.empty()) return false;
  for (auto& xf : files) {
    if (tok == to_lower(xf.stem) || tok == to_lower(path_basename(xf.path))) {
      xf.enabled = true;
      matched = true;
    }
  }
  return matched;
}

void XtlDB::scan_chunk(const uint8_t* data, size_t len, int level,
                       std::vector<Candidate>& out) const {
  if (level != 0 || buckets.empty() || len < kXtlMinSize2) return;
  size_t limit = len - kXtlMinSize2;
  for (size_t pos = 0; pos <= limit; pos++) {
    uint16_t key16 = ld16(data + pos);
    const auto& list = buckets[key16];
    if (list.empty()) continue;

    bool crc64_done = false;
    uint32_t crc64 = 0;
    uint32_t w0 = ld32(data + pos);
    uint32_t w1 = ld32(data + pos + kXtlMinSize2 - 4);

    for (const auto& ref : list) {
      const XtlRecord& rec = files[ref.file_idx].records[ref.rec_idx];
      if (w0 != rec.search_int1 || w1 != rec.search_int2) continue;
      if (!crc64_done) {
        crc64 = crc32_calc(data + pos, kXtlMinSize2, 0);
        crc64_done = true;
      }
      if (crc64 != rec.hash) continue;

      bool h_ok = true;
      size_t off = pos;
      for (const auto& hb : rec.hash_list) {
        if (hb.size <= 0) { h_ok = false; break; }
        if ((size_t)hb.size > len - off) break;
        if (crc32_calc(data + off, (size_t)hb.size, 0) != hb.crc) {
          h_ok = false;
          break;
        }
        off += (size_t)hb.size;
      }
      if (!h_ok) continue;

      for (const auto& e : rec.entries) {
        if (e.old_size <= 0) continue;
        int64_t abs_pos = (int64_t)pos + e.position;
        if (abs_pos < 0 || (uint64_t)abs_pos > len ||
            (uint64_t)e.old_size > len - (uint64_t)abs_pos)
          continue;
        if (e.new_size < 0 || e.new_size > (int32_t)kMaxStreamOut) continue;
        Candidate c;
        c.offset = (size_t)abs_pos;
        c.old_size = (size_t)e.old_size;
        c.new_size = (e.new_size > 0) ? (int64_t)e.new_size : -1;
        c.stages = rec.stages;
        c.allow_new_eq_old = true;
        c.explicit_size = true;
        c.priority = 55;
        if (!c.stages.empty() && e.new_size > 0) c.stages.back().new_size_hint = e.new_size;
        out.push_back(std::move(c));
      }
    }
  }
}

} // namespace xtool

