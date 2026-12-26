/*
 * fpm-pathcheck - FreeArc Plugin Module (FPM) for cross-platform path validation
 *
 * Detects paths that may be unextractable or collide across Windows/POSIX:
 *   - Invalid UTF-8 byte sequences (RFC 3629 strict)
 *   - Windows forbidden chars (< > : " | ? * and control chars 0x01..0x1F)
 *   - Windows reserved DOS device names (CON, PRN, AUX, NUL, COM1..9, LPT1..9,
 *     CONIN$, CONOUT$)
 *   - Trailing dot or space in any path segment (Windows strips them silently)
 *   - Case-insensitive path collisions (e.g. "Foo.txt" vs "foo.txt")
 *   - Segment length > max_seg (default 255) and path length > max_path
 *   - Absolute paths or ".." traversal segments
 *   - Unsafe symlink targets (absolute or escaping archive root)
 *
 * Runs both pre-write on `arc` (FPM_CAP_PRE_ADD / FPM_STAGE_PRE_ADD — can skip
 * or abort BEFORE writing a single byte) and in audit mode on `unarc` (l/t/x).
 *
 * Options (passed via --fpm=pathcheck:<opt1>,<opt2>...):
 *   target=win|posix|both   Ruleset to enforce (default: win)
 *   max_path=N              Max total path length (default: 260 win/both, 4096 posix)
 *   max_seg=N               Max path segment length (default: 255)
 *   action=warn|skip|abort  What to do on issues (default: warn)
 *   strict=1|0              Alias for action=abort
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <strings.h>
#endif
#include <map>
#include <string>
#include <vector>

#include "../fpm.h"

namespace {

enum TargetOS { TGT_WIN = 1, TGT_POSIX = 2, TGT_BOTH = 3 };
enum OnIssue { ACT_WARN = 0, ACT_SKIP = 1, ACT_ABORT = 2 };

struct PathCheckState {
  TargetOS target;
  size_t max_path;
  bool max_path_explicit;
  size_t max_seg;
  OnIssue action;
  std::map<std::string, std::string> seen_lower;
  uint64_t checked;
  uint64_t issues;
  uint64_t skipped;
  bool aborted;

  PathCheckState()
      : target(TGT_WIN), max_path(260), max_path_explicit(false), max_seg(255),
        action(ACT_WARN), checked(0), issues(0), skipped(0), aborted(false) {}

  void reset_run() {
    seen_lower.clear();
    checked = 0;
    issues = 0;
    skipped = 0;
    aborted = false;
  }
};

/* Per-instance heap-allocated state (no static C++ destructor): safe when the
 * host invokes FPM_ARCHIVE_END from atexit() after dlopen'd __cxa_atexit
 * handlers have run, and isolates repeated --fpm=pathcheck:... flags. */
static std::map<void *, PathCheckState> *g_states = NULL;

static std::map<void *, PathCheckState> &states() {
  if (!g_states)
    g_states = new std::map<void *, PathCheckState>();
  return *g_states;
}

static void erase_state(void *instance) {
  if (!g_states)
    return;
  g_states->erase(instance);
  if (g_states->empty()) {
    delete g_states;
    g_states = NULL;
  }
}

static void trim_inplace(std::string &s) {
  while (!s.empty() && isspace((unsigned char)s[0]))
    s.erase(0, 1);
  while (!s.empty() && isspace((unsigned char)s[s.size() - 1]))
    s.erase(s.size() - 1, 1);
}

static bool parse_bool(const std::string &v, bool fallback) {
  if (v == "1" || v == "true" || v == "yes" || v == "on")
    return true;
  if (v == "0" || v == "false" || v == "no" || v == "off")
    return false;
  return fallback;
}

