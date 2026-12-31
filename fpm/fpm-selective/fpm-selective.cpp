/*
 * fpm-selective - FreeArc Plugin Module (FPM) for selective repack
 *                 classification and @listfile export
 *
 * Classifies a game tree into required vs separable categories using user
 * rules (rules=<path>) first, then context-guarded heuristics sharing
 * fpm/common/lang_detect.h with fpm-repack. Strictly path/name/extension
 * based in v1 (no file header reads): identical behavior across PRE_ADD
 * (dry_run=1), ADD (note: m/M emit FPM before unlink in src/arc.cpp), and LIST.
 *
 * Only non-directory file entries are emitted to @listfile outputs so passing
 * @<base>.selective.<cat> to `arc a` never pulls unintended directory trees.
 *
 * Options (passed via --fpm=selective:<opt1>,<opt2>... or ';' separated):
 *   rules=<path>        User rule file: `<category> <glob>` per line
 *                       (# comments, ** / * / ? globs, case-insensitive,
 *                       `required` locks required, `-<cat>` suppresses tag)
 *   lang=<spec>         Dedicated lang-* lists to emit (e.g. lang=fr+en, or
 *                       ';'-delimited opts with lang=fr,en). Default: all.
 *   keep_lang=<spec>    Language(s) kept in `required` (unless another
 *                       separable tag >= minconf applies or rules= overrides)
 *   minconf=<0..1>      Heuristic acceptance threshold (default: 0.6)
 *   out=<dir>           Output directory for sidecars (default: archive dir)
 *   prefix=<name>       Explicit output basename (overrides archive name/stem)
 *   stem=1|0            Override --checksum-stem for output basename
 *   dry_run=1|0         Stop cleanly (FPM_ACTION_STOP, rc=0) in PRE_ADD (def 0)
 *   jsonl=1|0           Write <base>.selective.jsonl (default: 1)
 *   lists=1|0           Write <base>.selective.{required,optional,...} (def 1)
 *   soft=1|0            Warn instead of failing on output I/O error (def 0)
 *
 * Outputs (atomic same-dir temp + fsync/_commit + rename/MoveFileExW):
 *   <base>.selective.jsonl       One JSON line per file + summary record
 *   <base>.selective.required    Complement (files only, UTF-8 LF, no quotes)
 *   <base>.selective.optional    Union of separable files >= minconf
 *   <base>.selective.<cat>       Non-empty category lists (lang-fr, 4k, dlc,
 *                                bonus, soundtrack, artbook, tools)
 */
#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "../common/lang_detect.h"
#include "../fpm.h"

namespace {

static const double kDefaultMinConf = 0.60;

struct Rule {
  std::string cat;  /* canonical category, "required", "optional", or lang-<code> */
  std::string glob; /* normalized '/' + lowercase */
  bool negate;      /* true when prefixed with '-' */
  Rule() : negate(false) {}
};

struct FileResult {
  std::string rel_path; /* original UTF-8 relative path */
  uint64_t size;
  std::map<std::string, double> scores; /* accepted category -> score */
  std::vector<std::string> categories;  /* sorted accepted separable/rule tags */
  double top_score;
  bool is_optional;
  bool from_rule;
  bool from_heuristic;
  bool kept_lang;
  FileResult()
      : size(0), top_score(0.0), is_optional(false), from_rule(false),
        from_heuristic(false), kept_lang(false) {}
};

struct CatStat {
  uint64_t files;
  uint64_t bytes;
  CatStat() : files(0), bytes(0) {}
};

struct SelectiveState {
  std::string rules_path;
  std::vector<Rule> rules;
  std::set<std::string> emit_langs; /* empty = emit all detected */
  std::set<std::string> keep_langs; /* kept in required unless other tag applies */
  double minconf;
  std::string out_dir;
  std::string prefix;
  int stem_override; /* -1 inherit FPM_ARC_FLAG_STEM_NAME, 0 off, 1 on */
  bool dry_run;
  bool emit_jsonl;
  bool emit_lists;
  bool soft;

  /* Per-run state */
  std::string archive_path;
  bool archive_stem_flag;
  uint64_t expected_entries;
  uint64_t seen_entries;
  bool seen_pre_add;
  uint64_t dirs;
  uint64_t files;
  uint64_t total_bytes;
  uint64_t listfile_warn_count;
  std::vector<FileResult> items;

  SelectiveState()
      : minconf(kDefaultMinConf), stem_override(-1), dry_run(false),
        emit_jsonl(true), emit_lists(true), soft(false),
        archive_stem_flag(false), expected_entries(0), seen_entries(0),
        seen_pre_add(false), dirs(0), files(0), total_bytes(0),
        listfile_warn_count(0) {}

