// cls-xtool - .ini engine implementation.
#include "xtool_ini.hpp"
#include "xtool_precomp.hpp"

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <memory>

namespace xtool {

// ============================================================================
// Expression evaluator (recursive descent, Delphi/Pascal-like operators)
// ============================================================================
namespace {
struct ExprState {
  const std::string& s;
  size_t p = 0;
  const IniExprContext& ctx;
  bool ok = true;

  ExprState(const std::string& src, const IniExprContext& c) : s(src), ctx(c) {}

  void skip() {
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) p++;
  }
  bool eof() {
    skip();
    return p >= s.size();
  }
  bool match_word_ci(const char* w) {
    skip();
    size_t n = strlen(w);
    if (p + n > s.size()) return false;
    for (size_t i = 0; i < n; i++)
      if (tolower((unsigned char)s[p + i]) != tolower((unsigned char)w[i])) return false;
    // word boundary: next char must not be alpha/num/underscore
    if (p + n < s.size()) {
      char c = s[p + n];
      if (isalnum((unsigned char)c) || c == '_') return false;
    }
    return true;
  }
  bool consume_word(const char* w) {
    if (!match_word_ci(w)) return false;
    p += strlen(w);
    skip();
    return true;
  }
  bool consume_char(char c) {
    skip();
    if (p < s.size() && s[p] == c) {
      p++;
      skip();
      return true;
    }
    return false;
  }

  double parse_or_xor() {
    double v = parse_and();
    for (;;) {
      if (match_word_ci("or")) {
        consume_word("or");
        double r = parse_and();
        uint64_t a = (uint64_t)(int64_t)std::llround(v), b = (uint64_t)(int64_t)std::llround(r);
        v = (double)(a | b);
      } else if (match_word_ci("xor")) {
        consume_word("xor");
        double r = parse_and();
        uint64_t a = (uint64_t)(int64_t)std::llround(v), b = (uint64_t)(int64_t)std::llround(r);
        v = (double)(a ^ b);
      } else {
        break;
      }
    }
    return v;
  }
  double parse_and() {
    double v = parse_cmp();
    while (match_word_ci("and")) {
      consume_word("and");
      double r = parse_cmp();
      uint64_t a = (uint64_t)(int64_t)std::llround(v), b = (uint64_t)(int64_t)std::llround(r);
      v = (double)(a & b);
    }
    return v;
  }
  double parse_cmp() {
    double v = parse_shift();
    for (;;) {
      skip();
      const char* op = nullptr;
      int len = 0;
      if (p + 1 < s.size() && s[p] == '<' && s[p + 1] == '=') { op = "<="; len = 2; }
      else if (p + 1 < s.size() && s[p] == '>' && s[p + 1] == '=') { op = ">="; len = 2; }
      else if (p + 1 < s.size() && s[p] == '<' && s[p + 1] == '>') { op = "<>"; len = 2; }
      else if (p + 1 < s.size() && s[p] == '!' && s[p + 1] == '=') { op = "!="; len = 2; }
      else if (p < s.size() && s[p] == '=') { op = "="; len = 1; }
      else if (p < s.size() && s[p] == '<') { op = "<"; len = 1; }
      else if (p < s.size() && s[p] == '>') { op = ">"; len = 1; }
      if (!op) break;
      p += len;
      double r = parse_shift();
      double res = 0;
      if (!strcmp(op, "=")) res = (v == r) ? 1 : 0;
      else if (!strcmp(op, "<>") || !strcmp(op, "!=")) res = (v != r) ? 1 : 0;
      else if (!strcmp(op, "<")) res = (v < r) ? 1 : 0;
      else if (!strcmp(op, ">")) res = (v > r) ? 1 : 0;
      else if (!strcmp(op, "<=")) res = (v <= r) ? 1 : 0;
      else if (!strcmp(op, ">=")) res = (v >= r) ? 1 : 0;
      v = res;
    }
    return v;
  }
  double parse_shift() {
    double v = parse_add();
    for (;;) {
      if (match_word_ci("shl")) {
        consume_word("shl");
        double r = parse_add();
        int sh = (int)std::llround(r);
        uint64_t a = (uint64_t)(int64_t)std::llround(v);
        v = (double)(sh >= 64 || sh < 0 ? 0 : (uint64_t)(a << sh));
      } else if (match_word_ci("shr")) {
        consume_word("shr");
        double r = parse_add();
        int sh = (int)std::llround(r);
        uint64_t a = (uint64_t)(int64_t)std::llround(v);
        v = (double)(sh >= 64 || sh < 0 ? 0 : (uint64_t)(a >> sh));
      } else {
        break;
      }
    }
    return v;
  }
  double parse_add() {
    double v = parse_mul();
    for (;;) {
      skip();
      if (p < s.size() && s[p] == '+') {
        p++;
        v += parse_mul();
      } else if (p < s.size() && s[p] == '-') {
        p++;
        v -= parse_mul();
      } else {
        break;
      }
    }
    return v;
  }
  double parse_mul() {
    double v = parse_unary();
    for (;;) {
      skip();
      if (p < s.size() && s[p] == '*') {
        p++;
        v *= parse_unary();
      } else if (p < s.size() && s[p] == '/') {
        p++;
        double r = parse_unary();
        if (r == 0) { ok = false; return 0; }
        v /= r;
      } else if (match_word_ci("div")) {
        consume_word("div");
        double r = parse_unary();
        if (r == 0) { ok = false; return 0; }
        v = std::trunc(v / r);
      } else if (match_word_ci("mod")) {
        consume_word("mod");
        double r = parse_unary();
        if (r == 0) { ok = false; return 0; }
        v = std::fmod(v, r);
      } else {
        break;
      }
    }
    return v;
  }
  double parse_unary() {
    skip();
    if (p < s.size() && s[p] == '-') {
      p++;
      return -parse_unary();
    }
    if (p < s.size() && s[p] == '+') {
      p++;
      return parse_unary();
    }
    if (match_word_ci("not")) {
      consume_word("not");
      double r = parse_unary();
      uint64_t a = (uint64_t)(int64_t)std::llround(r);
      return (double)(~a);
    }
    return parse_primary();
  }
  double parse_primary() {
    skip();
    if (p >= s.size()) { ok = false; return 0; }
    char c = s[p];
    if (c == '(') {
      p++;
      double v = parse_or_xor();
      if (!consume_char(')')) ok = false;
      return v;
    }
    // Numbers / hex prefixes
    if (c == '$' || c == '#') {
      p++;
      uint64_t v = 0;
      bool any = false;
      while (p < s.size() && isxdigit((unsigned char)s[p])) {
        char d = s[p++];
        v <<= 4;
        if (d >= '0' && d <= '9') v |= (uint64_t)(d - '0');
        else v |= (uint64_t)(tolower((unsigned char)d) - 'a' + 10);
        any = true;
      }
      if (!any) ok = false;
      return (double)v;
    }
    if (isdigit((unsigned char)c)) {
      if (c == '0' && p + 1 < s.size() && (s[p + 1] == 'x' || s[p + 1] == 'X')) {
        p += 2;
        uint64_t v = 0;
        bool any = false;
        while (p < s.size() && isxdigit((unsigned char)s[p])) {
          char d = s[p++];
          v <<= 4;
          if (d >= '0' && d <= '9') v |= (uint64_t)(d - '0');
          else v |= (uint64_t)(tolower((unsigned char)d) - 'a' + 10);
          any = true;
        }
        if (!any) ok = false;
        return (double)v;
      }
      size_t start = p;
      while (p < s.size() && isdigit((unsigned char)s[p])) p++;
      if (p < s.size() && s[p] == '.') {
        p++;
        while (p < s.size() && isdigit((unsigned char)s[p])) p++;
      }
      if (p < s.size() && (s[p] == 'e' || s[p] == 'E')) {
        size_t save = p;
        p++;
        if (p < s.size() && (s[p] == '+' || s[p] == '-')) p++;
        if (p < s.size() && isdigit((unsigned char)s[p])) {
          while (p < s.size() && isdigit((unsigned char)s[p])) p++;
        } else {
          p = save;
        }
      }
      std::string num = s.substr(start, p - start);
      return strtod(num.c_str(), nullptr);
    }
    if (isalpha((unsigned char)c) || c == '_') {
      size_t start = p;
      while (p < s.size() && (isalnum((unsigned char)s[p]) || s[p] == '_')) p++;
      std::string id = to_lower(s.substr(start, p - start));
      skip();
      if (p < s.size() && s[p] == '(') {
        p++;
        std::vector<double> args;
        if (!consume_char(')')) {
          for (;;) {
            args.push_back(parse_or_xor());
            if (consume_char(')')) break;
            if (!consume_char(',')) { ok = false; break; }
          }
        }
        if (id == "bits" || id == "getbits") {
          if (args.size() != 3) { ok = false; return 0; }
          uint64_t x = (uint64_t)(int64_t)std::llround(args[0]);
          int off = (int)std::llround(args[1]);
          int cnt = (int)std::llround(args[2]);
          if (off < 0 || cnt <= 0) return 0;
          uint64_t mask = (cnt >= 64) ? ~0ULL : ((1ULL << cnt) - 1ULL);
          if (off >= 64) return 0;
          return (double)((x >> off) & mask);
        }
        if (id == "min") {
          if (args.size() != 2) { ok = false; return 0; }
          return std::min(args[0], args[1]);
        }
        if (id == "max") {
          if (args.size() != 2) { ok = false; return 0; }
          return std::max(args[0], args[1]);
        }
        if (id == "abs") {
          if (args.size() != 1) { ok = false; return 0; }
          return std::abs(args[0]);
        }
        if (id == "ifthen" || id == "iif" || id == "if") {
          if (args.size() != 3) { ok = false; return 0; }
          return (std::llround(args[0]) != 0) ? args[1] : args[2];
        }
        ok = false;
        return 0;
      }
      auto it = ctx.vars.find(id);
      if (it == ctx.vars.end()) {
        ok = false;
        return 0;
      }
      return it->second;
    }
    ok = false;
    return 0;
  }
};
} // namespace

