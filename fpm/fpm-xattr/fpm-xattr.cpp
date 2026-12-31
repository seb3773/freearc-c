/*
 * fpm-xattr - FreeArc Plugin Module (FPM) for extended attributes sidecar
 *
 * Saves and restores metadata not stored natively in .arc archives into a
 * human-readable JSONL sidecar (<archive>.xattr, or <stem>.xattr with stem=1
 * or --checksum-stem):
 *   - Linux/POSIX: extended attributes via llistxattr / lgetxattr / lsetxattr
 *     (never follows symlinks; defaults to "user.*" namespace for safety).
 *   - Windows x64: portable Win32 file attributes (READONLY, HIDDEN, SYSTEM,
 *     ARCHIVE, NOT_CONTENT_INDEXED) via GetFileAttributesW / SetFileAttributesW.
 *
 * Options (passed via --fpm=xattr:<opt1>,<opt2>...):
 *   out=<path>      Explicit sidecar file path
 *   stem=1|0        Force/disable stripping trailing .arc for default sidecar name
 *   ns=user|all     POSIX namespace filter (default: user)
 *   security=1|0    Allow security.* / trusted.* / system.* on POSIX (default: 0)
 *   optional=1|0    If 1, missing sidecar on extract logs info instead of warning
 */
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#else
#include <sys/types.h>
#include <sys/xattr.h>
#endif

#include "../common/fpm_util.h"
#include "../fpm.h"

namespace {

#ifdef _WIN32
static const DWORD kWinPortableAttrsMask =
    FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM |
    FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED;
#endif

struct SavedEntryMeta {
  bool is_dir;
  bool is_symlink;
  std::map<std::string, std::vector<unsigned char> > xattrs;
  uint32_t win_attrs;
  bool has_win_attrs;

  SavedEntryMeta()
      : is_dir(false), is_symlink(false), win_attrs(0), has_win_attrs(false) {}
};

struct PendingDirRestore {
  std::string rel_path;
  std::string disk_path;
};

struct XattrState {
  std::string out_path;
  int stem_override; /* -1 = follow host --checksum-stem, 0 = off, 1 = on */
  bool ns_all;
  bool optional_sidecar;
  int32_t cmd;
  bool write_mode;
  bool restore_mode;
  bool sidecar_loaded;
  bool header_written;
  bool failed;
  fpm_util::AtomicFile *af;
  uint64_t saved_entries;
  uint64_t restored_entries;
  uint64_t skipped_entries;
  std::map<std::string, SavedEntryMeta> table;
  std::vector<PendingDirRestore> pending_dirs;

  XattrState()
      : stem_override(-1), ns_all(false), optional_sidecar(false), cmd(0),
        write_mode(false), restore_mode(false), sidecar_loaded(false),
        header_written(false), failed(false), af(NULL), saved_entries(0),
        restored_entries(0), skipped_entries(0) {}

  void close(bool commit_ok = false) {
    if (af) {
      if (commit_ok) {
        if (!af->commit())
          failed = true;
      } else {
        af->abort();
      }
      delete af;
      af = NULL;
    }
  }
};

/* Per-instance heap-allocated state (no static C++ destructor): safe when the
 * host invokes FPM_ARCHIVE_END from atexit() after dlopen'd __cxa_atexit
 * handlers have run, and isolates repeated --fpm=xattr:... flags. */
static std::map<void *, XattrState> *g_states = NULL;

static std::map<void *, XattrState> &states() {
  if (!g_states)
    g_states = new std::map<void *, XattrState>();
  return *g_states;
}

static void erase_state(void *instance) {
  if (!g_states)
    return;
  std::map<void *, XattrState>::iterator it = g_states->find(instance);
  if (it != g_states->end()) {
    it->second.close();
    g_states->erase(it);
  }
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

static bool parse_params(const char *params, XattrState &st) {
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
      if (tok == "stem")
        st.stem_override = 1;
      else if (tok == "optional")
        st.optional_sidecar = true;
      else
        return false;
      continue;
    }
    std::string k = tok.substr(0, eq);
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    if (k == "out" || k == "file")
      st.out_path = v;
    else if (k == "stem") {
      bool b = false;
      if (!fpm_util::parse_strict_bool(v, b))
        return false;
      st.stem_override = b ? 1 : 0;
    } else if (k == "ns") {
      if (v == "all" || v == "*")
        st.ns_all = true;
      else if (v == "user")
        st.ns_all = false;
      else
        return false;
    } else if (k == "security") {
      if (!fpm_util::parse_strict_bool(v, st.ns_all))
        return false;
    } else if (k == "optional") {
      if (!fpm_util::parse_strict_bool(v, st.optional_sidecar))
        return false;
    } else {
      return false;
    }
  }
  return true;
}