static bool parse_params(const char *params, PathCheckState &st) {
  if (!params || !*params)
    return true;
  std::string s(params);
  size_t pos = 0;
  while (pos < s.size()) {
    size_t sep = s.find_first_of(",;", pos);
    std::string tok = (sep == std::string::npos) ? s.substr(pos)
                                                 : s.substr(pos, sep - pos);
    pos = (sep == std::string::npos) ? s.size() : sep + 1;
    trim_inplace(tok);
    if (tok.empty())
      continue;
    size_t eq = tok.find('=');
    if (eq == std::string::npos) {
      if (tok == "strict")
        st.action = ACT_ABORT;
      else if (tok == "skip")
        st.action = ACT_SKIP;
      else if (tok == "win" || tok == "windows")
        st.target = TGT_WIN;
      else if (tok == "posix" || tok == "linux")
        st.target = TGT_POSIX;
      else if (tok == "both")
        st.target = TGT_BOTH;
      continue;
    }
    std::string k = tok.substr(0, eq);
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    if (k == "target" || k == "os") {
      if (v == "win" || v == "windows")
        st.target = TGT_WIN;
      else if (v == "posix" || v == "linux")
        st.target = TGT_POSIX;
      else if (v == "both" || v == "all")
        st.target = TGT_BOTH;
      else
        return false;
    } else if (k == "max_path") {
      unsigned long n = strtoul(v.c_str(), NULL, 10);
      if (n == 0)
        return false;
      st.max_path = (size_t)n;
      st.max_path_explicit = true;
    } else if (k == "max_seg") {
      unsigned long n = strtoul(v.c_str(), NULL, 10);
      if (n == 0)
        return false;
      st.max_seg = (size_t)n;
    } else if (k == "action" || k == "on_error") {
      if (v == "warn")
        st.action = ACT_WARN;
      else if (v == "skip")
        st.action = ACT_SKIP;
      else if (v == "abort" || v == "error" || v == "fail")
        st.action = ACT_ABORT;
      else
        return false;
    } else if (k == "strict") {
      if (parse_bool(v, false))
        st.action = ACT_ABORT;
    }
  }
  if (!st.max_path_explicit)
    st.max_path = (st.target == TGT_POSIX) ? 4096 : 260;
  return true;
}

static bool is_valid_utf8(const unsigned char *s, size_t len) {
  size_t i = 0;
  while (i < len) {
    unsigned char c = s[i];
    if (c < 0x80) {
      i++;
    } else if ((c & 0xE0) == 0xC0) {
      if (i + 1 >= len || (s[i + 1] & 0xC0) != 0x80)
        return false;
      unsigned int cp = ((unsigned int)(c & 0x1F) << 6) | (s[i + 1] & 0x3F);
      if (cp < 0x80)
        return false;
      i += 2;
    } else if ((c & 0xF0) == 0xE0) {
      if (i + 2 >= len || (s[i + 1] & 0xC0) != 0x80 ||
          (s[i + 2] & 0xC0) != 0x80)
        return false;
      unsigned int cp = ((unsigned int)(c & 0x0F) << 12) |
                        ((unsigned int)(s[i + 1] & 0x3F) << 6) |
                        (s[i + 2] & 0x3F);
      if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))
        return false;
      i += 3;
    } else if ((c & 0xF8) == 0xF0) {
      if (i + 3 >= len || (s[i + 1] & 0xC0) != 0x80 ||
          (s[i + 2] & 0xC0) != 0x80 || (s[i + 3] & 0xC0) != 0x80)
        return false;
      unsigned int cp = ((unsigned int)(c & 0x07) << 18) |
                        ((unsigned int)(s[i + 1] & 0x3F) << 12) |
                        ((unsigned int)(s[i + 2] & 0x3F) << 6) |
                        (s[i + 3] & 0x3F);
      if (cp < 0x10000 || cp > 0x10FFFF)
        return false;
      i += 4;
    } else {
      return false;
    }
  }
  return true;
}

static bool is_win_reserved_name(const char *seg, size_t len) {
  size_t stem = 0;
  while (stem < len && seg[stem] != '.')
    stem++;
  while (stem > 0 && seg[stem - 1] == ' ')
    stem--;
  if (stem == 3) {
    if (strncasecmp(seg, "CON", 3) == 0 || strncasecmp(seg, "PRN", 3) == 0 ||
        strncasecmp(seg, "AUX", 3) == 0 || strncasecmp(seg, "NUL", 3) == 0)
      return true;
  } else if (stem == 4) {
    if ((strncasecmp(seg, "COM", 3) == 0 || strncasecmp(seg, "LPT", 3) == 0) &&
        seg[3] >= '1' && seg[3] <= '9')
      return true;
  } else if (stem == 6 && strncasecmp(seg, "CONIN$", 6) == 0) {
    return true;
  } else if (stem == 7 && strncasecmp(seg, "CONOUT$", 7) == 0) {
    return true;
  }
  return false;
}