bool ini_eval_expr(const std::string& expr, const IniExprContext& ctx, double& out) {
  ExprState st(expr, ctx);
  if (st.eof()) {
    out = 0;
    return true;
  }
  double v = st.parse_or_xor();
  if (!st.ok) return false;
  st.skip();
  if (st.p != st.s.size()) return false;
  if (!std::isfinite(v)) return false;
  out = v;
  return true;
}

// ============================================================================
// INI file parsing helpers
// ============================================================================
namespace {
struct IniText {
  // section lowercase -> ordered key/value pairs (lowercase key)
  std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>> sections;
  std::vector<std::string> bare_lines; // lines inside resource sections without '='
  std::map<std::string, std::vector<std::string>> section_bare;
  std::map<std::string, std::vector<std::pair<std::string, std::string>>> section_kv;

  bool has_section(const std::string& s) const {
    return section_kv.find(to_lower(s)) != section_kv.end() ||
           section_bare.find(to_lower(s)) != section_bare.end();
  }
  std::string get(const std::string& sec, const std::string& key, const std::string& def = "") const {
    auto it = section_kv.find(to_lower(sec));
    if (it == section_kv.end()) return def;
    std::string lk = to_lower(key);
    for (const auto& kv : it->second)
      if (kv.first == lk) return kv.second;
    return def;
  }
  std::vector<std::pair<std::string, std::string>> section_values(const std::string& sec) const {
    auto it = section_kv.find(to_lower(sec));
    if (it == section_kv.end()) return {};
    return it->second;
  }
};

std::string strip_comment_line(const std::string& line) {
  std::string t = trim_str(line);
  if (t.empty()) return t;
  if (t.size() >= 2 && t[0] == '/' && t[1] == '/') return "";
  if (t[0] == ';') return "";
  if (t[0] == '#') return "";
  return t;
}

bool parse_ini_text(const std::string& text, IniText& out) {
  size_t pos = 0;
  std::string cur;
  while (pos <= text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string::npos) nl = text.size();
    std::string line = text.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    pos = nl + 1;
    std::string t = strip_comment_line(line);
    if (t.empty()) continue;
    if (t[0] == '[') {
      size_t e = t.find(']');
      if (e != std::string::npos) {
        cur = to_lower(trim_str(t.substr(1, e - 1)));
        if (out.section_kv.find(cur) == out.section_kv.end()) {
          out.section_kv[cur] = {};
        }
      }
      continue;
    }
    if (cur.empty()) continue;
    size_t eq = t.find('=');
    if (eq == std::string::npos) {
      out.section_bare[cur].push_back(t);
      continue;
    }
    std::string k = to_lower(trim_str(t.substr(0, eq)));
    std::string v = trim_str(t.substr(eq + 1));
    out.section_kv[cur].push_back({k, v});
  }
  return true;
}

bool eval_load_time(const std::string& expr, int& out) {
  IniExprContext ctx;
  double v = 0;
  if (!ini_eval_expr(expr, ctx, v)) return false;
  out = (int)std::llround(v);
  return true;
}

bool parse_structure_fields(const std::string& s, IniText& ini, const std::string& sec,
                            bool read_signature, std::vector<IniField>& fields, int& sig_index,
                            int64_t& total_size, bool& has_stream) {
  fields.clear();
  sig_index = -1;
  total_size = 0;
  has_stream = false;
  if (trim_str(s).empty()) return true;
  std::vector<std::string> items;
  int depth = 0;
  size_t start = 0;
  for (size_t i = 0; i < s.size(); i++) {
    char c = s[i];
    if (c == '(') depth++;
    else if (c == ')') { if (depth > 0) depth--; }
    else if (c == ',' && depth == 0) {
      items.push_back(trim_str(s.substr(start, i - start)));
      start = i + 1;
    }
  }
  items.push_back(trim_str(s.substr(start)));
  int64_t pos = 0;
  bool before = true;
  for (const auto& item : items) {
    if (item.empty()) continue;
    IniField f;
    std::string name = item;
    std::string szexpr;
    size_t lp = item.find('(');
    size_t rp = item.rfind(')');
    if (lp != std::string::npos && rp != std::string::npos && rp > lp) {
      name = item.substr(0, lp);
      szexpr = item.substr(lp + 1, rp - lp - 1);
    }
    std::string nm;
    for (char c : name)
      if (!isspace((unsigned char)c)) nm.push_back(c);
    f.name = to_lower(nm);
    if (!szexpr.empty()) {
      int sz = 0;
      if (!eval_load_time(szexpr, sz) || sz < 0 || sz > 1000000) return false;
      f.size = sz;
    } else {
      f.size = 0;
    }
    f.is_signature = (f.name == "signature");
    f.is_footer = (f.name == "footer");
    f.is_stream = (f.name == "stream");
    if (f.is_stream) has_stream = true;
    f.before_stream = before;
    f.position = pos;
    if ((read_signature && f.is_signature) || f.is_footer) {
      std::string raw = ini.get(sec, f.name, "0");
      std::string cleaned;
      for (char c : raw)
        if (!isspace((unsigned char)c)) cleaned.push_back(c);
      size_t p0 = cleaned.find("0x");
      if (p0 != std::string::npos) cleaned.replace(p0, 2, "$");
      for (char& c : cleaned)
        if (c == '#') c = '$';
      f.data.assign((size_t)std::max(0, f.size), 0);
      if (!cleaned.empty() && cleaned[0] == '$') {
        std::string hex = cleaned.substr(1);
        while (hex.size() < (size_t)f.size * 2) hex.insert(hex.begin(), '0');
        std::vector<uint8_t> bytes;
        if (!hex_decode(hex, bytes, false)) return false;
        if ((int)bytes.size() > f.size) bytes.resize((size_t)f.size);
        for (size_t i = 0; i < bytes.size(); i++) f.data[f.size - 1 - (int)i] = bytes[i];
      } else {
        for (size_t i = 0; i < cleaned.size() && (int)i < f.size; i++)
          f.data[i] = (uint8_t)cleaned[i];
      }
    }
    fields.push_back(f);
    total_size += f.size;
    pos += f.size;
    if (f.is_stream) {
      pos = 0;
      before = false;
    }
  }
  for (size_t i = 0; i < fields.size(); i++) {
    if (fields[i].is_signature) {
      sig_index = (int)i;
      break;
    }
  }
  return true;
}