  void reset_run() {
    archive_path.clear();
    archive_stem_flag = false;
    expected_entries = 0;
    seen_entries = 0;
    seen_pre_add = false;
    dirs = 0;
    files = 0;
    total_bytes = 0;
    listfile_warn_count = 0;
    items.clear();
  }
};

/* Heap-allocated per-instance state (no static C++ destructors): safe when
 * FPM_ARCHIVE_END runs from host atexit() after dlopen __cxa_atexit. */
static std::map<void *, SelectiveState> *g_states = NULL;

static std::map<void *, SelectiveState> &states() {
  if (!g_states)
    g_states = new std::map<void *, SelectiveState>();
  return *g_states;
}

static void erase_state(void *inst) {
  if (!g_states)
    return;
  g_states->erase(inst);
  if (g_states->empty()) {
    delete g_states;
    g_states = NULL;
  }
}

static FILE *open_utf8(const char *path, const char *mode) {
#ifdef _WIN32
  if (!path || !mode)
    return NULL;
  int wp = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
  int wm = MultiByteToWideChar(CP_UTF8, 0, mode, -1, NULL, 0);
  if (wp > 0 && wm > 0) {
    std::vector<wchar_t> wpath(wp), wmode(wm);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, &wpath[0], wp);
    MultiByteToWideChar(CP_UTF8, 0, mode, -1, &wmode[0], wm);
    return _wfopen(&wpath[0], &wmode[0]);
  }
#endif
  return fopen(path, mode);
}

static void remove_utf8(const char *path) {
#ifdef _WIN32
  int wlen = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
  if (wlen > 0) {
    std::vector<wchar_t> wp(wlen);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, &wp[0], wlen);
    DeleteFileW(&wp[0]);
    return;
  }
  DeleteFileA(path);
#else
  unlink(path);
#endif
}

static bool atomic_replace_utf8(const char *tmp_path, const char *dst_path) {
#ifdef _WIN32
  int wt = MultiByteToWideChar(CP_UTF8, 0, tmp_path, -1, NULL, 0);
  int wd = MultiByteToWideChar(CP_UTF8, 0, dst_path, -1, NULL, 0);
  if (wt > 0 && wd > 0) {
    std::vector<wchar_t> wtmp(wt), wdst(wd);
    MultiByteToWideChar(CP_UTF8, 0, tmp_path, -1, &wtmp[0], wt);
    MultiByteToWideChar(CP_UTF8, 0, dst_path, -1, &wdst[0], wd);
    return MoveFileExW(&wtmp[0], &wdst[0],
                       MOVEFILE_REPLACE_EXISTING |
                           MOVEFILE_WRITE_THROUGH) != 0;
  }
  return MoveFileExA(tmp_path, dst_path,
                     MOVEFILE_REPLACE_EXISTING |
                         MOVEFILE_WRITE_THROUGH) != 0;
#else
  return rename(tmp_path, dst_path) == 0;
#endif
}

static bool write_all_atomic(const std::string &dst, const std::string &data) {
  char pid_buf[32];
#ifdef _WIN32
  snprintf(pid_buf, sizeof(pid_buf), ".tmp.%lu",
           (unsigned long)GetCurrentProcessId());
#else
  snprintf(pid_buf, sizeof(pid_buf), ".tmp.%lu", (unsigned long)getpid());
#endif
  std::string tmp = dst + pid_buf;
  FILE *fp = open_utf8(tmp.c_str(), "wb");
  if (!fp)
    return false;
  bool ok = (data.empty() ||
             fwrite(data.data(), 1, data.size(), fp) == data.size());
  if (ok && fflush(fp) != 0)
    ok = false;
  if (ok) {
#ifdef _WIN32
    if (_commit(_fileno(fp)) != 0)
      ok = false;
#else
    if (fsync(fileno(fp)) != 0)
      ok = false;
#endif
  }
  if (fclose(fp) != 0)
    ok = false;
  if (!ok || !atomic_replace_utf8(tmp.c_str(), dst.c_str())) {
    remove_utf8(tmp.c_str());
    return false;
  }
  return true;
}

static void trim_inplace(std::string &s) {
  while (!s.empty() && isspace((unsigned char)s[0]))
    s.erase(0, 1);
  while (!s.empty() && isspace((unsigned char)s[s.size() - 1]))
    s.erase(s.size() - 1, 1);
}

static std::string normalize_match_path(const char *rel_c) {
  std::string out;
  if (!rel_c)
    return out;
  for (const unsigned char *p = (const unsigned char *)rel_c; *p; p++) {
    char c = (*p == '\\') ? '/' : (char)tolower(*p);
    if (c == '/' && !out.empty() && out[out.size() - 1] == '/')
      continue;
    out.push_back(c);
  }
  if (out.size() >= 2 && out[0] == '.' && out[1] == '/')
    out.erase(0, 2);
  while (!out.empty() && out[0] == '/')
    out.erase(0, 1);
  return out;
}