static bool is_safe_relpath(const char *p) {
  if (!p || !*p)
    return false;
  const char *cur = p;
  while (*cur) {
    while (*cur == '/' || *cur == '\\')
      cur++;
    if (!*cur)
      break;
    const char *seg = cur;
    while (*cur && *cur != '/' && *cur != '\\')
      cur++;
    size_t len = (size_t)(cur - seg);
    if (len == 2 && seg[0] == '.' && seg[1] == '.')
      return false;
  }
  return true;
}

#ifndef _WIN32
static bool xattr_name_allowed(const std::string &name, bool ns_all) {
  if (ns_all)
    return !name.empty();
  return name.compare(0, 5, "user.") == 0;
}
#endif

static std::string resolve_sidecar_path(FPM_CALLBACK cb, void *inst,
                                        const FpmArchiveInfo *info,
                                        const XattrState &st) {
  if (!st.out_path.empty())
    return st.out_path;
  if (st.stem_override < 0) {
    char buf[4096];
    strncpy(buf, ".xattr", sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    int n = cb(inst, FPM_CB_GET_SIDECAR_PATH, buf, (int64_t)sizeof(buf));
    if (n > 0)
      return std::string(buf);
  }
  std::string base = (info && info->archive_path && info->archive_path[0])
                         ? info->archive_path
                         : "archive";
  bool use_stem = (st.stem_override == 1) ||
                  (st.stem_override < 0 && info &&
                   (info->flags & FPM_ARC_FLAG_STEM_NAME) != 0);
  if (use_stem) {
    size_t slash = base.find_last_of("/\\");
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos &&
        (slash == std::string::npos || dot > slash)) {
      std::string ext = base.substr(dot);
      if (ext.size() == 4 &&
          (ext[1] == 'a' || ext[1] == 'A') &&
          (ext[2] == 'r' || ext[2] == 'R') &&
          (ext[3] == 'c' || ext[3] == 'C')) {
        base.resize(dot);
      }
    }
  }
  return base + ".xattr";
}