bool parse_structure(const std::string& s, IniText& ini, const std::string& sec, bool big_endian,
                     IniStream& st) {
  (void)big_endian;
  int64_t total = 0;
  bool has_stream = false;
  if (!parse_structure_fields(s, ini, sec, true, st.structure, st.sig_index, total, has_stream))
    return false;
  return st.sig_index >= 0 && has_stream;
}

bool ini_has_key(const IniText& ini, const std::string& sec, const std::string& key);
bool parse_precomp_config(const IniText& ini, const std::string& sec, const std::string& dir,
                          PrecompExeConfig& cfg, bool& has_any);

bool parse_ini_common_header(const IniText& ini, const std::string& sec, const std::string& path,
                             const std::string& stem, std::string& name, std::string& codec_str,
                             bool& big_endian, bool& has_precomp_exe,
                             std::shared_ptr<PrecompExeConfig>& precomp_cfg) {
  name = ini.get(sec, "Name", "");
  if (name.empty()) return false;
  codec_str = ini.get(sec, "Codec", "");
  bool has_pe_key = ini_has_key(ini, sec, "precompexe");
  bool has_cmd_key = false;
  for (const char* k : {"precompencode", "precompencodeargs", "precompargs", "encode",
                        "precompdecode", "precompdecodeargs", "decode"})
    if (ini_has_key(ini, sec, k)) { has_cmd_key = true; break; }
  if (has_pe_key || has_cmd_key) {
    PrecompExeConfig pc;
    bool any = false;
    std::string dir = path_dirname(path);
    if (dir.empty()) dir = ".";
    if (!parse_precomp_config(ini, sec, dir, pc, any) || !any) return false;
    has_precomp_exe = true;
    precomp_cfg = std::make_shared<PrecompExeConfig>(pc);
    if (codec_str.empty()) codec_str = "precomp";
  }
  if (codec_str.empty()) return false;
  std::string be = to_lower(ini.get(sec, "BigEndian", "0"));
  big_endian = (be == "1" || be == "true" || be == "yes");
  (void)stem;
  return true;
}

bool parse_ini_stream(const IniText& ini, const std::string& sec, const std::string& path,
                      const std::string& stem, IniStream& st) {
  st.ini_path = path;
  st.ini_stem = stem;
  st.section = sec;
  if (!parse_ini_common_header(ini, sec, path, stem, st.name, st.codec_str, st.big_endian,
                               st.has_precomp_exe, st.precomp_cfg))
    return false;
  std::string strc = ini.get(sec, "Structure", "");
  if (strc.empty()) {
    if (st.has_precomp_exe) {
      st.precomp_whole = true;
      st.valid = true;
      return true;
    }
    return false;
  }
  if (!parse_structure(strc, const_cast<IniText&>(ini), sec, st.big_endian, st)) return false;
  st.stream_offset_expr = ini.get(sec, "StreamOffset", "0");
  st.old_size_expr = ini.get(sec, "CompressedSize", "0");
  st.new_size_expr = ini.get(sec, "DecompressedSize", "0");
  st.depth_size_expr = ini.get(sec, "DepthSize", "0");
  for (int i = 1; i < 10000; i++) {
    std::string v = ini.get(sec, "Condition" + std::to_string(i), "");
    if (v.empty()) break;
    st.conditions.push_back(v);
  }
  auto vals = ini.section_values(sec);
  for (const auto& kv : vals) {
    const std::string& k = kv.first;
    if (k == "name" || k == "codec" || k == "bigendian" || k == "signature" || k == "footer" ||
        k == "structure" || k == "streamoffset" || k == "compressedsize" ||
        k == "decompressedsize" || k == "depthsize")
      continue;
    if (k.rfind("condition", 0) == 0) continue;
    if (k.rfind("precomp", 0) == 0 || k == "encode" || k == "decode") continue;
    st.custom_exprs.push_back({k, kv.second});
  }
  st.valid = true;
  return true;
}

bool parse_ini_stream_list(const IniText& ini, const std::string& sec, const std::string& path,
                           const std::string& stem, IniStreamList& sl) {
  sl.ini_path = path;
  sl.ini_stem = stem;
  sl.section = sec;
  if (!parse_ini_common_header(ini, sec, path, stem, sl.name, sl.codec_str, sl.big_endian,
                               sl.has_precomp_exe, sl.precomp_cfg))
    return false;
  std::string s1 = ini.get(sec, "Structure1", "");
  if (s1.empty()) return false;
  bool dummy_has_stream = false;
  if (!parse_structure_fields(s1, const_cast<IniText&>(ini), sec, true, sl.structure1, sl.sig_index,
                              sl.struct1_total_size, dummy_has_stream) ||
      sl.sig_index < 0)
    return false;
  int dummy_sig = -1;
  int64_t dummy_tot = 0;
  std::string sn = ini.get(sec, "StructureN", "");
  if (!parse_structure_fields(sn, const_cast<IniText&>(ini), sec, false, sl.structureN, dummy_sig,
                              dummy_tot, dummy_has_stream))
    return false;
  std::string ss = ini.get(sec, "StructureS", "");
  if (!parse_structure_fields(ss, const_cast<IniText&>(ini), sec, false, sl.structureS, dummy_sig,
                              dummy_tot, dummy_has_stream))
    return false;
  for (int y = 1; y < 1000; y++) {
    std::string cs = ini.get(sec, "CounterStart" + std::to_string(y), "");
    if (cs.empty()) break;
    IniCounter c;
    c.start_s = cs;
    c.end_s = ini.get(sec, "CounterEnd" + std::to_string(y), cs);
    c.step_s = ini.get(sec, "CounterStep" + std::to_string(y), "1");
    if (trim_str(c.end_s).empty()) c.end_s = c.start_s;
    if (trim_str(c.step_s).empty()) c.step_s = "1";
    sl.counters.push_back(std::move(c));
  }
  sl.stream_position_expr = ini.get(sec, "StreamPosition", "0");
  sl.stream_offset_expr = ini.get(sec, "StreamOffset", "0");
  sl.old_size_expr = ini.get(sec, "CompressedSize", "0");
  sl.new_size_expr = ini.get(sec, "DecompressedSize", "0");
  sl.depth_size_expr = ini.get(sec, "DepthSize", "0");
  for (int z = 0; z < 3; z++) {
    const char* pfx = (z == 0) ? "Condition1_" : (z == 1 ? "ConditionN_" : "ConditionS_");
    std::vector<std::string>& dst =
        (z == 0) ? sl.conditions1 : (z == 1 ? sl.conditionsN : sl.conditionsS);
    for (int y = 1; y < 10000; y++) {
      std::string v = ini.get(sec, std::string(pfx) + std::to_string(y), "");
      if (v.empty()) break;
      dst.push_back(v);
    }
  }
  auto vals = ini.section_values(sec);
  for (const auto& kv : vals) {
    const std::string& k = kv.first;
    if (k == "name" || k == "codec" || k == "bigendian" || k == "signature" || k == "footer" ||
        k == "structure1" || k == "structuren" || k == "structures" || k == "streamposition" ||
        k == "streamoffset" || k == "compressedsize" || k == "decompressedsize" ||
        k == "depthsize")
      continue;
    if (k.rfind("condition", 0) == 0) continue;
    if (k.rfind("counterstart", 0) == 0 || k.rfind("counterend", 0) == 0 ||
        k.rfind("counterstep", 0) == 0)
      continue;
    if (k.rfind("precomp", 0) == 0 || k == "encode" || k == "decode") continue;
    sl.custom_exprs.push_back({k, kv.second});
  }
  sl.valid = true;
  return true;
}