static bool is_valid_category(const std::string &cat) {
  if (cat == "required" || cat == "optional" || cat == "4k" || cat == "dlc" ||
      cat == "bonus" || cat == "soundtrack" || cat == "artbook" ||
      cat == "tools")
    return true;
  if (cat.size() > 5 && memcmp(cat.data(), "lang-", 5) == 0) {
    for (size_t i = 5; i < cat.size(); i++) {
      unsigned char c = (unsigned char)cat[i];
      if (!isalnum(c) && c != '-')
        return false;
    }
    return true;
  }
  return false;
}

static std::string normalize_lang_filter_token(const std::string &raw) {
  std::string s = fpm_lang::lower_ascii(raw.c_str());
  trim_inplace(s);
  if (s.size() > 5 && memcmp(s.data(), "lang-", 5) == 0)
    s.erase(0, 5);
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '_')
      s[i] = '-';
  }
  if (s == "jp")
    s = "ja";
  else if (s == "cn")
    s = "zh";
  return s;
}

static void add_lang_set(const std::string &spec, std::set<std::string> &dst) {
  size_t pos = 0;
  while (pos < spec.size()) {
    size_t sep = spec.find_first_of(",+|:", pos);
    std::string tok = (sep == std::string::npos) ? spec.substr(pos)
                                                 : spec.substr(pos, sep - pos);
    pos = (sep == std::string::npos) ? spec.size() : sep + 1;
    std::string code = normalize_lang_filter_token(tok);
    if (!code.empty())
      dst.insert(code);
  }
}

static bool lang_matches_set(const std::string &lang_cat,
                             const std::set<std::string> &s) {
  if (lang_cat.size() <= 5 || memcmp(lang_cat.data(), "lang-", 5) != 0)
    return false;
  std::string code = lang_cat.substr(5);
  if (s.find(code) != s.end())
    return true;
  size_t dash = code.find('-');
  if (dash != std::string::npos) {
    if (s.find(code.substr(0, dash)) != s.end())
      return true;
  }
  return false;
}