static std::string to_lower_ascii(const std::string &s) {
  std::string out = s;
  for (size_t i = 0; i < out.size(); i++) {
    unsigned char c = (unsigned char)out[i];
    if (c >= 'A' && c <= 'Z')
      out[i] = (char)(c + 32);
    else if (c == '\\')
      out[i] = '/';
  }
  return out;
}

static bool symlink_escapes_root(const char *rel, const char *target) {
  if (!target || !*target)
    return false;
  if (target[0] == '/' || target[0] == '\\')
    return true;
  if (isalpha((unsigned char)target[0]) && target[1] == ':')
    return true;

  int depth = 0;
  const char *p = rel ? rel : "";
  while (*p) {
    while (*p == '/' || *p == '\\')
      p++;
    if (!*p)
      break;
    const char *seg = p;
    while (*p && *p != '/' && *p != '\\')
      p++;
    if ((p - seg) == 1 && seg[0] == '.')
      continue;
    depth++;
  }
  depth = (depth > 0) ? (depth - 1) : 0; /* parent dir depth */

  const char *t = target;
  while (*t) {
    while (*t == '/' || *t == '\\')
      t++;
    if (!*t)
      break;
    const char *seg = t;
    while (*t && *t != '/' && *t != '\\')
      t++;
    size_t slen = (size_t)(t - seg);
    if (slen == 1 && seg[0] == '.')
      continue;
    if (slen == 2 && seg[0] == '.' && seg[1] == '.') {
      depth--;
      if (depth < 0)
        return true;
    } else {
      depth++;
    }
  }
  return false;
}