uint64_t read_field_value(const uint8_t* p, int size, bool big_endian) {
  if (size <= 0) return 0;
  int n = std::min(size, 8);
  uint64_t v = 0;
  if (big_endian) {
    for (int i = 0; i < n; i++) v = (v << 8) | p[i];
  } else {
    for (int i = n - 1; i >= 0; i--) v = (v << 8) | p[i];
  }
  return v;
}

bool find_bytes(const uint8_t* data, size_t len, size_t from, const std::vector<uint8_t>& pat,
                size_t& found) {
  if (pat.empty()) return false;
  if (from > len || pat.size() > len - from) return false;
  if (pat.size() == 1) {
    const void* r = memchr(data + from, pat[0], len - from);
    if (!r) return false;
    found = (size_t)((const uint8_t*)r - data);
    return true;
  }
  size_t last = len - pat.size();
  for (size_t i = from; i <= last; i++) {
    if (data[i] == pat[0] && memcmp(data + i, pat.data(), pat.size()) == 0) {
      found = i;
      return true;
    }
  }
  return false;
}


// ---------------- PrecompEXE .ini helpers ----------------
bool ini_has_key(const IniText& ini, const std::string& sec, const std::string& key) {
  std::string lk = to_lower(key);
  for (const auto& kv : ini.section_values(sec))
    if (kv.first == lk) return true;
  return false;
}

std::vector<std::string> split_name_list(const std::string& s) {
  std::vector<std::string> out;
  size_t p = 0;
  while (p <= s.size()) {
    size_t q = s.find_first_of(",;", p);
    if (q == std::string::npos) q = s.size();
    std::string t = to_lower(trim_str(s.substr(p, q - p)));
    if (!t.empty()) out.push_back(t);
    if (q == s.size()) break;
    p = q + 1;
  }
  return out;
}

void add_unique_name(std::vector<std::string>& names, const std::string& raw) {
  std::string n = to_lower(trim_str(raw));
  if (n.empty()) return;
  for (const auto& e : names)
    if (e == n) return;
  names.push_back(n);
}

std::vector<std::string> shell_split_simple(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  bool in_arg = false;
  char quote = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (quote) {
      if (c == quote) { quote = 0; continue; }
      if (quote == '"' && c == '\\' && i + 1 < s.size() &&
          (s[i + 1] == '"' || s[i + 1] == '\\')) {
        cur.push_back(s[++i]);
        continue;
      }
      cur.push_back(c);
      in_arg = true;
    } else if (c == '"' || c == '\'') {
      quote = c;
      in_arg = true;
    } else if (c == '\\' && i + 1 < s.size() &&
               (s[i + 1] == '"' || s[i + 1] == '\'' || s[i + 1] == '\\' ||
                s[i + 1] == ' ' || s[i + 1] == '\t')) {
      cur.push_back(s[++i]);
      in_arg = true;
    } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      if (in_arg) { out.push_back(cur); cur.clear(); in_arg = false; }
    } else {
      cur.push_back(c);
      in_arg = true;
    }
  }
  if (in_arg) out.push_back(cur);
  return out;
}

std::string quote_arg(const std::string& a) {
  if (!a.empty() && a.find_first_of(" \t\r\n\"'") == std::string::npos) return a;
  std::string r = "\"";
  for (char c : a) {
    if (c == '"' || c == '\\') r.push_back('\\');
    r.push_back(c);
  }
  r.push_back('"');
  return r;
}

std::string join_args(const std::vector<std::string>& v) {
  std::string out;
  for (const auto& a : v) {
    if (!out.empty()) out.push_back(' ');
    out += quote_arg(a);
  }
  return out;
}

bool contains_ci(const std::string& s, const std::string& pat) {
  if (pat.empty()) return true;
  std::string ls = to_lower(s), lp = to_lower(pat);
  return ls.find(lp) != std::string::npos;
}

void replace_ci_all(std::string& s, const std::string& pat, const std::string& repl, bool& found) {
  if (pat.empty()) return;
  std::string lp = to_lower(pat);
  size_t p = 0;
  while (true) {
    std::string ls = to_lower(s);
    size_t q = ls.find(lp, p);
    if (q == std::string::npos) break;
    s.replace(q, pat.size(), repl);
    p = q + repl.size();
    found = true;
  }
}

void parse_precomp_cmd(const std::vector<std::string>& toks, bool decode, bool exe_given,
                       const std::string& exe_spec, PrecompExeConfig& cfg) {
  int di = decode ? 1 : 0;
  size_t start = 0;
  if (!exe_given) {
    start = 1;
  } else if (!toks.empty()) {
    std::string ebase = path_basename(exe_spec);
    std::string tbase = path_basename(toks[0]);
    if (iequals(toks[0], exe_spec) || iequals(tbase, ebase)) start = 1;
  }
  const std::string din = decode ? "data.out" : "data.in";
  const std::string dout = decode ? "data.in" : "data.out";
  bool saw_file = false;
  std::vector<std::string> out;
  for (size_t i = start; i < toks.size(); ++i) {
    std::string tok = toks[i];
    if (contains_ci(tok, "<library>") || contains_ci(tok, "[library]") ||
        contains_ci(tok, "{library}"))
      continue;
    bool found = false;
    // <filein>/[filein]/{filein}
    for (const char* mk : {"<filein>", "[filein]", "{filein}"}) {
      std::string m(mk);
      if (!contains_ci(tok, m)) continue;
      saw_file = true;
      size_t pos = to_lower(tok).find(to_lower(m));
      if (pos == 0 && tok.size() > m.size()) {
        std::string rest = tok.substr(m.size());
        if (rest.find_first_of("<[>{}=:") == std::string::npos) {
          cfg.file_in[di] = rest;
          tok = rest;
        } else {
          if (cfg.file_in[di].empty()) cfg.file_in[di] = din;
          tok.replace(pos, m.size(), cfg.file_in[di]);
        }
      } else {
        if (cfg.file_in[di].empty()) cfg.file_in[di] = din;
        size_t q = to_lower(tok).find(to_lower(m));
        tok.replace(q, m.size(), cfg.file_in[di]);
      }
      found = true;
      break;
    }
    // <fileout>/[fileout]/{fileout}
    for (const char* mk : {"<fileout>", "[fileout]", "{fileout}"}) {
      std::string m(mk);
      if (!contains_ci(tok, m)) continue;
      saw_file = true;
      size_t pos = to_lower(tok).find(to_lower(m));
      if (pos == 0 && tok.size() > m.size()) {
        std::string rest = tok.substr(m.size());
        if (rest.find_first_of("<[>{}=:") == std::string::npos) {
          cfg.file_out[di] = rest;
          tok = rest;
        } else {
          if (cfg.file_out[di].empty()) cfg.file_out[di] = dout;
          tok.replace(pos, m.size(), cfg.file_out[di]);
        }
      } else {
        if (cfg.file_out[di].empty()) cfg.file_out[di] = dout;
        size_t q = to_lower(tok).find(to_lower(m));
        tok.replace(q, m.size(), cfg.file_out[di]);
      }
      found = true;
      break;
    }
    // stdin/stdout markers: remove from argument token
    for (const char* mk : {"<stdin>", "[stdin]", "{stdin}", "<stdout>", "[stdout]", "{stdout}"}) {
      bool f2 = false;
      replace_ci_all(tok, mk, "", f2);
      if (f2) found = true;
    }
    // size placeholders
    bool fsz = false;
    for (const char* mk : {"<insize>", "[insize]", "{insize}"})
      replace_ci_all(tok, mk, "@@INSIZE@@", fsz);
    for (const char* mk : {"<outsize>", "[outsize]", "{outsize}"})
      replace_ci_all(tok, mk, "@@OUTSIZE@@", fsz);
    if (fsz) found = true;
    (void)found;
    if (!tok.empty()) out.push_back(tok);
  }
  cfg.mode[di] = saw_file ? 1 : 0;
  cfg.args[di] = join_args(out);
}

