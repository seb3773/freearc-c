/*
 * fpm-ignore - FreeArc Plugin Module (FPM) for .arcignore / .gitignore and
 *              size-based PRE_ADD filtering (zero external dependencies)
 *
 * Capabilities: FPM_CAP_HOOK | FPM_CAP_PRE_ADD
 *
 * Options (--fpm=ignore:<opt1>,<opt2>... or ';' separated):
 *   file=<path>          Explicit ignore rules file (alias: rules; repeatable)
 *   auto=0|1             Auto-load .arcignore / .gitignore from scanned dirs (default: 1)
 *   arcignore=0|1        Include auto-discovered .arcignore files (default: 1)
 *   gitignore=0|1        Include auto-discovered .gitignore files (default: 1)
 *   preset=none|dev|cache|all  Built-in ignore presets (default: none)
 *   max_size=<sz>        Exclude regular files larger than <sz> (e.g. 100m, 2g)
 *   min_size=<sz>        Exclude regular files smaller than <sz>
 *   skip_empty=0|1       Exclude 0-byte regular files (default: 0)
 *   dry_run=0|1          Preview exclusions without creating an archive (default: 0)
 *   out=<path>           Write JSONL report of excluded entries + summary
 *   verbose=0|1          Log each excluded entry (default: 0; on in dry_run)
 *   stem=0|1             Override --checksum-stem when computing default out path
 *   soft=0|1             Warn instead of failing on unreadable rules/report file
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#endif

#include "../fpm.h"

namespace {

static const size_t kMaxRulesFileBytes = 1024u * 1024u;
static const size_t kMaxVerboseLogs = 200u;

struct Rule {
  std::string pattern;
  std::string base_dir; /* normalized with '/', no trailing '/'; empty = global */
  std::string raw;
  bool negated;
  bool dir_only;
  bool anchored;
};

struct IgnoreState {
  std::vector<std::string> rule_files;
  std::string preset;
  std::string out_path;
  bool auto_discover;
  bool use_arcignore;
  bool use_gitignore;
  bool skip_empty;
  bool dry_run;
  bool verbose;
  bool soft_fail;
  int stem_override;
  uint64_t max_size; /* 0 = unlimited */
  uint64_t min_size; /* 0 = disabled */

  std::vector<Rule> rules;
  std::map<std::string, bool> scanned_dirs;
  uint64_t expected_entries;
  uint64_t seen_entries;
  uint64_t kept_files;
  uint64_t kept_dirs;
  uint64_t skipped_files;
  uint64_t skipped_dirs;
  uint64_t skipped_bytes;
  uint64_t logged_skips;
  FILE *out_fp;
  std::string resolved_out;

  IgnoreState()
      : preset("none"), auto_discover(true), use_arcignore(true),
        use_gitignore(true), skip_empty(false), dry_run(false), verbose(false),
        soft_fail(false), stem_override(-1), max_size(0), min_size(0),
        expected_entries(0), seen_entries(0), kept_files(0), kept_dirs(0),
        skipped_files(0), skipped_dirs(0), skipped_bytes(0), logged_skips(0),
        out_fp(NULL) {}

  void close_out() {
    if (out_fp) {
      fclose(out_fp);
      out_fp = NULL;
    }
  }

  void reset_run() {
    close_out();
    rules.clear();
    scanned_dirs.clear();
    expected_entries = 0;
    seen_entries = 0;
    kept_files = 0;
    kept_dirs = 0;
    skipped_files = 0;
    skipped_dirs = 0;
    skipped_bytes = 0;
    logged_skips = 0;
    resolved_out.clear();
  }
};

static std::map<void *, IgnoreState> *g_states = NULL;

static std::map<void *, IgnoreState> &states() {
  if (!g_states)
    g_states = new std::map<void *, IgnoreState>();
  return *g_states;
}

static void erase_state(void *inst) {
  if (!g_states)
    return;
  std::map<void *, IgnoreState>::iterator it = g_states->find(inst);
  if (it != g_states->end()) {
    it->second.close_out();
    g_states->erase(it);
  }
  if (g_states->empty()) {
    delete g_states;
    g_states = NULL;
  }
}

/* ---------------- Helpers ---------------- */