/* Glob matcher on normalized lowercase '/' paths supporting **, *, and ? (O(P*S) DP). */
static bool glob_match_dp(const char *pat, size_t plen, size_t pi,
                          const char *str, size_t slen, size_t si,
                          std::vector<uint8_t> &memo, size_t stride) {
  uint8_t &slot = memo[pi * stride + si];
  if (slot != 0)
    return slot == 2;
  bool res = false;
  if (pi >= plen) {
    res = (si >= slen);
  } else if (pat[pi] == '*' && pi + 1 < plen && pat[pi + 1] == '*') {
    size_t npi = pi + 2;
    if (npi < plen && pat[npi] == '/')
      npi++;
    if (npi >= plen) {
      res = true;
    } else {
      for (size_t k = si; k <= slen; k++) {
        if (glob_match_dp(pat, plen, npi, str, slen, k, memo, stride)) {
          res = true;
          break;
        }
      }
    }
  } else if (pat[pi] == '*') {
    for (size_t k = si; k <= slen; k++) {
      if (glob_match_dp(pat, plen, pi + 1, str, slen, k, memo, stride)) {
        res = true;
        break;
      }
      if (k == slen || str[k] == '/')
        break;
    }
  } else if (pat[pi] == '?') {
    res = (si < slen && str[si] != '/' &&
           glob_match_dp(pat, plen, pi + 1, str, slen, si + 1, memo, stride));
  } else {
    res = (si < slen && pat[pi] == str[si] &&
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

static bool load_rules(const std::string &path, std::vector<Rule> &out,
                       std::string &err) {
  out.clear();
  FILE *fp = open_utf8(path.c_str(), "rb");
  if (!fp) {
    err = "cannot open rules file: " + path;
    return false;
  }
  char line_buf[4096];
  size_t lineno = 0;
  while (fgets(line_buf, (int)sizeof(line_buf), fp)) {
    lineno++;
    std::string line(line_buf);
    if (lineno == 1 && line.size() >= 3 && (unsigned char)line[0] == 0xEF &&
        (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF) {
      line.erase(0, 3);
    }
    trim_inplace(line);
    if (line.empty() || line[0] == '#')
      continue;
    size_t sp = 0;
    while (sp < line.size() && !isspace((unsigned char)line[sp]))
      sp++;
    if (sp == 0 || sp >= line.size()) {
      fclose(fp);
      char buf[64];
      snprintf(buf, sizeof(buf), "invalid rule on line %llu (expected '<category> <glob>')",
               (unsigned long long)lineno);
      err = buf;
      return false;
    }
    std::string cat = fpm_lang::lower_ascii(line.substr(0, sp).c_str());
    std::string glob_raw = line.substr(sp);
    trim_inplace(glob_raw);
    if (glob_raw.empty()) {
      fclose(fp);
      char buf[64];
      snprintf(buf, sizeof(buf), "missing glob on line %llu",
               (unsigned long long)lineno);
      err = buf;
      return false;
    }
    Rule r;
    if (cat[0] == '-') {
      r.negate = true;
      cat.erase(0, 1);
    }
    if (!is_valid_category(cat)) {
      fclose(fp);
      char buf[160];
      snprintf(buf, sizeof(buf),
               "unknown rule category '%s' on line %llu", cat.c_str(),
               (unsigned long long)lineno);
      err = buf;
      return false;
    }
    if (cat == "optional" && r.negate) {
      r.negate = false;
      cat = "required";
    }
    r.cat = cat;
    r.glob = normalize_match_path(glob_raw.c_str());
    out.push_back(r);
  }
  fclose(fp);
  return true;
}

static bool has_token(const std::vector<std::string> &tokens, const char *tok) {
  for (size_t i = 0; i < tokens.size(); i++) {
    if (tokens[i] == tok)
      return true;
  }
  return false;
}

static bool has_suffix(const std::string &s, const char *suf) {
  size_t slen = strlen(suf);
  return s.size() >= slen && memcmp(s.data() + (s.size() - slen), suf, slen) == 0;
}

static bool is_indexed_prefix(const std::string &t, const char *prefix) {
  size_t plen = strlen(prefix);
  if (t.size() <= plen || memcmp(t.data(), prefix, plen) != 0)
    return false;
  for (size_t i = plen; i < t.size(); i++) {
    if (!isdigit((unsigned char)t[i]))
      return false;
  }
  return true;
}

static void bump_score(std::map<std::string, double> &m, const std::string &cat,
                       double score) {
  std::map<std::string, double>::iterator it = m.find(cat);
  if (it == m.end() || score > it->second)
    m[cat] = score;
}

static void classify_file(const SelectiveState &st, const char *rel_c,
                          uint64_t size, FileResult &res) {
  res = FileResult();
  res.rel_path = rel_c ? rel_c : "";
  res.size = size;

  std::string rel_l = normalize_match_path(rel_c);
  std::vector<std::string> tokens;
  fpm_lang::tokenize_path(rel_l, tokens);

  std::set<std::string> suppressed;
  std::map<std::string, double> rule_scores;
  bool force_required = false;
  bool rule_lang_set = false;

  /* 1. User rules take strict precedence over built-in heuristics. */
  for (size_t i = 0; i < st.rules.size(); i++) {
    const Rule &r = st.rules[i];
    if (!glob_match(r.glob.c_str(), rel_l.c_str()))
      continue;
    if (r.negate) {
      suppressed.insert(r.cat);
      continue;
    }
    res.from_rule = true;
    if (r.cat == "required") {
      force_required = true;
      rule_scores.clear();
      break;
    }
    rule_scores[r.cat] = 1.0;
    if (r.cat.size() > 5 && memcmp(r.cat.data(), "lang-", 5) == 0)
      rule_lang_set = true;
  }

  /* 2. Built-in context-guarded heuristics. */
  std::map<std::string, double> heur_scores;
  if (!force_required) {
    /* Language packs (shared fpm/common/lang_detect.h) */
    if (!rule_lang_set) {
      fpm_lang::LangMatch lm;
      if (fpm_lang::detect_lang_detailed(rel_l, tokens, lm)) {
        std::string cat = "lang-" + lm.code;
        if (suppressed.find(cat) == suppressed.end() &&
            suppressed.find("lang-" + lm.base_code) == suppressed.end() &&
            suppressed.find("lang") == suppressed.end()) {
          bump_score(heur_scores, cat, lm.confidence);
        }
      }
    }

    /* High-resolution / 4K packs */
    if (suppressed.find("4k") == suppressed.end()) {
      bool opt_ctx = has_token(tokens, "optional") || has_token(tokens, "highres") ||
                     has_token(tokens, "hires") || has_token(tokens, "texturequality");
      if (rel_l.find("optional_hires") != std::string::npos ||
          rel_l.find("optional-hires") != std::string::npos ||
          rel_l.find("texturequality") != std::string::npos) {
        bump_score(heur_scores, "4k", 0.95);
      } else if (has_suffix(rel_l, ".4k.dds") || has_suffix(rel_l, ".4k.ktx2") ||
                 has_suffix(rel_l, ".4k.pak") || has_suffix(rel_l, ".uhd.dds") ||
                 has_suffix(rel_l, ".uhd.pak")) {
        bump_score(heur_scores, "4k", 0.90);
      } else if (has_token(tokens, "uhd") || has_token(tokens, "ultrahd") ||
                 has_token(tokens, "2160p") || has_token(tokens, "highres") ||
                 has_token(tokens, "hires")) {
        bump_score(heur_scores, "4k", 0.85);
      } else if (has_token(tokens, "4k") || has_token(tokens, "2160")) {
        bump_score(heur_scores, "4k", opt_ctx ? 0.90 : 0.72);
      }
    }

    /* DLC / expansions */
    if (suppressed.find("dlc") == suppressed.end()) {
      for (size_t i = 0; i < tokens.size(); i++) {
        const std::string &t = tokens[i];
        if (t == "dlc" || t == "seasonpass" || t == "expansion" ||
            t == "addon" || t == "addons" || is_indexed_prefix(t, "dlc") ||
            is_indexed_prefix(t, "expansion")) {
          bump_score(heur_scores, "dlc", 0.88);
        } else if (t == "season" && i + 1 < tokens.size() && tokens[i + 1] == "pass") {
          bump_score(heur_scores, "dlc", 0.88);
        } else if (t == "episode" || is_indexed_prefix(t, "episode")) {
          bump_score(heur_scores, "dlc", 0.68);
        } else if (is_indexed_prefix(t, "pack") && t.size() >= 5 &&
                   (t.size() > 5 || t[4] >= '2')) {
          bump_score(heur_scores, "dlc", 0.62);
        }
      }
    }

    /* Soundtrack / OST */
    if (suppressed.find("soundtrack") == suppressed.end()) {
      if (has_token(tokens, "soundtrack") || has_token(tokens, "soundtracks") ||
          has_token(tokens, "ost")) {
        bump_score(heur_scores, "soundtrack", 0.92);
      } else if ((has_token(tokens, "bonus") || has_token(tokens, "extras")) &&
                 (has_token(tokens, "music") || has_token(tokens, "score"))) {
        bump_score(heur_scores, "soundtrack", 0.78);
      }
    }

    /* Artbook */
    if (suppressed.find("artbook") == suppressed.end()) {
      if (has_token(tokens, "artbook") || has_token(tokens, "artbooks")) {
        bump_score(heur_scores, "artbook", 0.95);
      } else {
        for (size_t i = 0; i + 1 < tokens.size(); i++) {
          if (tokens[i] == "art" && tokens[i + 1] == "book") {
            bump_score(heur_scores, "artbook", 0.95);
            break;
          }
        }
      }
    }

    /* Bonus / extras */
    if (suppressed.find("bonus") == suppressed.end()) {
      if (has_token(tokens, "bonus") || has_token(tokens, "extras") ||
          has_token(tokens, "wallpaper") || has_token(tokens, "wallpapers") ||
          has_token(tokens, "makingof") || has_token(tokens, "goodies") ||
          has_token(tokens, "conceptart") || has_token(tokens, "behindthescenes")) {
        bump_score(heur_scores, "bonus", 0.85);
      } else {
        for (size_t i = 0; i + 1 < tokens.size(); i++) {
          if ((tokens[i] == "making" && tokens[i + 1] == "of") ||
              (tokens[i] == "concept" && tokens[i + 1] == "art") ||
              (tokens[i] == "digital" && tokens[i + 1] == "deluxe")) {
            bump_score(heur_scores, "bonus", 0.85);
            break;
          }
        }
      }
    }

    /* Dev/mod tools */
    if (suppressed.find("tools") == suppressed.end()) {
      if (has_token(tokens, "modtools") || has_token(tokens, "devkit") ||
          has_token(tokens, "leveleditor") || has_token(tokens, "sdk")) {
        bump_score(heur_scores, "tools", 0.78);
      } else {
        for (size_t i = 0; i + 1 < tokens.size(); i++) {
          if (tokens[i] == "mod" && tokens[i + 1] == "tools") {
            bump_score(heur_scores, "tools", 0.78);
            break;
          }
        }
      }
    }
  }

  /* 3. Merge accepted categories (rules always accepted; heuristics >= minconf). */
  for (std::map<std::string, double>::const_iterator it = rule_scores.begin();
       it != rule_scores.end(); ++it) {
    res.scores[it->first] = it->second;
    if (it->second > res.top_score)
      res.top_score = it->second;
  }
  for (std::map<std::string, double>::const_iterator it = heur_scores.begin();
       it != heur_scores.end(); ++it) {
    if (it->second < st.minconf)
      continue;
    if (res.scores.find(it->first) == res.scores.end()) {
      res.scores[it->first] = it->second;
      res.from_heuristic = true;
      if (it->second > res.top_score)
        res.top_score = it->second;
    }
  }

  bool any_optional = false;
  bool any_kept_lang = false;
  for (std::map<std::string, double>::const_iterator it = res.scores.begin();
       it != res.scores.end(); ++it) {
    res.categories.push_back(it->first);
    bool is_lang = (it->first.size() > 5 && memcmp(it->first.data(), "lang-", 5) == 0);
    bool is_rule_cat = (rule_scores.find(it->first) != rule_scores.end());
    if (is_lang && !is_rule_cat && !st.keep_langs.empty() &&
        lang_matches_set(it->first, st.keep_langs)) {
      any_kept_lang = true;
    } else {
      any_optional = true;
    }
  }
  res.kept_lang = any_kept_lang && !any_optional;
  res.is_optional = !force_required && any_optional;
}

static bool parse_bool(const std::string &v, bool &out) {
  if (v == "1" || v == "true" || v == "yes" || v == "on") {
    out = true;
    return true;
  }
  if (v == "0" || v == "false" || v == "no" || v == "off") {
    out = false;
    return true;
  }
  return false;
}

static bool parse_params(const char *params, SelectiveState &st,
                         std::string &err) {
  if (!params || !*params)
    return true;
  std::string s(params);
  /* Use ';' as option separator when present so `lang=fr,en;minconf=0.7`
   * works alongside `lang=fr+en,minconf=0.7`. */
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
      if (tok == "dry_run") {
        st.dry_run = true;
        continue;
      }
      if (tok == "stem") {
        st.stem_override = 1;
        continue;
      }
      err = "unexpected option token '" + tok +
            "' (for multiple languages use lang=fr+en or ';' between options)";
      return false;
    }
    std::string k = fpm_lang::lower_ascii(tok.substr(0, eq).c_str());
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    bool b = false;
    if (k == "rules") {
      st.rules_path = v;
    } else if (k == "lang" || k == "langs") {
      add_lang_set(v, st.emit_langs);
    } else if (k == "keep_lang" || k == "keep_langs") {
      add_lang_set(v, st.keep_langs);
    } else if (k == "minconf") {
      char *endp = NULL;
      double val = strtod(v.c_str(), &endp);
      if (!endp || endp == v.c_str() || *endp != '\0' || !isfinite(val) ||
          val < 0.0 || val > 1.0) {
        err = "invalid minconf value '" + v + "' (expected 0.0..1.0)";
        return false;
      }
      st.minconf = val;
    } else if (k == "out") {
      st.out_dir = v;
    } else if (k == "prefix") {
      st.prefix = v;
    } else if (k == "stem") {
      if (!parse_bool(v, b)) {
        err = "invalid stem value '" + v + "' (expected 0|1)";
        return false;
      }
      st.stem_override = b ? 1 : 0;
    } else if (k == "dry_run") {
      if (!parse_bool(v, st.dry_run)) {
        err = "invalid dry_run value '" + v + "' (expected 0|1)";
        return false;
      }
    } else if (k == "jsonl") {
      if (!parse_bool(v, st.emit_jsonl)) {
        err = "invalid jsonl value '" + v + "' (expected 0|1)";
        return false;
      }
    } else if (k == "lists") {
      if (!parse_bool(v, st.emit_lists)) {
        err = "invalid lists value '" + v + "' (expected 0|1)";
        return false;
      }
    } else if (k == "soft") {
      if (!parse_bool(v, st.soft)) {
        err = "invalid soft value '" + v + "' (expected 0|1)";
        return false;
      }
    } else {
      err = "unknown option '" + k + "'";
      return false;
    }
  }
  if (!st.rules_path.empty() && !load_rules(st.rules_path, st.rules, err))
    return false;
  return true;
}

static std::string strip_arc_ext(const std::string &path) {
  std::string l = fpm_lang::lower_ascii(path.c_str());
  const char *exts[] = {".arc", ".sfx", ".run", ".exe", ".bin"};
  for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
    if (has_suffix(l, exts[i]))
      return path.substr(0, path.size() - strlen(exts[i]));
  }
  return path;
}

static std::string compute_output_base(const SelectiveState &st) {
  bool use_stem = (st.stem_override >= 0) ? (st.stem_override != 0)
                                          : st.archive_stem_flag;
  std::string base = st.prefix.empty() ? st.archive_path : st.prefix;
  if (base.empty())
    base = "selective";
  if (st.prefix.empty() && use_stem)
    base = strip_arc_ext(base);

  if (!st.out_dir.empty()) {
    size_t sl = base.find_last_of("/\\");
    std::string fname = (sl == std::string::npos) ? base : base.substr(sl + 1);
    std::string dir = st.out_dir;
    while (dir.size() > 1 && (dir[dir.size() - 1] == '/' || dir[dir.size() - 1] == '\\'))
      dir.resize(dir.size() - 1);
    return dir + "/" + fname;
  }
  return base;
}

static void append_json_str(std::string &out, const char *s) {
  out.push_back('"');
  if (s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
      if (*p == '"')
        out += "\\\"";
      else if (*p == '\\')
        out += "\\\\";
      else if (*p == '\n')
        out += "\\n";
      else if (*p == '\r')
        out += "\\r";
      else if (*p == '\t')
        out += "\\t";
      else if (*p < 0x20) {
        char buf[8];
        snprintf(buf, sizeof(buf), "\\u%04x", (unsigned)*p);
        out += buf;
      } else {
        out.push_back((char)*p);
      }
    }
  }
  out.push_back('"');
}