bool parse_precomp_config(const IniText& ini, const std::string& sec, const std::string& dir,
                          PrecompExeConfig& cfg, bool& has_any) {
  has_any = false;
  cfg = PrecompExeConfig();
  cfg.source_dir = dir;
  bool has_pe = ini_has_key(ini, sec, "precompexe");
  const char* enc_keys[] = {"precompencode", "precompencodeargs", "precompargs", "encode"};
  const char* dec_keys[] = {"precompdecode", "precompdecodeargs", "decode"};
  std::string enc, dec;
  bool has_enc = false, has_dec = false;
  for (const char* k : enc_keys) {
    if (ini_has_key(ini, sec, k)) {
      has_enc = true;
      enc = trim_str(ini.get(sec, k, ""));
      break;
    }
  }
  for (const char* k : dec_keys) {
    if (ini_has_key(ini, sec, k)) {
      has_dec = true;
      dec = trim_str(ini.get(sec, k, ""));
      break;
    }
  }
  if (!has_pe && !has_enc && !has_dec) return false;
  has_any = true;
  bool exe_given = has_pe;
  if (has_pe) {
    cfg.exe_spec = trim_str(ini.get(sec, "precompexe", ""));
    if (cfg.exe_spec.empty()) return false;
  } else {
    auto toks = shell_split_simple(has_dec ? dec : enc);
    if (toks.empty()) return false;
    cfg.exe_spec = toks[0];
    exe_given = false;
  }
  if (has_enc) {
    auto toks = shell_split_simple(enc);
    parse_precomp_cmd(toks, false, exe_given, cfg.exe_spec, cfg);
  }
  if (has_dec) {
    auto toks = shell_split_simple(dec);
    parse_precomp_cmd(toks, true, exe_given, cfg.exe_spec, cfg);
  } else {
    cfg.args[1] = "-d"; // default restore convention: <exe> -d (stdin -> stdout)
    cfg.mode[1] = 0;
  }
  std::string pm = to_lower(trim_str(ini.get(sec, "precompmode", "")));
  if (pm == "file") {
    cfg.mode[0] = cfg.mode[1] = 1;
  } else if (pm == "stdin" || pm == "stdio" || pm == "pipe") {
    cfg.mode[0] = cfg.mode[1] = 0;
  } else if (!pm.empty() && pm != "auto") {
    return false;
  }
  if (cfg.mode[0] == 1) {
    if (cfg.file_in[0].empty()) cfg.file_in[0] = "data.in";
    if (cfg.file_out[0].empty()) cfg.file_out[0] = "data.out";
  }
  if (cfg.mode[1] == 1) {
    if (cfg.file_in[1].empty()) cfg.file_in[1] = "data.out";
    if (cfg.file_out[1].empty()) cfg.file_out[1] = "data.in";
  }
  cfg.workdir = trim_str(ini.get(sec, "precompworkdir", ""));
  return true;
}

} // namespace

// ============================================================================
// IniDB
// ============================================================================
bool IniDB::load(Options& opt, bool include_cwd) {
  std::vector<std::string> files;
  std::vector<bool> explicitly_included;
  auto add_file = [&](const std::string& p, bool expl) {
    std::string norm = p;
    for (auto& f : files)
      if (f == norm) return;
    files.push_back(norm);
    explicitly_included.push_back(expl);
  };
  auto scan_dir_for_inis = [&](const std::string& dir, bool expl) {
    std::vector<std::string> entries = list_directory(dir);
    for (const auto& e : entries) {
      std::string base = to_lower(path_basename(e));
      if (base.size() >= 4 && base.substr(base.size() - 4) == ".ini") add_file(e, expl);
    }
  };
  for (const auto& p : opt.ini_paths) {
    if (dir_exists(p)) scan_dir_for_inis(p, true);
    else if (file_exists(p)) add_file(p, true);
    else return false; // explicit ini= path does not exist
  }
  std::vector<std::string> dirs = default_plugin_dirs(opt, include_cwd);
  for (const auto& d : dirs) scan_dir_for_inis(d, false);

  for (size_t fi = 0; fi < files.size(); fi++) {
    std::vector<uint8_t> raw;
    if (!read_file_bytes(files[fi], raw)) continue;
    std::string text;
    text.reserve(raw.size());
    size_t off = 0;
    if (raw.size() >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) off = 3;
    for (size_t i = off; i < raw.size(); i++) text.push_back((char)raw[i]);
    IniText ini;
    parse_ini_text(text, ini);
    std::string dir = path_dirname(files[fi]);
    if (dir.empty()) dir = ".";
    bool dir_added = false;
    for (const auto& d : opt.plugin_dirs)
      if (d == dir) dir_added = true;
    if (!dir_added) opt.plugin_dirs.push_back(dir);
    bool known_dir = false;
    for (const auto& d : ini_dirs)
      if (d == dir) known_dir = true;
    if (!known_dir) ini_dirs.push_back(dir);

    bool has_stream1 = !trim_str(ini.get("Stream1", "Name", "")).empty();
    bool has_slist1 = !trim_str(ini.get("StreamList1", "Name", "")).empty();

    // PrecompEXE codec declarations (and legacy Encode=/Decode= sections) are
    // loaded from every .ini, including arc.ini and files without [Stream*].
    for (const auto& kv : ini.section_kv) {
      const std::string& sec = kv.first;
      if (sec.rfind("stream", 0) == 0) continue;
      bool has_pe = ini_has_key(ini, sec, "precompexe");
      bool has_cmd = ini_has_key(ini, sec, "encode") || ini_has_key(ini, sec, "decode");
      bool generic = (sec == "compression methods" || sec == "external compressor");
      if (!has_pe && !(has_cmd && !generic)) continue;
      PrecompExeConfig cfg;
      bool any = false;
      if (!parse_precomp_config(ini, sec, dir, cfg, any) || !any) continue;
      std::vector<std::string> names;
      if (ini_has_key(ini, sec, "name") && !trim_str(ini.get(sec, "name", "")).empty())
        names = split_name_list(ini.get(sec, "name", ""));
      if (sec == "precompexe" || sec == "precomp" || generic || names.empty()) {
        if (sec != "precompexe" && sec != "precomp" && !generic && names.empty()) {
          for (const auto& n : split_name_list(sec)) add_unique_name(names, n);
        }
      }
      if (names.empty() || sec == "precompexe" || sec == "precomp" || generic) {
        if (sec == "precompexe" || sec == "precomp" || generic) {
          add_unique_name(names, "precompexe");
          add_unique_name(names, "precomp");
        }
      }
      if (names.empty()) {
        for (const auto& n : split_name_list(sec)) add_unique_name(names, n);
        if (names.empty()) {
          add_unique_name(names, "precompexe");
          add_unique_name(names, "precomp");
        }
      }
      PrecompExeDecl d;
      d.cfg = cfg;
      d.cfg.name = names[0];
      d.names = names;
      d.standalone = true;
      d.from_explicit_ini = explicitly_included[fi];
      if (explicitly_included[fi] && !has_stream1 && !has_slist1) d.selected = true;
      precomp_exes.push_back(std::move(d));
    }
    if (!has_stream1 && !has_slist1) continue;

    // Resource sections (non Stream*/Config/... sections)
    for (const auto& kv : ini.section_kv) {
      const std::string& sec = kv.first;
      if (sec.rfind("stream", 0) == 0 || sec == "compression methods" || sec == "external compressor") continue;
      if (ini_has_key(ini, sec, "precompexe") || ini_has_key(ini, sec, "encode") ||
          ini_has_key(ini, sec, "decode") || ini_has_key(ini, sec, "precompargs") ||
          ini_has_key(ini, sec, "precompworkdir"))
        continue;
      std::vector<uint8_t> bytes;
      bool any = false;
      for (const auto& p : kv.second) {
        const std::string& v = p.second;
        std::vector<uint8_t> hb;
        std::string vv = trim_str(v);
        if (!vv.empty()) {
          bool hex = false;
          if (vv.size() >= 2 && vv[0] == '0' && (vv[1] == 'x' || vv[1] == 'X')) hex = true;
          else if (vv[0] == '$' || vv[0] == '#') hex = true;
          else {
            hex = (vv.size() % 2 == 0);
            for (char c : vv)
              if (!isxdigit((unsigned char)c)) { hex = false; break; }
          }
          if (hex && hex_decode(vv, hb, true)) {
            bytes.insert(bytes.end(), hb.begin(), hb.end());
            any = true;
          } else {
            bytes.insert(bytes.end(), vv.begin(), vv.end());
            any = true;
          }
        }
      }
      auto bit = ini.section_bare.find(sec);
      if (bit != ini.section_bare.end()) {
        for (const auto& line : bit->second) {
          std::string vv = trim_str(line);
          if (vv.empty()) continue;
          std::vector<uint8_t> hb;
          if (hex_decode(vv, hb, true) && !hb.empty()) {
            bytes.insert(bytes.end(), hb.begin(), hb.end());
            any = true;
          } else {
            bytes.insert(bytes.end(), vv.begin(), vv.end());
            any = true;
          }
        }
      }
      if (any) resources[to_lower(sec)] = bytes;
    }
    // Streams Stream1..N & StreamList1..N (PrecompINIEx)
    std::string stem = path_stem(files[fi]);
    for (int x = 1; x < 10000; x++) {
      std::string sec = "Stream" + std::to_string(x);
      if (ini.get(sec, "Name", "").empty()) break;
      IniStream st;
      if (!parse_ini_stream(ini, sec, files[fi], stem, st)) continue;
      st.explicitly_included = explicitly_included[fi];
      streams.push_back(std::move(st));
    }
    for (int x = 1; x < 10000; x++) {
      std::string sec = "StreamList" + std::to_string(x);
      if (ini.get(sec, "Name", "").empty()) break;
      IniStreamList sl;
      if (!parse_ini_stream_list(ini, sec, files[fi], stem, sl)) continue;
      sl.explicitly_included = explicitly_included[fi];
      stream_lists.push_back(std::move(sl));
    }
  }

  // Activate streams and stream_lists based on selected_names and explicit ini=.
  struct ItemView {
    std::string ini_path;
    std::string ini_stem;
    std::string name;
    bool explicitly_included;
    bool* enabled;
  };
  std::vector<ItemView> items;
  for (auto& st : streams)
    items.push_back({st.ini_path, st.ini_stem, st.name, st.explicitly_included, &st.enabled});
  for (auto& sl : stream_lists)
    items.push_back({sl.ini_path, sl.ini_stem, sl.name, sl.explicitly_included, &sl.enabled});

  size_t ns = items.size();
  std::vector<bool> all_for_item(ns, false);
  std::vector<bool> name_match(ns, false);
  for (size_t i = 0; i < ns; i++) {
    *items[i].enabled = false;
    if (items[i].explicitly_included) all_for_item[i] = true;
  }
  for (const auto& tok_raw : opt.selected_names) {
    std::string tok = to_lower(trim_str(tok_raw));
    if (tok.empty()) continue;
    for (size_t i = 0; i < ns; i++) {
      std::string stem_l = to_lower(items[i].ini_stem);
      std::string base_l = to_lower(path_basename(items[i].ini_path));
      if (tok == stem_l || tok == base_l) {
        std::string target_ini = to_lower(items[i].ini_path);
        for (size_t j = 0; j < ns; j++)
          if (to_lower(items[j].ini_path) == target_ini) all_for_item[j] = true;
      }
      std::string nm = items[i].name;
      size_t p = 0;
      while (p <= nm.size()) {
        size_t q = nm.find(',', p);
        if (q == std::string::npos) q = nm.size();
        std::string part = to_lower(trim_str(nm.substr(p, q - p)));
        if (!part.empty() && part == tok) name_match[i] = true;
        if (q == nm.size()) break;
        p = q + 1;
      }
    }
  }
  for (size_t i = 0; i < ns; i++) {
    bool any_name_ini = false, all_ini = false;
    std::string ini_l = to_lower(items[i].ini_path);
    for (size_t j = 0; j < ns; j++) {
      if (to_lower(items[j].ini_path) != ini_l) continue;
      if (name_match[j]) any_name_ini = true;
      if (all_for_item[j]) all_ini = true;
    }
    if (all_ini)
      *items[i].enabled = all_for_item[i];
    else if (any_name_ini)
      *items[i].enabled = name_match[i];
  }
  return true;
}