static FILE *open_utf8(const std::string &path, const char *mode) {
#ifdef _WIN32
  int wp = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, NULL, 0);
  int wm = MultiByteToWideChar(CP_UTF8, 0, mode, -1, NULL, 0);
  if (wp > 0 && wm > 0) {
    std::vector<wchar_t> wpath(wp), wmode(wm);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wpath[0], wp);
    MultiByteToWideChar(CP_UTF8, 0, mode, -1, &wmode[0], wm);
    return _wfopen(&wpath[0], &wmode[0]);
  }
#endif
  return fopen(path.c_str(), mode);
}

static void trim_inplace(std::string &s) {
  while (!s.empty() && isspace((unsigned char)s[0]))
    s.erase(0, 1);
  while (!s.empty() && isspace((unsigned char)s[s.size() - 1]))
    s.erase(s.size() - 1, 1);
}

static std::string to_lower_copy(const std::string &s) {
  std::string out = s;
  for (size_t i = 0; i < out.size(); i++)
    out[i] = (char)tolower((unsigned char)out[i]);
  return out;
}

static std::string norm_slashes(const std::string &p) {
  std::string out;
  out.reserve(p.size());
  for (size_t i = 0; i < p.size(); i++) {
    char c = (p[i] == '\\') ? '/' : p[i];
    if (c == '/' && !out.empty() && out[out.size() - 1] == '/')
      continue;
    out.push_back(c);
  }
  while (out.size() > 1 && out[out.size() - 1] == '/')
    out.erase(out.size() - 1);
  if (out.compare(0, 2, "./") == 0)
    out.erase(0, 2);
  if (out == ".")
    out.clear();
  return out;
}

static std::string parent_dir_raw(const std::string &p) {
  size_t sl = p.find_last_of("/\\");
  if (sl == std::string::npos)
    return "";
  if (sl == 0)
    return p.substr(0, 1);
  return p.substr(0, sl);
}

static std::string join_raw(const std::string &dir, const std::string &name) {
  if (dir.empty())
    return name;
  char last = dir[dir.size() - 1];
  if (last == '/' || last == '\\')
    return dir + name;
#ifdef _WIN32
  return dir + "\\" + name;
#else
  return dir + "/" + name;
#endif
}

static bool parse_bool(const std::string &v, bool &out) {
  std::string lv = to_lower_copy(v);
  if (lv == "1" || lv == "true" || lv == "yes" || lv == "on") {
    out = true;
    return true;
  }
  if (lv == "0" || lv == "false" || lv == "no" || lv == "off") {
    out = false;
    return true;
  }
  return false;
}

static bool parse_size_bytes(const std::string &v, uint64_t &out) {
  if (v.empty())
    return false;
  std::string lv = to_lower_copy(v);
  size_t pos = 0;
  while (pos < lv.size() && isdigit((unsigned char)lv[pos]))
    pos++;
  if (pos == 0)
    return false;
  uint64_t val = 0;
  for (size_t i = 0; i < pos; i++) {
    uint64_t d = (uint64_t)(lv[i] - '0');
    if (val > (UINT64_MAX - d) / 10u)
      return false;
    val = val * 10u + d;
  }
  std::string suf = lv.substr(pos);
  uint64_t mul = 1;
  if (suf.empty() || suf == "b")
    mul = 1;
  else if (suf == "k" || suf == "kb" || suf == "kib")
    mul = 1024ULL;
  else if (suf == "m" || suf == "mb" || suf == "mib")
    mul = 1024ULL * 1024ULL;
  else if (suf == "g" || suf == "gb" || suf == "gib")
    mul = 1024ULL * 1024ULL * 1024ULL;
  else if (suf == "t" || suf == "tb" || suf == "tib")
    mul = 1024ULL * 1024ULL * 1024ULL * 1024ULL;
  else
    return false;
  if (val > UINT64_MAX / mul)
    return false;
  out = val * mul;
  return true;
}

