/*
 * cls_detect.h - Header-only CLS plugin inventory scanner for FPM plugins
 *
 * Scans filesystem directories for installed cls-*.so (Unix) or cls-*.dll
 * (Windows x64) plugins by filename ONLY — never calls dlopen/LoadLibraryW,
 * so scanning is instant and completely side-effect free.
 *
 * Search order mirrors src/Compression/CLS/C_CLS.cpp:
 *   - If explicit_dir is non-empty: scan ONLY explicit_dir (deterministic).
 *   - Otherwise: scan host exe_dir (FPM_CB_GET_EXE_DIR), plus
 *     /usr/local/lib/freearc and /usr/lib/freearc on Unix.
 *
 * Header-only with zero mutable globals / static C++ destructors (safe under
 * dlopen + atexit unloading).
 */
#ifndef FREEARC_FPM_CLS_DETECT_H
#define FREEARC_FPM_CLS_DETECT_H

#include <set>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#else
#include <dirent.h>
#endif

#include "../fpm.h"

namespace fpm_cls {

struct ClsInventory {
  std::string source;               /* "cls_dir", "exe_dir", or "none" */
  std::vector<std::string> dirs;    /* directories scanned */
  std::set<std::string> installed;  /* lowercase method names, e.g. "dispack" */

  void clear() {
    source = "none";
    dirs.clear();
    installed.clear();
  }

  bool has(const char *name) const {
    return name && installed.find(name) != installed.end();
  }

  bool has_any() const { return !installed.empty(); }
};

static inline std::string ascii_lower(const std::string &in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); i++) {
    unsigned char c = (unsigned char)in[i];
    out.push_back((char)((c >= 'A' && c <= 'Z') ? (c + 32) : c));
  }
  return out;
}

static inline void add_unique_dir(std::vector<std::string> &dirs,
                                  const std::string &dir) {
  if (dir.empty())
    return;
  for (size_t i = 0; i < dirs.size(); i++) {
    if (dirs[i] == dir)
      return;
  }
  dirs.push_back(dir);
}

static inline void scan_dir(const std::string &dir,
                            std::set<std::string> &out) {
  if (dir.empty())
    return;
#ifdef _WIN32
  std::string pat = dir;
  char last = pat[pat.size() - 1];
  if (last != '\\' && last != '/')
    pat.push_back('\\');
  pat += "cls-*.dll";
  int wn = MultiByteToWideChar(CP_UTF8, 0, pat.c_str(), -1, NULL, 0);
  if (wn <= 1)
    return;
  std::vector<wchar_t> wpat((size_t)wn);
  MultiByteToWideChar(CP_UTF8, 0, pat.c_str(), -1, &wpat[0], wn);
  WIN32_FIND_DATAW fd;
  HANDLE ff = FindFirstFileW(&wpat[0], &fd);
  if (ff == INVALID_HANDLE_VALUE)
    return;
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
      continue;
    int un = WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, NULL, 0, NULL,
                                 NULL);
    if (un <= 1)
      continue;
    std::string fname((size_t)(un - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, &fname[0], un, NULL,
                        NULL);
    std::string lower = ascii_lower(fname);
    if (lower.size() <= 8 || lower.compare(0, 4, "cls-") != 0 ||
        lower.compare(lower.size() - 4, 4, ".dll") != 0)
      continue;
    out.insert(lower.substr(4, lower.size() - 8));
  } while (FindNextFileW(ff, &fd));
  FindClose(ff);
#else
  DIR *d = opendir(dir.c_str());
  if (!d)
    return;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    std::string fname(ent->d_name);
    if (fname.size() <= 7 || fname.compare(0, 4, "cls-") != 0 ||
        fname.compare(fname.size() - 3, 3, ".so") != 0)
      continue;
    out.insert(ascii_lower(fname.substr(4, fname.size() - 7)));
  }
  closedir(d);
#endif
}

static inline void scan(FPM_CALLBACK cb, void *inst,
                        const std::string &explicit_dir, ClsInventory &inv) {
  inv.clear();
  if (!explicit_dir.empty()) {
    inv.source = "cls_dir";
    add_unique_dir(inv.dirs, explicit_dir);
  } else {
    char exe_dir[4096];
    exe_dir[0] = '\0';
    if (cb && cb(inst, FPM_CB_GET_EXE_DIR, exe_dir, (int64_t)sizeof(exe_dir)) >
                  0 &&
        exe_dir[0] != '\0') {
      inv.source = "exe_dir";
      add_unique_dir(inv.dirs, exe_dir);
    }
#ifndef _WIN32
    add_unique_dir(inv.dirs, "/usr/local/lib/freearc");
    add_unique_dir(inv.dirs, "/usr/lib/freearc");
    if (inv.source == "none")
      inv.source = "system";
#endif
  }
  for (size_t i = 0; i < inv.dirs.size(); i++)
    scan_dir(inv.dirs[i], inv.installed);
}

/* Must stay aligned with kAutoClsOrder[] in src/arc.cpp. */
static inline bool is_auto_cls(const char *name) {
  if (!name)
    return false;
  static const char *const kAuto[] = {
      "cso",     "minecraftw", "hatanaka", "pco",      "ecm",     "pcap",
      "dds",     "ktx2",       "mesh",     "wwise",    "wavpack", "brunsli",
      "ppa",     "paia",       "raw16",    "packpnm",  "precomp2","nest"};
  for (size_t i = 0; i < sizeof(kAuto) / sizeof(kAuto[0]); i++) {
    if (strcmp(name, kAuto[i]) == 0)
      return true;
  }
  return false;
}

static inline void add_unique_name(std::vector<std::string> &vec,
                                   const char *name) {
  if (!name || !*name)
    return;
  for (size_t i = 0; i < vec.size(); i++) {
    if (vec[i] == name)
      return;
  }
  vec.push_back(name);
}

static inline std::string join_csv(const std::vector<std::string> &vec) {
  std::string out;
  for (size_t i = 0; i < vec.size(); i++) {
    if (i > 0)
      out += ", ";
    out += vec[i];
  }
  return out;
}

static inline void write_json_str_basic(FILE *fp, const char *s) {
  fputc('"', fp);
  if (s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
      if (*p == '"')
        fputs("\\\"", fp);
      else if (*p == '\\')
        fputs("\\\\", fp);
      else if (*p == '\n')
        fputs("\\n", fp);
      else if (*p == '\r')
        fputs("\\r", fp);
      else if (*p == '\t')
        fputs("\\t", fp);
      else if (*p < 0x20)
        fprintf(fp, "\\u%04x", *p);
      else
        fputc((int)*p, fp);
    }
  }
  fputc('"', fp);
}

static inline void write_json_str_array(FILE *fp,
                                        const std::vector<std::string> &vec) {
  fputc('[', fp);
  for (size_t i = 0; i < vec.size(); i++) {
    if (i > 0)
      fputs(", ", fp);
    write_json_str_basic(fp, vec[i].c_str());
  }
  fputc(']', fp);
}

} /* namespace fpm_cls */

#endif /* FREEARC_FPM_CLS_DETECT_H */