static bool has_listfile_hazard(const std::string &p) {
  if (p.empty())
    return false;
  return p[0] == '#' || isspace((unsigned char)p[0]) ||
         isspace((unsigned char)p[p.size() - 1]);
}

static int emit_outputs(const SelectiveState &st, FPM_CALLBACK cb, void *inst) {
  std::map<std::string, CatStat> stats;
  std::map<std::string, std::string> lists;
  std::string required_list;
  std::string optional_list;
  CatStat req_stat, opt_stat;

  for (size_t i = 0; i < st.items.size(); i++) {
    const FileResult &r = st.items[i];
    if (r.is_optional) {
      opt_stat.files++;
      opt_stat.bytes += r.size;
      optional_list += r.rel_path;
      optional_list.push_back('\n');
    } else {
      req_stat.files++;
      req_stat.bytes += r.size;
      required_list += r.rel_path;
      required_list.push_back('\n');
    }
    for (size_t c = 0; c < r.categories.size(); c++) {
      const std::string &cat = r.categories[c];
      stats[cat].files++;
      stats[cat].bytes += r.size;
      if (cat.size() > 5 && memcmp(cat.data(), "lang-", 5) == 0 &&
          !st.emit_langs.empty() && !lang_matches_set(cat, st.emit_langs)) {
        continue;
      }
      if (r.kept_lang)
        continue;
      lists[cat] += r.rel_path;
      lists[cat].push_back('\n');
    }
  }

  /* Summary log */
  char hdr[256];
  snprintf(hdr, sizeof(hdr),
           "selective: %llu files (%.2f MiB), required=%llu (%.2f MiB), optional=%llu (%.2f MiB)",
           (unsigned long long)st.files,
           (double)st.total_bytes / (1024.0 * 1024.0),
           (unsigned long long)req_stat.files,
           (double)req_stat.bytes / (1024.0 * 1024.0),
           (unsigned long long)opt_stat.files,
           (double)opt_stat.bytes / (1024.0 * 1024.0));
  cb(inst, FPM_CB_LOG, hdr, FPM_LOG_INFO);
  for (std::map<std::string, CatStat>::const_iterator it = stats.begin();
       it != stats.end(); ++it) {
    char line[256];
    snprintf(line, sizeof(line), "  %-14s %6llu files  %10.2f MiB",
             it->first.c_str(), (unsigned long long)it->second.files,
             (double)it->second.bytes / (1024.0 * 1024.0));
    cb(inst, FPM_CB_LOG, line, FPM_LOG_INFO);
  }
  if (st.listfile_warn_count > 0) {
    char wbuf[192];
    snprintf(wbuf, sizeof(wbuf),
             "%llu path(s) start with '#' or have leading/trailing spaces; "
             "arc @listfile may skip or trim them",
             (unsigned long long)st.listfile_warn_count);
    cb(inst, FPM_CB_LOG, wbuf, FPM_LOG_WARN);
  }

  std::string base = compute_output_base(st);
  bool io_failed = false;

  if (st.emit_lists) {
    std::string req_path = base + ".selective.required";
    if (!write_all_atomic(req_path, required_list)) {
      std::string err = "cannot write list: " + req_path;
      cb(inst, FPM_CB_LOG, (void *)err.c_str(), st.soft ? FPM_LOG_WARN : FPM_LOG_ERROR);
      io_failed = true;
    }
    std::string opt_path = base + ".selective.optional";
    if (!write_all_atomic(opt_path, optional_list)) {
      std::string err = "cannot write list: " + opt_path;
      cb(inst, FPM_CB_LOG, (void *)err.c_str(), st.soft ? FPM_LOG_WARN : FPM_LOG_ERROR);
      io_failed = true;
    }
    for (std::map<std::string, std::string>::const_iterator it = lists.begin();
         it != lists.end(); ++it) {
      if (it->second.empty() || it->first == "optional" ||
          it->first == "required")
        continue;
      std::string lp = base + ".selective." + it->first;
      if (!write_all_atomic(lp, it->second)) {
        std::string err = "cannot write list: " + lp;
        cb(inst, FPM_CB_LOG, (void *)err.c_str(), st.soft ? FPM_LOG_WARN : FPM_LOG_ERROR);
        io_failed = true;
      }
    }
  }

  if (st.emit_jsonl) {
    std::string jdata;
    jdata.reserve(st.items.size() * 128 + 512);
    for (size_t i = 0; i < st.items.size(); i++) {
      const FileResult &r = st.items[i];
      jdata += "{\"path\":";
      append_json_str(jdata, r.rel_path.c_str());
      char nbuf[64];
      snprintf(nbuf, sizeof(nbuf), ",\"size\":%llu,\"categories\":[",
               (unsigned long long)r.size);
      jdata += nbuf;
      for (size_t c = 0; c < r.categories.size(); c++) {
        if (c > 0)
          jdata.push_back(',');
        append_json_str(jdata, r.categories[c].c_str());
      }
      jdata += "],\"scores\":{";
      bool first = true;
      for (std::map<std::string, double>::const_iterator it = r.scores.begin();
           it != r.scores.end(); ++it) {
        if (!first)
          jdata.push_back(',');
        first = false;
        append_json_str(jdata, it->first.c_str());
        snprintf(nbuf, sizeof(nbuf), ":%.2f", it->second);
        jdata += nbuf;
      }
      const char *src = (r.from_rule && r.from_heuristic)
                            ? "both"
                            : (r.from_rule ? "rule"
                                           : (r.from_heuristic ? "heuristic"
                                                               : "default"));
      snprintf(nbuf, sizeof(nbuf), "},\"score\":%.2f,\"role\":\"%s\",\"source\":\"%s\"}\n",
               r.top_score, r.is_optional ? "optional" : "required", src);
      jdata += nbuf;
    }
    char sbuf[320];
    snprintf(sbuf, sizeof(sbuf),
             "{\"record\":\"summary\",\"files\":%llu,\"dirs\":%llu,"
             "\"total_bytes\":%llu,\"required_files\":%llu,"
             "\"required_bytes\":%llu,\"optional_files\":%llu,"
             "\"optional_bytes\":%llu,\"minconf\":%.2f,\"categories\":{",
             (unsigned long long)st.files, (unsigned long long)st.dirs,
             (unsigned long long)st.total_bytes,
             (unsigned long long)req_stat.files,
             (unsigned long long)req_stat.bytes,
             (unsigned long long)opt_stat.files,
             (unsigned long long)opt_stat.bytes, st.minconf);
    jdata += sbuf;
    bool first = true;
    for (std::map<std::string, CatStat>::const_iterator it = stats.begin();
         it != stats.end(); ++it) {
      if (!first)
        jdata.push_back(',');
      first = false;
      append_json_str(jdata, it->first.c_str());
      snprintf(sbuf, sizeof(sbuf), ":{\"files\":%llu,\"bytes\":%llu}",
               (unsigned long long)it->second.files,
               (unsigned long long)it->second.bytes);
      jdata += sbuf;
    }
    jdata += "}}\n";
    std::string jp = base + ".selective.jsonl";
    if (!write_all_atomic(jp, jdata)) {
      std::string err = "cannot write JSONL: " + jp;
      cb(inst, FPM_CB_LOG, (void *)err.c_str(), st.soft ? FPM_LOG_WARN : FPM_LOG_ERROR);
      io_failed = true;
    }
  }

  if (io_failed)
    return st.soft ? FPM_ERROR_SOFT : FPM_ERROR_IO;
  return FPM_OK;
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    SelectiveState &st = states()[instance];
    st = SelectiveState();
    callback(instance, FPM_CB_SET_ID, (void *)"selective", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Selective game-tree classifier & @listfile exporter (rules + heuristics)",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=selective[:opt1,opt2,...]\n  rules=<path>        Custom classification rules file\n  keep_lang=<list>    Languages kept in required set (alias: keep_langs)\n  lang=<list>         Target language list (alias: langs)\n  minconf=<n>         Minimum heuristic confidence threshold\n  out=<path>, prefix=<str>, lists=0|1, jsonl=0|1\n  dry_run=0|1, stem=0|1, soft=0|1", 0);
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
    return FPM_OK;
  }

  case FPM_DONE:
    erase_state(instance);
    return FPM_OK;

  case FPM_ARCHIVE_BEGIN: {
    SelectiveState &st = states()[instance];
    st.reset_run();
    const FpmArchiveInfo *info = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &info, 0);
    if (sz >= (int)sizeof(FpmArchiveInfo) && info) {
      st.expected_entries = info->entry_count;
      if (info->archive_path)
        st.archive_path = info->archive_path;
      st.archive_stem_flag = (info->flags & FPM_ARC_FLAG_STEM_NAME) != 0;
    }
    return FPM_OK;
  }

  case FPM_ENTRY: {
    SelectiveState &st = states()[instance];
    const FpmEntryInfo *e = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz < (int)sizeof(FpmEntryInfo) || !e)
      return FPM_ERROR_INVALID_PARAM;

    if (e->stage != FPM_STAGE_PRE_ADD && e->stage != FPM_STAGE_ADD &&
        e->stage != FPM_STAGE_LIST)
      return FPM_OK;
    if (e->stage == FPM_STAGE_PRE_ADD)
      st.seen_pre_add = true;
    else if (e->stage == FPM_STAGE_ADD && st.seen_pre_add)
      return FPM_ACTION_ALLOW;

    st.seen_entries++;
    if (e->flags & FPM_ENTRY_IS_DIR) {
      st.dirs++;
    } else {
      st.files++;
      st.total_bytes += e->size;
      FileResult res;
      classify_file(st, e->rel_path, e->size, res);
      if (has_listfile_hazard(res.rel_path))
        st.listfile_warn_count++;
      st.items.push_back(res);
    }

    if (e->stage == FPM_STAGE_PRE_ADD && st.dry_run &&
        st.expected_entries > 0 && st.seen_entries >= st.expected_entries) {
      return FPM_ACTION_STOP;
    }
    return FPM_ACTION_ALLOW;
  }

  case FPM_ARCHIVE_END: {
    SelectiveState &st = states()[instance];
    int rc = FPM_OK;
    if (st.seen_entries > 0)
      rc = emit_outputs(st, callback, instance);
    st.reset_run();
    return rc;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}