static void write_json_str(FILE *fp, const std::string &s) {
  fputc('"', fp);
  for (size_t i = 0; i < s.size(); i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == '"')
      fputs("\\\"", fp);
    else if (c == '\\')
      fputs("\\\\", fp);
    else if (c == '\n')
      fputs("\\n", fp);
    else if (c == '\r')
      fputs("\\r", fp);
    else if (c == '\t')
      fputs("\\t", fp);
    else if (c < 0x20 || c >= 0x80u)
      fprintf(fp, "\\u%04x", (unsigned)c);
    else
      fputc((char)c, fp);
  }
  fputc('"', fp);
}

/* ---------------- Glob & .gitignore rule engine ---------------- */

static bool char_eq(char a, char b) {
#ifdef _WIN32
  return tolower((unsigned char)a) == tolower((unsigned char)b);
#else
  return a == b;
#endif
}

static bool match_char_class(const char *pat, size_t plen, size_t pi, char ch,
                             size_t &next_pi) {
  const char *p = pat + pi + 1;
  const char *end = pat + plen;
  bool neg = false;
  if (p < end && (*p == '!' || *p == '^')) {
    neg = true;
    p++;
  }
  bool matched = false;
  bool closed = false;
  bool first = true;
  while (p < end) {
    if (*p == ']' && !first) {
      closed = true;
      break;
    }
    first = false;
    char c1 = *p++;
    if (c1 == '\\' && p < end)
      c1 = *p++;
    if (p + 1 < end && p[0] == '-' && p[1] != ']') {
      p++;
      char c2 = *p++;
      if (c2 == '\\' && p < end)
        c2 = *p++;
      unsigned char sc = (unsigned char)ch;
      unsigned char lo = (unsigned char)c1;
      unsigned char hi = (unsigned char)c2;
#ifdef _WIN32
      sc = (unsigned char)tolower(sc);
      lo = (unsigned char)tolower(lo);
      hi = (unsigned char)tolower(hi);
#endif
      if (sc >= lo && sc <= hi)
        matched = true;
    } else if (char_eq(c1, ch)) {
      matched = true;
    }
  }
  if (!closed)
    return false;
  if (ch == '/' || matched == neg)
    return false;
  next_pi = (size_t)(p - pat) + 1;
  return true;
}

static bool glob_match_dp(const char *pat, size_t plen, size_t pi,
                          const char *str, size_t slen, size_t si,
                          std::vector<uint8_t> &memo, size_t stride) {
  uint8_t &slot = memo[pi * stride + si];
  if (slot != 0)
    return slot == 2;

  bool res = false;
  if (pi >= plen) {
    res = (si >= slen);
  } else if (pat[pi] == '\\' && pi + 1 < plen) {
    res = (si < slen && char_eq(pat[pi + 1], str[si]) &&
           glob_match_dp(pat, plen, pi + 2, str, slen, si + 1, memo, stride));
  } else if (pat[pi] == '*') {
    if (pi + 1 < plen && pat[pi + 1] == '*') {
      size_t npi = pi + 1;
      while (npi + 1 < plen && pat[npi + 1] == '*')
        npi++;
      if (npi + 1 < plen && pat[npi + 1] == '/') {
        /* Double-star followed by slash: zero or more directory segments */
        if (glob_match_dp(pat, plen, npi + 2, str, slen, si, memo, stride)) {
          res = true;
        } else {
          for (size_t k = si; k < slen; k++) {
            if (str[k] == '/' &&
                glob_match_dp(pat, plen, npi + 2, str, slen, k + 1, memo, stride)) {
              res = true;
              break;
            }
          }
        }
      } else {
        /* "**": match anything including '/' */
        for (size_t k = si; k <= slen; k++) {
          if (glob_match_dp(pat, plen, npi + 1, str, slen, k, memo, stride)) {
            res = true;
            break;
          }
        }
      }
    } else {
      /* Single '*': match anything except '/' */
      for (size_t k = si; k <= slen; k++) {
        if (glob_match_dp(pat, plen, pi + 1, str, slen, k, memo, stride)) {
          res = true;
          break;
        }
        if (k == slen || str[k] == '/')
          break;
      }
    }
  } else if (pat[pi] == '?') {
    res = (si < slen && str[si] != '/' &&
           glob_match_dp(pat, plen, pi + 1, str, slen, si + 1, memo, stride));
  } else if (pat[pi] == '[') {
    size_t next_pi = pi;
    if (si < slen && match_char_class(pat, plen, pi, str[si], next_pi)) {
      res = glob_match_dp(pat, plen, next_pi, str, slen, si + 1, memo, stride);
    } else if (si < slen && next_pi == pi) {
      /* Unclosed '[': match literal '[' */
      res = (char_eq('[', str[si]) &&
             glob_match_dp(pat, plen, pi + 1, str, slen, si + 1, memo, stride));
    }
  } else {
    res = (si < slen && char_eq(pat[pi], str[si]) &&
           glob_match_dp(pat, plen, pi + 1, str, slen, si + 1, memo, stride));
  }

  slot = res ? 2 : 1;
  return res;
}