bool IniDB::finalize(const Options& opt) {
  bool failed = false;
  auto find_decl = [&](const std::string& name) -> PrecompExeDecl* {
    for (auto& d : precomp_exes) {
      for (const auto& n : d.names)
        if (iequals(n, name)) return &d;
    }
    return nullptr;
  };
  auto make_precomp_spec = [&](const PrecompExeConfig& base, const std::string& part,
                               StageSpec& spec) -> bool {
    auto cfg = std::make_shared<PrecompExeConfig>(base);
    if (!precomp_resolve(*cfg, opt, ini_dirs)) return false;
    spec = StageSpec();
    spec.codec = CID_PRECOMPEXE;
    spec.name = part;
    spec.precomp = cfg;
    return true;
  };
  auto finalize_entry = [&](const std::string& codec_str, bool has_precomp_exe, bool precomp_whole,
                            const std::shared_ptr<PrecompExeConfig>& precomp_cfg,
                            std::vector<StageSpec>& stages, bool& valid) {
    if (precomp_whole) {
      if (!precomp_cfg) { valid = false; return; }
      StageSpec sp;
      if (!make_precomp_spec(*precomp_cfg, "precomp", sp)) {
        failed = true;
        valid = false;
        return;
      }
      stages.clear();
      stages.push_back(std::move(sp));
      return;
    }
    std::vector<std::string> parts;
    size_t p = 0;
    while (p <= codec_str.size()) {
      size_t q = codec_str.find('/', p);
      if (q == std::string::npos) q = codec_str.size();
      std::string part = trim_str(codec_str.substr(p, q - p));
      if (!part.empty()) parts.push_back(part);
      if (q == codec_str.size()) break;
      p = q + 1;
    }
    if (parts.empty()) return;
    bool ok = true;
    stages.clear();
    for (const auto& part : parts) {
      std::string low = to_lower(trim_str(part));
      bool generic = (low == "precomp" || low == "precompexe" || low == "precompcli" || low == "cli");
      StageSpec spec;
      if (has_precomp_exe && generic && precomp_cfg) {
        if (!make_precomp_spec(*precomp_cfg, low, spec)) {
          failed = true;
          ok = false;
          break;
        }
        stages.push_back(std::move(spec));
        continue;
      }
      PrecompExeDecl* decl = find_decl(low);
      if (!decl && generic) {
        for (auto& d : precomp_exes) {
          if (d.standalone) { decl = &d; break; }
        }
      }
      if (decl) {
        if (!make_precomp_spec(decl->cfg, low, spec)) {
          failed = true;
          ok = false;
          break;
        }
        stages.push_back(std::move(spec));
        continue;
      }
      if (!parse_stage_string(part, spec, opt, nullptr, &resources)) {
        ok = false;
        break;
      }
      stages.push_back(std::move(spec));
    }
    if (!ok) {
      valid = false;
      stages.clear();
    }
  };
  for (auto& d : precomp_exes) {
    if (!d.selected) continue;
    if (!precomp_resolve(d.cfg, opt, ini_dirs)) failed = true;
  }
  for (auto& st : streams) {
    if (!st.enabled || !st.valid) continue;
    finalize_entry(st.codec_str, st.has_precomp_exe, st.precomp_whole, st.precomp_cfg, st.stages,
                   st.valid);
  }
  for (auto& sl : stream_lists) {
    if (!sl.enabled || !sl.valid) continue;
    finalize_entry(sl.codec_str, sl.has_precomp_exe, sl.precomp_whole, sl.precomp_cfg, sl.stages,
                   sl.valid);
  }
  return !failed;
}