#ifndef _WIN32
static std::string b64_encode(const unsigned char *data, size_t len) {
  static const char tbl[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  for (size_t i = 0; i < len; i += 3) {
    uint32_t v = (uint32_t)data[i] << 16;
    if (i + 1 < len)
      v |= (uint32_t)data[i + 1] << 8;
    if (i + 2 < len)
      v |= (uint32_t)data[i + 2];
    out.push_back(tbl[(v >> 18) & 63]);
    out.push_back(tbl[(v >> 12) & 63]);
    out.push_back((i + 1 < len) ? tbl[(v >> 6) & 63] : '=');
    out.push_back((i + 2 < len) ? tbl[v & 63] : '=');
  }
  return out;
}
#endif

static int b64_val(unsigned char c) {
  if (c >= 'A' && c <= 'Z')
    return c - 'A';
  if (c >= 'a' && c <= 'z')
    return c - 'a' + 26;
  if (c >= '0' && c <= '9')
    return c - '0' + 52;
  if (c == '+')
    return 62;
  if (c == '/')
    return 63;
  return -1;
}

static bool b64_decode(const std::string &in,
                       std::vector<unsigned char> &out) {
  out.clear();
  if (in.empty())
    return true;
  if ((in.size() % 4) != 0)
    return false;
  for (size_t i = 0; i < in.size(); i += 4) {
    int v0 = b64_val((unsigned char)in[i]);
    int v1 = b64_val((unsigned char)in[i + 1]);
    int v2 = (in[i + 2] == '=') ? -2 : b64_val((unsigned char)in[i + 2]);
    int v3 = (in[i + 3] == '=') ? -2 : b64_val((unsigned char)in[i + 3]);
    if (v0 < 0 || v1 < 0 || v2 == -1 || v3 == -1)
      return false;
    uint32_t triple = ((uint32_t)v0 << 18) | ((uint32_t)v1 << 12) |
                      ((uint32_t)(v2 >= 0 ? v2 : 0) << 6) |
                      (uint32_t)(v3 >= 0 ? v3 : 0);
    out.push_back((unsigned char)((triple >> 16) & 0xFF));
    if (v2 >= 0)
      out.push_back((unsigned char)((triple >> 8) & 0xFF));
    if (v3 >= 0)
      out.push_back((unsigned char)(triple & 0xFF));
  }
  return true;
}

static bool parse_json_str(const char *&p, std::string &out) {
  out.clear();
  while (*p && isspace((unsigned char)*p))
    p++;
  if (*p != '"')
    return false;
  p++;
  while (*p && *p != '"') {
    if (*p == '\\') {
      p++;
      if (!*p)
        return false;
      char c = *p++;
      if (c == '"' || c == '\\' || c == '/')
        out.push_back(c);
      else if (c == 'b')
        out.push_back('\b');
      else if (c == 'f')
        out.push_back('\f');
      else if (c == 'n')
        out.push_back('\n');
      else if (c == 'r')
        out.push_back('\r');
      else if (c == 't')
        out.push_back('\t');
      else if (c == 'u') {
        unsigned int cp = 0;
        for (int i = 0; i < 4; i++) {
          if (!*p)
            return false;
          char h = *p++;
          cp <<= 4;
          if (h >= '0' && h <= '9')
            cp |= (unsigned)(h - '0');
          else if (h >= 'a' && h <= 'f')
            cp |= (unsigned)(h - 'a' + 10);
          else if (h >= 'A' && h <= 'F')
            cp |= (unsigned)(h - 'A' + 10);
          else
            return false;
        }
        if (cp >= 0xD800 && cp <= 0xDBFF) {
          if (p[0] != '\\' || p[1] != 'u')
            return false;
          p += 2;
          unsigned int lo = 0;
          for (int i = 0; i < 4; i++) {
            if (!*p)
              return false;
            char h = *p++;
            lo <<= 4;
            if (h >= '0' && h <= '9')
              lo |= (unsigned)(h - '0');
            else if (h >= 'a' && h <= 'f')
              lo |= (unsigned)(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F')
              lo |= (unsigned)(h - 'A' + 10);
            else
              return false;
          }
          if (lo < 0xDC00 || lo > 0xDFFF)
            return false;
          uint32_t u = 0x10000u + (((uint32_t)(cp - 0xD800u) << 10) |
                                   (uint32_t)(lo - 0xDC00u));
          out.push_back((char)(0xF0 | (u >> 18)));
          out.push_back((char)(0x80 | ((u >> 12) & 0x3F)));
          out.push_back((char)(0x80 | ((u >> 6) & 0x3F)));
          out.push_back((char)(0x80 | (u & 0x3F)));
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
          return false;
        } else if (cp < 0x80)
          out.push_back((char)cp);
        else if (cp < 0x800) {
          out.push_back((char)(0xC0 | (cp >> 6)));
          out.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
          out.push_back((char)(0xE0 | (cp >> 12)));
          out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
          out.push_back((char)(0x80 | (cp & 0x3F)));
        }
      } else {
        return false;
      }
    } else {
      out.push_back(*p++);
    }
  }
  if (*p != '"')
    return false;
  p++;
  return true;
}

static bool load_sidecar(const std::string &path, XattrState &st) {
  static const size_t kMaxLineBytes = 4u * 1024u * 1024u;
  static const size_t kMaxTotalBytes = 64u * 1024u * 1024u;
  FILE *fp = fpm_util::open_utf8(path, "rb");
  if (!fp)
    return false;
  std::string line;
  char buf[4096];
  size_t total_read = 0;
  while (fgets(buf, sizeof(buf), fp)) {
    size_t blen = strlen(buf);
    if (blen > kMaxTotalBytes - total_read || line.size() + blen > kMaxLineBytes) {
      fclose(fp);
      return false;
    }
    total_read += blen;
    line.append(buf, blen);
    if (!line.empty() && line[line.size() - 1] != '\n' && !feof(fp))
      continue;
    while (!line.empty() && (line[line.size() - 1] == '\n' ||
                             line[line.size() - 1] == '\r'))
      line.resize(line.size() - 1);
    const char *p = line.c_str();
    if (*p != '{') {
      line.clear();
      continue;
    }
    p++;
    std::string record, rpath, rtype;
    SavedEntryMeta meta;
    while (*p) {
      while (*p && (isspace((unsigned char)*p) || *p == ','))
        p++;
      if (*p == '}' || !*p)
        break;
      std::string key;
      if (!parse_json_str(p, key))
        break;
      while (*p && isspace((unsigned char)*p))
        p++;
      if (*p != ':')
        break;
      p++;
      while (*p && isspace((unsigned char)*p))
        p++;
      if (key == "record") {
        if (!parse_json_str(p, record))
          break;
      } else if (key == "path") {
        if (!parse_json_str(p, rpath))
          break;
      } else if (key == "type") {
        if (!parse_json_str(p, rtype))
          break;
        meta.is_dir = (rtype == "dir");
        meta.is_symlink = (rtype == "symlink");
      } else if (key == "win_attrs") {
        char *end = NULL;
        unsigned long v = strtoul(p, &end, 10);
        if (end && end != p) {
          meta.win_attrs = (uint32_t)v;
          meta.has_win_attrs = true;
          p = end;
        }
      } else if (key == "attrs" && *p == '{') {
        p++;
        while (*p) {
          while (*p && (isspace((unsigned char)*p) || *p == ','))
            p++;
          if (*p == '}') {
            p++;
            break;
          }
          std::string aname, b64;
          if (!parse_json_str(p, aname))
            break;
          while (*p && isspace((unsigned char)*p))
            p++;
          if (*p != ':')
            break;
          p++;
          if (!parse_json_str(p, b64))
            break;
          std::vector<unsigned char> raw;
          if (b64_decode(b64, raw))
            meta.xattrs[aname] = raw;
        }
      } else {
        /* Skip unknown scalar or string value */
        if (*p == '"') {
          std::string skip;
          if (!parse_json_str(p, skip))
            break;
        } else {
          while (*p && *p != ',' && *p != '}')
            p++;
        }
      }
    }
    if ((record == "xattr" || record == "winattr") && !rpath.empty())
      st.table[rpath] = meta;
    line.clear();
  }
  fclose(fp);
  st.sidecar_loaded = true;
  return true;
}

#ifdef _WIN32
static std::wstring utf8_to_wide(const char *s) {
  if (!s || !*s)
    return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
  if (n <= 1)
    return std::wstring();
  std::wstring out((size_t)n - 1, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s, -1, &out[0], n);
  return out;
}
#endif

static bool capture_and_write_entry(const FpmEntryInfo *e, XattrState &st) {
  if (!e->disk_path || !e->disk_path[0] || !e->rel_path || !e->rel_path[0])
    return true;
  const char *etype = (e->flags & FPM_ENTRY_IS_SYMLINK) ? "symlink"
                    : (e->flags & FPM_ENTRY_IS_DIR)     ? "dir"
                                                        : "file";
#ifdef _WIN32
  std::wstring wp = utf8_to_wide(e->disk_path);
  if (wp.empty())
    return true;
  DWORD attrs = GetFileAttributesW(wp.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES)
    return true;
  DWORD masked = attrs & kWinPortableAttrsMask;
  if (masked == 0)
    return true;
  FILE *out_fp = st.af ? st.af->fp() : NULL;
  if (!out_fp)
    return false;
  if (!st.header_written) {
    fputs("{\"record\":\"xattr_header\",\"version\":1,\"platform\":\"win64\"}\n",
          out_fp);
    st.header_written = true;
  }
  fputs("{\"record\":\"winattr\",\"path\":", out_fp);
  fpm_util::write_json_str(out_fp, e->rel_path);
  fprintf(out_fp, ",\"type\":\"%s\",\"win_attrs\":%lu}\n", etype,
          (unsigned long)masked);
  st.saved_entries++;
  return true;
#else
  FILE *out_fp = st.af ? st.af->fp() : NULL;
  if (!out_fp)
    return false;
  ssize_t list_sz = llistxattr(e->disk_path, NULL, 0);
  if (list_sz <= 0)
    return true;
  std::vector<char> names((size_t)list_sz + 1, '\0');
  list_sz = llistxattr(e->disk_path, &names[0], (size_t)list_sz);
  if (list_sz <= 0)
    return true;

  std::map<std::string, std::string> encoded;
  size_t off = 0;
  while (off < (size_t)list_sz) {
    std::string aname(&names[off]);
    off += aname.size() + 1;
    if (aname.empty() || !xattr_name_allowed(aname, st.ns_all))
      continue;
    ssize_t val_sz = lgetxattr(e->disk_path, aname.c_str(), NULL, 0);
    if (val_sz < 0)
      continue;
    std::vector<unsigned char> val((size_t)(val_sz > 0 ? val_sz : 1), 0);
    if (val_sz > 0) {
      ssize_t got = lgetxattr(e->disk_path, aname.c_str(), &val[0], (size_t)val_sz);
      if (got < 0)
        continue;
      val_sz = got;
    }
    encoded[aname] = b64_encode(val_sz > 0 ? &val[0] : NULL, (size_t)val_sz);
  }
  if (encoded.empty())
    return true;
  if (!st.header_written) {
    fputs("{\"record\":\"xattr_header\",\"version\":1,\"platform\":\"posix\"}\n",
          out_fp);
    st.header_written = true;
  }
  fputs("{\"record\":\"xattr\",\"path\":", out_fp);
  fpm_util::write_json_str(out_fp, e->rel_path);
  fprintf(out_fp, ",\"type\":\"%s\",\"attrs\":{", etype);
  bool first = true;
  for (std::map<std::string, std::string>::const_iterator it = encoded.begin();
       it != encoded.end(); ++it) {
    if (!first)
      fputc(',', out_fp);
    first = false;
    fpm_util::write_json_str(out_fp, it->first.c_str());
    fputc(':', out_fp);
    fpm_util::write_json_str(out_fp, it->second.c_str());
  }
  fputs("}}\n", out_fp);
  st.saved_entries++;
  return true;
#endif
}

static bool apply_meta_to_path(const std::string &rel_path,
                               const std::string &disk_path,
                               const XattrState &st, FPM_CALLBACK cb,
                               void *inst) {
  std::map<std::string, SavedEntryMeta>::const_iterator it =
      st.table.find(rel_path);
  if (it == st.table.end())
    return false;
  if (!is_safe_relpath(rel_path.c_str()))
    return false;
  const SavedEntryMeta &m = it->second;
  bool applied = false;
#ifdef _WIN32
  (void)cb;
  (void)inst;
  if (m.has_win_attrs) {
    std::wstring wp = utf8_to_wide(disk_path.c_str());
    if (!wp.empty()) {
      DWORD cur = GetFileAttributesW(wp.c_str());
      if (cur != INVALID_FILE_ATTRIBUTES) {
        DWORD next = (cur & ~kWinPortableAttrsMask) |
                     (m.win_attrs & kWinPortableAttrsMask);
        if (SetFileAttributesW(wp.c_str(), next))
          applied = true;
      }
    }
  }
#else
  for (std::map<std::string, std::vector<unsigned char> >::const_iterator ait =
           m.xattrs.begin();
       ait != m.xattrs.end(); ++ait) {
    if (!xattr_name_allowed(ait->first, st.ns_all))
      continue;
    const void *vp = ait->second.empty() ? (const void *)"" : &ait->second[0];
    if (lsetxattr(disk_path.c_str(), ait->first.c_str(), vp,
                  ait->second.size(), 0) == 0) {
      applied = true;
    } else {
      char msg[512];
      snprintf(msg, sizeof(msg), "cannot set xattr '%s' on '%s': %s",
               ait->first.c_str(), disk_path.c_str(), strerror(errno));
      cb(inst, FPM_CB_LOG, msg, FPM_LOG_WARN);
    }
  }
#endif
  return applied;
}

static bool depth_desc(const PendingDirRestore &a, const PendingDirRestore &b) {
  size_t da = 0, db = 0;
  for (size_t i = 0; i < a.rel_path.size(); i++)
    if (a.rel_path[i] == '/' || a.rel_path[i] == '\\')
      da++;
  for (size_t i = 0; i < b.rel_path.size(); i++)
    if (b.rel_path[i] == '/' || b.rel_path[i] == '\\')
      db++;
  return da > db;
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    XattrState &g_st = states()[instance];
    g_st.close();
    g_st = XattrState();
    callback(instance, FPM_CB_SET_ID, (void *)"xattr", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Save and restore POSIX xattrs / Win32 attributes sidecar",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=xattr[:opt1,opt2,...]\n  out=<path>          Sidecar path (default: <archive>.xattr; alias: file)\n  ns=user|all         POSIX xattr namespace filter (default: user)\n  security=0|1        Allow all namespaces (alias: ns=all)\n  optional=0|1        Warn instead of failing if sidecar missing\n  stem=0|1            Override --checksum-stem", 0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK);
    std::string param_str, perr;
    if (!fpm_util::get_param_str(callback, instance, 4096, param_str, perr) ||
        (!param_str.empty() && !parse_params(param_str.c_str(), g_st))) {
      callback(instance, FPM_CB_LOG,
               (void *)(!perr.empty()
                            ? perr.c_str()
                            : "invalid option (expected out=<path>, ns=user|all, security=0|1, optional=0|1, stem=0|1)"),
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
    XattrState &g_st = states()[instance];
    const FpmArchiveInfo *info = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &info, 0);
    if (sz < (int)sizeof(FpmArchiveInfo) || !info)
      return FPM_ERROR_INVALID_PARAM;

    g_st.close();
    g_st.table.clear();
    g_st.pending_dirs.clear();
    g_st.header_written = false;
    g_st.failed = false;
    g_st.saved_entries = 0;
    g_st.restored_entries = 0;
    g_st.skipped_entries = 0;
    g_st.cmd = info->cmd;

    std::string sidecar = resolve_sidecar_path(callback, instance, info, g_st);
    g_st.write_mode = (info->cmd == 'a' || info->cmd == 'm' ||
                       info->cmd == 'M' || info->cmd == 'u' ||
                       info->cmd == 'f');
    g_st.restore_mode = (info->cmd == 'x' || info->cmd == 'e');

    if (g_st.write_mode) {
      g_st.af = new fpm_util::AtomicFile();
      if (!g_st.af->open_temp(sidecar, false)) {
        delete g_st.af;
        g_st.af = NULL;
        g_st.failed = true;
        std::string msg = "cannot open xattr sidecar for write: " + sidecar;
        callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_ERROR);
        return FPM_ERROR_IO;
      }
    } else if (g_st.restore_mode) {
      if (!load_sidecar(sidecar, g_st)) {
        std::string msg = "xattr sidecar not found: " + sidecar;
        callback(instance, FPM_CB_LOG, (void *)msg.c_str(),
                 g_st.optional_sidecar ? FPM_LOG_INFO : FPM_LOG_WARN);
        return g_st.optional_sidecar ? FPM_OK : FPM_ERROR_SOFT;
      }
    }
    return FPM_OK;
  }

  case FPM_ENTRY: {
    XattrState &g_st = states()[instance];
    const FpmEntryInfo *e = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz < (int)sizeof(FpmEntryInfo) || !e)
      return FPM_ERROR_INVALID_PARAM;

    if (g_st.write_mode && g_st.af && g_st.af->fp() && !g_st.failed) {
      capture_and_write_entry(e, g_st);
    } else if (g_st.restore_mode && g_st.sidecar_loaded) {
      /* Never overwrite metadata on files skipped (e.g. -n) or failed. */
      if (e->status == FPM_STATUS_SKIPPED || e->status == FPM_STATUS_ERROR) {
        g_st.skipped_entries++;
        return FPM_OK;
      }
      if (!e->disk_path || !e->disk_path[0] || !e->rel_path || !e->rel_path[0])
        return FPM_OK;
      if (e->flags & FPM_ENTRY_IS_DIR) {
        if (g_st.table.find(e->rel_path) != g_st.table.end()) {
          PendingDirRestore pd;
          pd.rel_path = e->rel_path;
          pd.disk_path = e->disk_path;
          g_st.pending_dirs.push_back(pd);
        }
      } else {
        if (apply_meta_to_path(e->rel_path, e->disk_path, g_st, callback,
                               instance))
          g_st.restored_entries++;
      }
    }
    return FPM_OK;
  }

  case FPM_ARCHIVE_END: {
    XattrState &g_st = states()[instance];
    const FpmArchiveSummary *sum = NULL;
    int ssz = callback(instance, FPM_CB_GET_EVENT_DATA, &sum, 0);
    int exit_code =
        (ssz >= (int)sizeof(FpmArchiveSummary) && sum) ? sum->exit_code : 0;
    if (g_st.restore_mode && !g_st.pending_dirs.empty()) {
      std::sort(g_st.pending_dirs.begin(), g_st.pending_dirs.end(), depth_desc);
      for (size_t i = 0; i < g_st.pending_dirs.size(); i++) {
        if (apply_meta_to_path(g_st.pending_dirs[i].rel_path,
                               g_st.pending_dirs[i].disk_path, g_st, callback,
                               instance))
          g_st.restored_entries++;
      }
      g_st.pending_dirs.clear();
    }
    int io_err = (g_st.af && g_st.af->fp()) ? ferror(g_st.af->fp()) : 0;
    bool commit_ok =
        (g_st.write_mode && exit_code == 0 && io_err == 0 && !g_st.failed);
    g_st.close(commit_ok);
    if (g_st.write_mode && commit_ok && !g_st.failed) {
      char msg[128];
      snprintf(msg, sizeof(msg), "saved metadata for %llu entries",
               (unsigned long long)g_st.saved_entries);
      callback(instance, FPM_CB_LOG, msg, FPM_LOG_INFO);
    } else if (g_st.restore_mode && g_st.sidecar_loaded) {
      char msg[160];
      snprintf(msg, sizeof(msg),
               "restored metadata for %llu entries (%llu skipped)",
               (unsigned long long)g_st.restored_entries,
               (unsigned long long)g_st.skipped_entries);
      callback(instance, FPM_CB_LOG, msg, FPM_LOG_INFO);
    }
    if (io_err || g_st.failed)
      return FPM_ERROR_IO;
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}