static bool glob_match(const char *pat, const char *str) {
  if (!pat || !str)
    return false;
  size_t plen = strlen(pat);
  size_t slen = strlen(str);
  if (plen > 4096 || slen > 8192 || (plen + 1) * (slen + 1) > 4000000u)
    return false;
  std::vector<uint8_t> memo((plen + 1) * (slen + 1), 0);
  return glob_match_dp(pat, plen, 0, str, slen, 0, memo, slen + 1);
}

static bool add_rule_line(std::vector<Rule> &rules, const std::string &raw_line,
                          const std::string &base_dir) {
  std::string ln = raw_line;
  if (!ln.empty() && ln[ln.size() - 1] == '\r')
    ln.erase(ln.size() - 1);
  /* Strip trailing unescaped spaces (.gitignore semantics) */
  while (!ln.empty() && (ln[ln.size() - 1] == ' ' || ln[ln.size() - 1] == '\t')) {
    if (ln.size() >= 2 && ln[ln.size() - 2] == '\\')
      break;
    ln.erase(ln.size() - 1);
  }
  if (ln.empty() || ln[0] == '#')
    return false;

  Rule r;
  r.raw = ln;
  r.base_dir = norm_slashes(base_dir);
  r.negated = false;
  r.dir_only = false;
  r.anchored = false;

  if (ln[0] == '!') {
    r.negated = true;
    ln.erase(0, 1);
  } else if (ln.compare(0, 2, "\\#") == 0 || ln.compare(0, 2, "\\!") == 0) {
    ln.erase(0, 1);
  }
  if (ln.empty())
    return false;

  if (ln[ln.size() - 1] == '/') {
    r.dir_only = true;
    while (!ln.empty() && ln[ln.size() - 1] == '/')
      ln.erase(ln.size() - 1);
  }
  if (ln.empty())
    return false;

  size_t sl = ln.find('/');
  if (sl != std::string::npos) {
    r.anchored = true;
    if (ln[0] == '/')
      ln.erase(0, 1);
  }
  r.pattern = ln;
  rules.push_back(r);
  return true;
}

static void add_preset_rules(std::vector<Rule> &rules,
                             const std::string &preset) {
  std::string lp = to_lower_copy(preset);
  if (lp == "dev" || lp == "all") {
    static const char *kDev[] = {
        ".git/", "node_modules/", "target/", "dist/", "__pycache__/",
        ".venv/", "venv/", ".pytest_cache/", ".mypy_cache/", "*.pyc",
        "*.pyo", "*.o", "*.obj"};
    for (size_t i = 0; i < sizeof(kDev) / sizeof(kDev[0]); i++)
      add_rule_line(rules, kDev[i], "");
  }
  if (lp == "cache" || lp == "all") {
    static const char *kCache[] = {
        "*.tmp", "*.temp", "*.bak", "*.swp", "*.swo", "*~",
        "Thumbs.db", ".DS_Store", "desktop.ini", ".cache/"};
    for (size_t i = 0; i < sizeof(kCache) / sizeof(kCache[0]); i++)
      add_rule_line(rules, kCache[i], "");
  }
}