bool IniDB::select_token(const std::string& tok_raw, bool& matched) {
  matched = false;
  std::string tok = to_lower(trim_str(tok_raw));
  if (tok.empty()) return false;
  auto match_item = [&](const std::string& stem, const std::string& path, const std::string& nm) {
    if (tok == to_lower(stem) || tok == to_lower(path_basename(path))) matched = true;
    size_t p = 0;
    while (p <= nm.size()) {
      size_t q = nm.find(',', p);
      if (q == std::string::npos) q = nm.size();
      if (to_lower(trim_str(nm.substr(p, q - p))) == tok) matched = true;
      if (q == nm.size()) break;
      p = q + 1;
    }
  };
  for (const auto& st : streams) match_item(st.ini_stem, st.ini_path, st.name);
  for (const auto& sl : stream_lists) match_item(sl.ini_stem, sl.ini_path, sl.name);
  int standalone_count = 0;
  for (const auto& d : precomp_exes)
    if (d.standalone) standalone_count++;
  for (auto& d : precomp_exes) {
    if (!d.standalone) continue;
    bool m = false;
    for (const auto& n : d.names)
      if (n == tok) m = true;
    if (!m && (tok == "precomp" || tok == "precompexe" || tok == "precompcli") &&
        standalone_count == 1)
      m = true;
    if (m) {
      d.selected = true;
      matched = true;
    }
  }
  return matched;
}

// ============================================================================
// Stream scanner
// ============================================================================
void ini_scan_stream(const IniStream& s, const uint8_t* data, size_t len, const Options& opt,
                     const std::map<std::string, std::vector<uint8_t>>& resources,
                     std::vector<Candidate>& out) {
  (void)resources;
  if (!s.valid || !s.enabled || s.stages.empty() || s.sig_index < 0) return;
  const IniField& sig = s.structure[(size_t)s.sig_index];
  if (sig.data.empty()) return;
  size_t pos = 0;
  size_t guard = 0;
  while (pos <= len && guard++ < 2000000) {
    size_t found = 0;
    if (!find_bytes(data, len, pos, sig.data, found)) break;
    // Try candidate at signature position `found`.
    bool ok = true;
    IniExprContext ctx;
    for (const auto& f : s.structure) {
      if (!f.name.empty()) ctx.vars[f.name] = 0.0;
    }
    for (const auto& ce : s.custom_exprs) ctx.vars[ce.first] = 0.0;
    int64_t stream_pos = (int64_t)found;
    // Pre-stream fields
    for (const auto& f : s.structure) {
      if (!f.before_stream) continue;
      if (f.is_signature || f.is_footer) continue;
      if (f.is_stream) {
        stream_pos = (int64_t)found + (f.position - sig.position);
        continue;
      }
      int64_t ni = f.position - sig.position;
      int64_t off = (int64_t)found + ni;
      if (f.size < 0 || off < 0 || (uint64_t)off > len || (uint64_t)f.size > len - (uint64_t)off) {
        ok = false;
        break;
      }
      ctx.vars[f.name] = (double)read_field_value(data + off, f.size, s.big_endian);
    }
    if (ok) {
      // Evaluate custom exprs iteratively
      for (int pass = 0; pass < (int)s.custom_exprs.size() + 2; pass++) {
        bool changed = false;
        for (const auto& ce : s.custom_exprs) {
          double v = 0;
          if (ini_eval_expr(ce.second, ctx, v)) {
            double& slot = ctx.vars[ce.first];
            if (slot != v) { slot = v; changed = true; }
          }
        }
        if (!changed) break;
      }
      // Footer fields
      for (const auto& f : s.structure) {
        if (f.before_stream || !f.is_footer) continue;
        int64_t fpos = -1;
        if (!f.data.empty()) {
          size_t p2 = 0;
          size_t from = (stream_pos < 0) ? 0 : (size_t)stream_pos;
          if (from <= len && find_bytes(data, len, from, f.data, p2)) {
            fpos = (int64_t)p2 - stream_pos;
          }
        }
        ctx.vars[f.name] = (double)(fpos < 0 ? 0 : fpos);
      }
      // Evaluate offsets/sizes
      double vso = 0, vold = 0, vnew = 0, vdep = 0;
      bool ev = ini_eval_expr(s.stream_offset_expr, ctx, vso) &&
                ini_eval_expr(s.old_size_expr, ctx, vold) &&
                ini_eval_expr(s.new_size_expr, ctx, vnew) &&
                ini_eval_expr(s.depth_size_expr, ctx, vdep);
      if (ev) {
        int64_t so = (int64_t)std::llround(vso);
        int64_t oldsz = (int64_t)std::llround(vold);
        int64_t newsz = (int64_t)std::llround(vnew);
        // Post-stream fields (non-Footer)
        for (const auto& f : s.structure) {
          if (f.before_stream || f.is_footer || f.is_signature || f.is_stream) continue;
          int64_t ni = (f.position - sig.position) + so + oldsz;
          int64_t off = (int64_t)found + ni;
          if (f.size < 0 || off < 0 || (uint64_t)off > len ||
              (uint64_t)f.size > len - (uint64_t)off) {
            ok = false;
            break;
          }
          ctx.vars[f.name] = (double)read_field_value(data + off, f.size, s.big_endian);
        }
        if (ok) {
          for (const auto& c : s.conditions) {
            double cv = 0;
            if (!ini_eval_expr(c, ctx, cv) || std::llround(cv) == 0) {
              ok = false;
              break;
            }
          }
        }
        if (ok) {
          int64_t cand_off = stream_pos + so;
          if (oldsz < 0 || newsz < 0 || cand_off < 0 || (uint64_t)cand_off > len) {
            ok = false;
          } else if (oldsz > 0 && (uint64_t)oldsz > len - (uint64_t)cand_off) {
            ok = false;
          } else if (newsz > (int64_t)kMaxStreamOut && oldsz > 0) {
            ok = false;
          } else {
            Candidate c;
            c.offset = (size_t)cand_off;
            c.old_size = (size_t)oldsz;
            c.new_size = newsz;
            c.stages = s.stages;
            c.infer_old_size = (oldsz == 0);
            c.allow_new_eq_old = true;
            c.explicit_size = true;
            c.priority = 50;
            if (!c.stages.empty()) c.stages.back().new_size_hint = newsz;
            out.push_back(std::move(c));
          }
        }
      } else {
        ok = false;
      }
    }
    if (ok) pos = found + std::max<size_t>((size_t)0, 1);
    else pos = found + 1;
    // Avoid infinite loops; on success old size is unknown here, use found+1 and rely
    // on overlap filtering (keeps multiple valid signature candidates considered).
  }
}