static void check_entry(const FpmEntryInfo *e, PathCheckState &st,
                        std::vector<std::string> &problems) {
  problems.clear();
  const char *rel = e->rel_path ? e->rel_path : "";
  size_t rlen = strlen(rel);
  bool check_win = (st.target == TGT_WIN || st.target == TGT_BOTH);

  if (rlen == 0)
    return;
  if (!is_valid_utf8((const unsigned char *)rel, rlen))
    problems.push_back("invalid UTF-8 sequence");

  if (rel[0] == '/' || rel[0] == '\\' ||
      (rlen >= 2 && isalpha((unsigned char)rel[0]) && rel[1] == ':')) {
    problems.push_back("absolute path");
  }
  if (rlen > st.max_path) {
    char buf[96];
    snprintf(buf, sizeof(buf), "path length %zu exceeds %zu", rlen,
             st.max_path);
    problems.push_back(buf);
  }

  const char *cur = rel;
  while (*cur) {
    while (*cur == '/' || *cur == '\\')
      cur++;
    if (!*cur)
      break;
    const char *seg = cur;
    while (*cur && *cur != '/' && *cur != '\\')
      cur++;
    size_t slen = (size_t)(cur - seg);
    if (slen == 2 && seg[0] == '.' && seg[1] == '.')
      problems.push_back("parent traversal '..'");
    if (slen > st.max_seg) {
      char buf[96];
      snprintf(buf, sizeof(buf), "segment length %zu exceeds %zu", slen,
               st.max_seg);
      problems.push_back(buf);
    }
    if (check_win) {
      if (is_win_reserved_name(seg, slen))
        problems.push_back("Windows reserved device name");
      if (slen > 0 && (seg[slen - 1] == '.' || seg[slen - 1] == ' ') &&
          !(slen == 1 && seg[0] == '.'))
        problems.push_back("trailing dot or space (unsafe on Windows)");
      for (size_t i = 0; i < slen; i++) {
        unsigned char ch = (unsigned char)seg[i];
        if (ch < 0x20 || ch == '<' || ch == '>' || ch == ':' || ch == '"' ||
            ch == '|' || ch == '?' || ch == '*') {
          char buf[80];
          if (ch < 0x20)
            snprintf(buf, sizeof(buf), "control character 0x%02x", ch);
          else
            snprintf(buf, sizeof(buf), "Windows forbidden char '%c'", ch);
          problems.push_back(buf);
          break;
        }
      }
    }
  }

  if ((e->flags & FPM_ENTRY_IS_SYMLINK) && e->symlink_target &&
      e->symlink_target[0]) {
    if (symlink_escapes_root(rel, e->symlink_target))
      problems.push_back("symlink target escapes archive root");
  }

  if (check_win) {
    std::string lower = to_lower_ascii(std::string(rel, rlen));
    std::map<std::string, std::string>::iterator it = st.seen_lower.find(lower);
    if (it != st.seen_lower.end() && it->second != rel) {
      problems.push_back("case collision with '" + it->second + "'");
    } else if (it == st.seen_lower.end()) {
      st.seen_lower[lower] = std::string(rel, rlen);
    }
  }
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    PathCheckState &g_st = states()[instance];
    g_st = PathCheckState();
    callback(instance, FPM_CB_SET_ID, (void *)"pathcheck", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Validate paths for Windows/POSIX portability and collisions",
             0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK | FPM_CAP_PRE_ADD);
    char params[1024];
    params[0] = '\0';
    int n = callback(instance, FPM_CB_GET_PARAMSTR, params,
                     (int64_t)sizeof(params));
    if (n > 0 && !parse_params(params, g_st)) {
      callback(instance, FPM_CB_LOG,
               (void *)"invalid option (expected target=win|posix|both, action=warn|skip|abort, max_path=N)",
               FPM_LOG_ERROR);
      erase_state(instance);
      return FPM_ERROR_INVALID_PARAM;
    }
    return FPM_OK;
  }

  case FPM_DONE:
    erase_state(instance);
    return FPM_OK;

  case FPM_ARCHIVE_BEGIN: {
    PathCheckState &g_st = states()[instance];
    g_st.reset_run();
    return FPM_OK;
  }

  case FPM_ENTRY: {
    PathCheckState &g_st = states()[instance];
    const FpmEntryInfo *e = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz < (int)sizeof(FpmEntryInfo) || !e)
      return FPM_ERROR_INVALID_PARAM;
    /* On arc create, avoid double-checking during post-write FPM_STAGE_ADD. */
    if (e->stage == FPM_STAGE_ADD)
      return FPM_OK;

    g_st.checked++;
    std::vector<std::string> problems;
    check_entry(e, g_st, problems);
    if (problems.empty())
      return FPM_ACTION_ALLOW;

    g_st.issues++;
    std::string msg = std::string(e->rel_path ? e->rel_path : "") + ": ";
    for (size_t i = 0; i < problems.size(); i++) {
      if (i > 0)
        msg += "; ";
      msg += problems[i];
    }
    int lvl = (g_st.action == ACT_ABORT) ? FPM_LOG_ERROR : FPM_LOG_WARN;
    callback(instance, FPM_CB_LOG, (void *)msg.c_str(), lvl);

    if (e->stage == FPM_STAGE_PRE_ADD) {
      if (g_st.action == ACT_ABORT) {
        g_st.aborted = true;
        return FPM_ACTION_ABORT;
      }
      if (g_st.action == ACT_SKIP) {
        g_st.skipped++;
        return FPM_ACTION_SKIP;
      }
    }
    return FPM_ACTION_ALLOW;
  }

  case FPM_ARCHIVE_END: {
    PathCheckState &g_st = states()[instance];
    char msg[192];
    snprintf(msg, sizeof(msg),
             "checked %llu entries: %llu issue(s), %llu skipped%s",
             (unsigned long long)g_st.checked, (unsigned long long)g_st.issues,
             (unsigned long long)g_st.skipped,
             g_st.aborted ? " [ABORTED]" : "");
    callback(instance, FPM_CB_LOG, msg,
             g_st.aborted ? FPM_LOG_ERROR
                          : (g_st.issues > 0 ? FPM_LOG_WARN : FPM_LOG_INFO));
    g_st.reset_run();
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}