static bool load_rules_file(const std::string &path,
                            const std::string &base_dir,
                            std::vector<Rule> &rules, std::string &err) {
  FILE *fp = open_utf8(path, "rb");
  if (!fp) {
    err = "cannot read ignore file: " + path;
    return false;
  }
  std::string content;
  char buf[4096];
  for (;;) {
    size_t n = fread(buf, 1, sizeof(buf), fp);
    if (n > 0) {
      if (content.size() + n > kMaxRulesFileBytes) {
        fclose(fp);
        err = "ignore file too large (>1 MiB): " + path;
        return false;
      }
      content.append(buf, n);
    }
    if (n < sizeof(buf))
      break;
  }
  fclose(fp);

  size_t pos = 0;
  while (pos < content.size()) {
    size_t nl = content.find('\n', pos);
    std::string line = (nl == std::string::npos) ? content.substr(pos)
                                                 : content.substr(pos, nl - pos);
    add_rule_line(rules, line, base_dir);
    if (nl == std::string::npos)
      break;
    pos = nl + 1;
  }
  return true;
}

static bool rule_matches_path(const Rule &r, const std::string &rel,
                              bool is_dir) {
  std::string sub = rel;
  if (!r.base_dir.empty()) {
    if (rel.size() <= r.base_dir.size())
      return false;
    if (rel.compare(0, r.base_dir.size(), r.base_dir) != 0 ||
        rel[r.base_dir.size()] != '/')
      return false;
    sub = rel.substr(r.base_dir.size() + 1);
  }
  if (sub.empty())
    return false;

  if (r.anchored) {
    if (r.dir_only) {
      if (is_dir && glob_match(r.pattern.c_str(), sub.c_str()))
        return true;
      /* Check every parent directory prefix */
      size_t p = sub.find('/');
      while (p != std::string::npos) {
        if (glob_match(r.pattern.c_str(), sub.substr(0, p).c_str()))
          return true;
        p = sub.find('/', p + 1);
      }
      return false;
    }
    if (glob_match(r.pattern.c_str(), sub.c_str()))
      return true;
    /* Also exclude files inside an excluded directory */
    size_t p = sub.find('/');
    while (p != std::string::npos) {
      if (glob_match(r.pattern.c_str(), sub.substr(0, p).c_str()))
        return true;
      p = sub.find('/', p + 1);
    }
    return false;
  }

  /* Unanchored: test basename and every parent directory component */
  size_t start = 0;
  for (;;) {
    size_t sl = sub.find('/', start);
    bool is_last = (sl == std::string::npos);
    std::string seg = is_last ? sub.substr(start) : sub.substr(start, sl - start);
    if (!seg.empty()) {
      bool seg_is_dir = !is_last || is_dir;
      if ((!r.dir_only || seg_is_dir) && glob_match(r.pattern.c_str(), seg.c_str()))
        return true;
    }
    if (is_last)
      break;
    start = sl + 1;
  }
  return false;
}

static void maybe_discover_dir_rules(IgnoreState &st, const char *rel_c,
                                     const char *disk_c) {
  if (!st.auto_discover || (!st.use_arcignore && !st.use_gitignore))
    return;
  if (!rel_c || !disk_c || !*disk_c)
    return;
  std::string rel = norm_slashes(rel_c);
  std::string d_dir = parent_dir_raw(disk_c);
  std::string r_dir = parent_dir_raw(rel);
  /* Collect aligned (disk_dir, rel_dir) pairs from leaf up to archive root,
   * never ascending past r_dir == "" (so rules outside the input tree are not read),
   * then apply root-to-leaf so child .gitignore/.arcignore override parents. */
  std::vector<std::pair<std::string, std::string> > chain;
  for (int depth = 0; depth < 64; depth++) {
    std::string eff_d = d_dir.empty() ? std::string(".") : d_dir;
    chain.push_back(std::make_pair(eff_d, r_dir));
    if (r_dir.empty())
      break;
    std::string next_d = parent_dir_raw(d_dir);
    std::string next_r = parent_dir_raw(r_dir);
    if (next_d == d_dir && next_r == r_dir)
      break;
    d_dir = next_d;
    r_dir = next_r;
  }
  for (size_t i = chain.size(); i > 0; i--) {
    const std::string &dd = chain[i - 1].first;
    const std::string &rr = chain[i - 1].second;
    if (st.scanned_dirs.find(dd) != st.scanned_dirs.end())
      continue;
    st.scanned_dirs[dd] = true;
    std::string err;
    if (st.use_gitignore)
      (void)load_rules_file(join_raw(dd, ".gitignore"), rr, st.rules, err);
    if (st.use_arcignore)
      (void)load_rules_file(join_raw(dd, ".arcignore"), rr, st.rules, err);
  }
}