void ini_scan_stream_list(const IniStreamList& s, const uint8_t* data, size_t len, const Options& opt,
                          const std::map<std::string, std::vector<uint8_t>>& resources,
                          std::vector<Candidate>& out) {
  (void)opt;
  (void)resources;
  if (!s.valid || !s.enabled || s.stages.empty() || s.sig_index < 0 ||
      (size_t)s.sig_index >= s.structure1.size())
    return;
  const IniField& sig = s.structure1[(size_t)s.sig_index];
  if (sig.data.empty()) return;

  struct CounterRuntime {
    double start_v = 0, end_v = 0, step_v = 1;
    double current = 0, min_v = 0, max_v = 0;
  };

  auto eval_custom = [&](IniExprContext& ctx) {
    for (int pass = 0; pass < (int)s.custom_exprs.size() + 2; pass++) {
      bool changed = false;
      for (const auto& ce : s.custom_exprs) {
        double v = 0;
        if (ini_eval_expr(ce.second, ctx, v)) {
          double& slot = ctx.vars[ce.first];
          if (slot != v) { slot = v; changed = true; }
        }
      }
      if (!changed) break;
    }
  };
  auto check_conds = [&](const std::vector<std::string>& conds, const IniExprContext& ctx) {
    for (const auto& c : conds) {
      double cv = 0;
      if (!ini_eval_expr(c, ctx, cv) || std::llround(cv) == 0) return false;
    }
    return true;
  };
  auto init_var_names = [&](IniExprContext& ctx) {
    for (const auto& f : s.structure1)
      if (!f.name.empty()) ctx.vars[f.name] = 0.0;
    for (const auto& f : s.structureN)
      if (!f.name.empty()) ctx.vars[f.name] = 0.0;
    for (const auto& f : s.structureS)
      if (!f.name.empty()) ctx.vars[f.name] = 0.0;
    for (size_t i = 0; i < s.counters.size(); i++) {
      std::string idx = std::to_string(i + 1);
      ctx.vars["counter" + idx] = 0.0;
      ctx.vars["countermin" + idx] = 0.0;
      ctx.vars["countermax" + idx] = 0.0;
    }
    for (const auto& ce : s.custom_exprs) ctx.vars[ce.first] = 0.0;
  };

  size_t pos = 0;
  size_t guard = 0;
  while (pos <= len && guard++ < 2000000) {
    size_t found = 0;
    if (!find_bytes(data, len, pos, sig.data, found)) break;

    IniExprContext ctx;
    init_var_names(ctx);

    bool ok1 = true;
    for (size_t yi = 0; yi < s.structure1.size(); yi++) {
      const IniField& f = s.structure1[yi];
      if ((int)yi == s.sig_index) continue;
      int64_t ni = f.position - sig.position;
      int64_t off = (int64_t)found + ni;
      if (f.size < 0 || off < 0 || (uint64_t)off > len || (uint64_t)f.size > len - (uint64_t)off) {
        ok1 = false;
        break;
      }
      ctx.vars[f.name] = (double)read_field_value(data + off, f.size, s.big_endian);
    }
    if (ok1) {
      eval_custom(ctx);
      ok1 = check_conds(s.conditions1, ctx);
    }
    if (!ok1) {
      pos = found + 1;
      continue;
    }

    int64_t loop_pos = ((int64_t)found - sig.position) + s.struct1_total_size;
    std::vector<CounterRuntime> crt(s.counters.size());
    auto sync_counter_vars = [&]() {
      for (size_t i = 0; i < crt.size(); i++) {
        crt[i].min_v = std::min(crt[i].step_v, crt[i].end_v - crt[i].current);
        crt[i].max_v = std::max(crt[i].step_v, crt[i].end_v - crt[i].current);
        std::string idx = std::to_string(i + 1);
        ctx.vars["counter" + idx] = crt[i].current;
        ctx.vars["countermin" + idx] = crt[i].min_v;
        ctx.vars["countermax" + idx] = crt[i].max_v;
      }
    };
    auto update_counter_bounds = [&]() -> bool {
      for (size_t i = 0; i < crt.size(); i++) {
        if (!ini_eval_expr(s.counters[i].start_s, ctx, crt[i].start_v) ||
            !ini_eval_expr(s.counters[i].end_s, ctx, crt[i].end_v) ||
            !ini_eval_expr(s.counters[i].step_s, ctx, crt[i].step_v))
          return false;
      }
      return true;
    };
    auto check_counters = [&]() -> bool {
      for (const auto& c : crt) {
        int64_t cur = std::llround(c.current);
        int64_t a = std::llround(c.start_v);
        int64_t b = std::llround(c.end_v);
        if (c.step_v >= 0) {
          if (cur < a || cur > b) return false;
        } else {
          if (cur > a || cur < b) return false;
        }
      }
      return true;
    };

    bool cnt_ok = update_counter_bounds();
    if (cnt_ok) {
      for (auto& c : crt) c.current = c.start_v;
      sync_counter_vars();
    }

    size_t iter = 0;
    while (cnt_ok && (crt.empty() || check_counters()) && iter++ < 1000000) {
      bool iter_ok = true;
      for (const auto& f : s.structureN) {
        if (f.size < 0 || loop_pos < 0 || (uint64_t)loop_pos > len ||
            (uint64_t)f.size > len - (uint64_t)loop_pos) {
          iter_ok = false;
          loop_pos = (int64_t)len + 1; // force exit just like PrecompINIEx Status=Fail on OOB
          break;
        }
        ctx.vars[f.name] = (double)read_field_value(data + loop_pos, f.size, s.big_endian);
        loop_pos += f.size;
      }
      if (loop_pos > (int64_t)len && !s.structureN.empty() && !iter_ok) break;

      if (iter_ok) {
        eval_custom(ctx);
        iter_ok = check_conds(s.conditionsN, ctx);
      }
      if (iter_ok) {
        double vsp = 0;
        if (!ini_eval_expr(s.stream_position_expr, ctx, vsp)) {
          iter_ok = false;
        } else {
          int64_t stream_pos1 = (int64_t)found + (int64_t)std::llround(vsp);
          int64_t stream_pos2 = stream_pos1;
          for (const auto& f : s.structureS) {
            if (!f.before_stream) continue;
            if (f.is_stream) {
              stream_pos1 = stream_pos2;
              continue;
            }
            if (f.size < 0 || stream_pos2 < 0 || (uint64_t)stream_pos2 > len ||
                (uint64_t)f.size > len - (uint64_t)stream_pos2) {
              iter_ok = false;
              break;
            }
            ctx.vars[f.name] = (double)read_field_value(data + stream_pos2, f.size, s.big_endian);
            stream_pos2 += f.size;
          }
          if (iter_ok) {
            eval_custom(ctx);
            double vso = 0, vold = 0, vnew = 0, vdep = 0;
            bool ev = ini_eval_expr(s.stream_offset_expr, ctx, vso) &&
                      ini_eval_expr(s.old_size_expr, ctx, vold) &&
                      ini_eval_expr(s.new_size_expr, ctx, vnew) &&
                      ini_eval_expr(s.depth_size_expr, ctx, vdep);
            if (!ev) {
              iter_ok = false;
            } else {
              int64_t so = (int64_t)std::llround(vso);
              int64_t oldsz = (int64_t)std::llround(vold);
              int64_t newsz = (int64_t)std::llround(vnew);
              for (const auto& f : s.structureS) {
                if (f.before_stream) continue;
                int64_t rpos = stream_pos2 + oldsz;
                if (f.size < 0 || rpos < 0 || (uint64_t)rpos > len ||
                    (uint64_t)f.size > len - (uint64_t)rpos) {
                  iter_ok = false;
                  break;
                }
                ctx.vars[f.name] = (double)read_field_value(data + rpos, f.size, s.big_endian);
                stream_pos2 += f.size;
              }
              if (iter_ok && check_conds(s.conditionsS, ctx)) {
                int64_t cand_off = stream_pos1 + so;
                if (oldsz >= 0 && newsz >= 0 && cand_off >= 0 && (uint64_t)cand_off <= len &&
                    (oldsz == 0 || (uint64_t)oldsz <= len - (uint64_t)cand_off) &&
                    !(oldsz > 0 && newsz > (int64_t)kMaxStreamOut)) {
                  Candidate c;
                  c.offset = (size_t)cand_off;
                  c.old_size = (size_t)oldsz;
                  c.new_size = newsz;
                  c.stages = s.stages;
                  c.infer_old_size = (oldsz == 0);
                  c.allow_new_eq_old = true;
                  c.explicit_size = true;
                  c.priority = 50;
                  if (!c.stages.empty()) c.stages.back().new_size_hint = newsz;
                  out.push_back(std::move(c));
                }
              }
            }
          }
        }
      }
      if (crt.empty()) break;
      if (!update_counter_bounds()) break;
      bool any_zero_step = false;
      for (auto& c : crt) {
        if (std::llround(c.step_v) == 0) { any_zero_step = true; break; }
        c.current += c.step_v;
      }
      if (any_zero_step) break;
      sync_counter_vars();
    }
    pos = found + 1;
  }
}

} // namespace xtool