static bool eval_ignore(const IgnoreState &st, const std::string &rel,
                        bool is_dir, bool is_symlink, uint64_t size,
                        std::string &reason, std::string &rule_txt) {
  if (!is_dir && !is_symlink) {
    if (st.skip_empty && size == 0) {
      reason = "empty";
      rule_txt = "skip_empty=1";
      return true;
    }
    if (st.min_size > 0 && size < st.min_size) {
      reason = "min_size";
      rule_txt = "min_size";
      return true;
    }
    if (st.max_size > 0 && size > st.max_size) {
      reason = "max_size";
      rule_txt = "max_size";
      return true;
    }
  }
  bool ignored = false;
  std::string matched;
  for (size_t i = 0; i < st.rules.size(); i++) {
    if (rule_matches_path(st.rules[i], rel, is_dir)) {
      ignored = !st.rules[i].negated;
      matched = st.rules[i].raw;
    }
  }
  if (ignored) {
    reason = "rule";
    rule_txt = matched;
  }
  return ignored;
}

static bool parse_params(const char *params, IgnoreState &st, std::string &err) {
  if (!params || !*params)
    return true;
  std::string s(params);
  char delim = (s.find(';') != std::string::npos) ? ';' : ',';
  size_t pos = 0;
  while (pos < s.size()) {
    size_t sep = s.find(delim, pos);
    std::string tok = (sep == std::string::npos) ? s.substr(pos)
                                                 : s.substr(pos, sep - pos);
    pos = (sep == std::string::npos) ? s.size() : sep + 1;
    trim_inplace(tok);
    if (tok.empty())
      continue;
    size_t eq = tok.find('=');
    if (eq == std::string::npos) {
      std::string lt = to_lower_copy(tok);
      if (lt == "dry_run" || lt == "dry")
        st.dry_run = true;
      else if (lt == "skip_empty")
        st.skip_empty = true;
      else if (lt == "verbose" || lt == "v")
        st.verbose = true;
      else if (lt == "stem")
        st.stem_override = 1;
      else if (lt == "soft")
        st.soft_fail = true;
      else if (lt == "dev" || lt == "cache" || lt == "all")
        st.preset = lt;
      else {
        err = "unexpected option token '" + tok + "'";
        return false;
      }
      continue;
    }
    std::string k = to_lower_copy(tok.substr(0, eq));
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    bool b = false;
    if (k == "file" || k == "rules") {
      if (v.empty()) {
        err = "file= requires a non-empty path";
        return false;
      }
      st.rule_files.push_back(v);
    } else if (k == "auto") {
      if (!parse_bool(v, st.auto_discover)) {
        err = "invalid auto value (expected 0|1)";
        return false;
      }
    } else if (k == "arcignore") {
      if (!parse_bool(v, st.use_arcignore)) {
        err = "invalid arcignore value (expected 0|1)";
        return false;
      }
    } else if (k == "gitignore") {
      if (!parse_bool(v, st.use_gitignore)) {
        err = "invalid gitignore value (expected 0|1)";
        return false;
      }
    } else if (k == "preset") {
      std::string lv = to_lower_copy(v);
      if (lv != "none" && lv != "dev" && lv != "cache" && lv != "all") {
        err = "invalid preset (expected none|dev|cache|all)";
        return false;
      }
      st.preset = lv;
    } else if (k == "max_size") {
      if (!parse_size_bytes(v, st.max_size)) {
        err = "invalid max_size value (e.g. 100m, 2g)";
        return false;
      }
    } else if (k == "min_size") {
      if (!parse_size_bytes(v, st.min_size)) {
        err = "invalid min_size value (e.g. 1k, 64)";
        return false;
      }
    } else if (k == "skip_empty") {
      if (!parse_bool(v, st.skip_empty)) {
        err = "invalid skip_empty value (expected 0|1)";
        return false;
      }
    } else if (k == "dry_run" || k == "dry") {
      if (!parse_bool(v, st.dry_run)) {
        err = "invalid dry_run value (expected 0|1)";
        return false;
      }
    } else if (k == "out") {
      st.out_path = v;
    } else if (k == "verbose" || k == "v") {
      if (!parse_bool(v, st.verbose)) {
        err = "invalid verbose value (expected 0|1)";
        return false;
      }
    } else if (k == "stem") {
      if (!parse_bool(v, b)) {
        err = "invalid stem value (expected 0|1)";
        return false;
      }
      st.stem_override = b ? 1 : 0;
    } else if (k == "soft") {
      if (!parse_bool(v, st.soft_fail)) {
        err = "invalid soft value (expected 0|1)";
        return false;
      }
    } else {
      err = "unknown option '" + k + "'";
      return false;
    }
  }
  return true;
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    IgnoreState &st = states()[instance];
    st = IgnoreState();
    callback(instance, FPM_CB_SET_ID, (void *)"ignore", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)".arcignore / .gitignore and size-based PRE_ADD file filter",
             0);
    callback(instance, FPM_CB_SET_HELP,
             (void *)"Usage: --fpm=ignore[:opt1,opt2,...]\n"
                     "  file=<path>          Explicit rules file (alias: rules; repeatable)\n"
                     "  auto=0|1             Auto-load .arcignore/.gitignore (default: 1)\n"
                     "  arcignore=0|1, gitignore=0|1\n"
                     "  preset=none|dev|cache|all  Built-in ignore presets\n"
                     "  max_size=<sz>, min_size=<sz>, skip_empty=0|1\n"
                     "  dry_run=0|1          Preview exclusions without creating archive\n"
                     "  out=<path>           Write JSONL report of excluded entries\n"
                     "  verbose=0|1, stem=0|1, soft=0|1",
             0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK | FPM_CAP_PRE_ADD);
    char params[2048];
    params[0] = '\0';
    int n = callback(instance, FPM_CB_GET_PARAMSTR, params,
                     (int64_t)sizeof(params));
    std::string err;
    if (n >= (int)sizeof(params)) {
      err = "option string exceeds 2047 bytes";
      callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
      erase_state(instance);
      return FPM_ERROR_INVALID_PARAM;
    }
    if (n > 0 && !parse_params(params, st, err)) {
      callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
      erase_state(instance);
      return FPM_ERROR_INVALID_PARAM;
    }
    if (st.soft_fail)
      callback(instance, FPM_CB_SET_SOFT_FAIL, NULL, 1);
    return FPM_OK;
  }

  case FPM_DONE:
    erase_state(instance);
    return FPM_OK;

  case FPM_ARCHIVE_BEGIN: {
    IgnoreState &st = states()[instance];
    st.reset_run();
    const FpmArchiveInfo *info = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &info, 0);
    if (sz >= (int)sizeof(FpmArchiveInfo) && info)
      st.expected_entries = info->entry_count;

    add_preset_rules(st.rules, st.preset);
    for (size_t i = 0; i < st.rule_files.size(); i++) {
      std::string err;
      if (!load_rules_file(st.rule_files[i], "", st.rules, err)) {
        callback(instance, FPM_CB_LOG, (void *)err.c_str(),
                 st.soft_fail ? FPM_LOG_WARN : FPM_LOG_ERROR);
        if (!st.soft_fail)
          return FPM_ACTION_ABORT;
      }
    }
    if (!st.out_path.empty()) {
      if (st.out_path == "auto") {
        char sc_buf[4096];
        sc_buf[0] = '\0';
        int sn = callback(instance, FPM_CB_GET_SIDECAR_PATH, sc_buf,
                          (int64_t)sizeof(sc_buf));
        std::string base = (sn > 0 && sc_buf[0]) ? std::string(sc_buf) : "archive";
        if (st.stem_override == 0 && info && info->archive_path && info->archive_path[0])
          base = info->archive_path;
        else if (st.stem_override == 1) {
          size_t sl = base.find_last_of("/\\");
          size_t dot = base.find_last_of('.');
          if (dot != std::string::npos && (sl == std::string::npos || dot > sl) &&
              base.size() - dot == 4 &&
              tolower((unsigned char)base[dot + 1]) == 'a' &&
              tolower((unsigned char)base[dot + 2]) == 'r' &&
              tolower((unsigned char)base[dot + 3]) == 'c')
            base.resize(dot);
        }
        st.resolved_out = base + ".ignore.jsonl";
      } else {
        st.resolved_out = st.out_path;
      }
      st.out_fp = open_utf8(st.resolved_out, "wb");
      if (!st.out_fp) {
        std::string err = "cannot open ignore report for write: " + st.resolved_out;
        callback(instance, FPM_CB_LOG, (void *)err.c_str(),
                 st.soft_fail ? FPM_LOG_WARN : FPM_LOG_ERROR);
        if (!st.soft_fail)
          return FPM_ACTION_ABORT;
      }
    }
    return FPM_OK;
  }

  case FPM_ENTRY: {
    IgnoreState &st = states()[instance];
    const FpmEntryInfo *e = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz < (int)sizeof(FpmEntryInfo) || !e)
      return FPM_ERROR_INVALID_PARAM;
    if (e->stage != FPM_STAGE_PRE_ADD)
      return FPM_OK;

    st.seen_entries++;
    bool is_dir = (e->flags & FPM_ENTRY_IS_DIR) != 0;
    bool is_sym = (e->flags & FPM_ENTRY_IS_SYMLINK) != 0;
    maybe_discover_dir_rules(st, e->rel_path, e->disk_path);
    std::string rel = e->rel_path ? norm_slashes(e->rel_path) : "";
    std::string reason, rule_txt;
    bool skip = eval_ignore(st, rel, is_dir, is_sym, e->size, reason, rule_txt);
    if (skip) {
      if (is_dir)
        st.skipped_dirs++;
      else {
        st.skipped_files++;
        st.skipped_bytes += e->size;
      }
      if (st.out_fp) {
        fputs("{\"kind\":\"skip\",\"reason\":", st.out_fp);
        write_json_str(st.out_fp, reason);
        fputs(",\"rule\":", st.out_fp);
        write_json_str(st.out_fp, rule_txt);
        fputs(",\"path\":", st.out_fp);
        write_json_str(st.out_fp, rel);
        fprintf(st.out_fp, ",\"is_dir\":%s,\"size\":%llu}\n",
                is_dir ? "true" : "false", (unsigned long long)e->size);
      }
      if ((st.verbose || st.dry_run) && st.logged_skips < kMaxVerboseLogs) {
        std::string msg = std::string(st.dry_run ? "would skip [" : "skip [") +
                          reason + ":" + rule_txt + "] " + rel;
        callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_INFO);
        st.logged_skips++;
      }
    } else {
      if (is_dir)
        st.kept_dirs++;
      else
        st.kept_files++;
    }

    if (st.dry_run && st.expected_entries > 0 &&
        st.seen_entries >= st.expected_entries)
      return FPM_ACTION_STOP;
    return skip ? FPM_ACTION_SKIP : FPM_ACTION_ALLOW;
  }

  case FPM_ARCHIVE_END: {
    IgnoreState &st = states()[instance];
    if (st.seen_entries > 0) {
      if (st.out_fp) {
        fprintf(st.out_fp,
                "{\"kind\":\"summary\",\"dry_run\":%s,\"kept_files\":%llu,"
                "\"kept_dirs\":%llu,\"skipped_files\":%llu,\"skipped_dirs\":%llu,"
                "\"skipped_bytes\":%llu,\"rules\":%llu}\n",
                st.dry_run ? "true" : "false",
                (unsigned long long)st.kept_files,
                (unsigned long long)st.kept_dirs,
                (unsigned long long)st.skipped_files,
                (unsigned long long)st.skipped_dirs,
                (unsigned long long)st.skipped_bytes,
                (unsigned long long)st.rules.size());
      }
      char msg[256];
      snprintf(msg, sizeof(msg),
               "%s: kept %llu file(s), skipped %llu file(s) + %llu dir(s) (%llu bytes)",
               st.dry_run ? "dry-run" : "filtered",
               (unsigned long long)st.kept_files,
               (unsigned long long)st.skipped_files,
               (unsigned long long)st.skipped_dirs,
               (unsigned long long)st.skipped_bytes);
      callback(instance, FPM_CB_LOG, msg, FPM_LOG_INFO);
    }
    st.reset_run();
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}
