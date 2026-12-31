/*
 * fpm-convert - FreeArc Plugin Module (FPM) for converting external archive
 *               containers (.zip, .7z, .tar.*, .rar, .iso, .cab, ...) into
 *               standalone .arc archives in one step.
 *
 * Capabilities: FPM_CAP_HOOK | FPM_CAP_CONTAINER
 * Self-contained static read-only libarchive 3.8.12 (zlib, bzip2, liblzma,
 * zstd, lz4) with optional CLI fallback to 7z and unar (no shell).
 *
 * Usage:
 *   arc a --fpm=convert out.arc input.7z -m5
 *   arc a --fpm=convert:backend=auto,max_files=50000 out.arc a.zip b.tar.gz
 *
 * Options (--fpm=convert:<opt1>,<opt2>... or ';' separated):
 *   backend=auto|libarchive|7z|unar  Extraction backend (default: auto)
 *   max_files=<n>                    Max extracted entries (default: 100000)
 *   max_bytes=<sz>                   Max total extracted bytes (default: 16g)
 *   max_ratio=<n>                    Max extracted/source ratio (default: 200)
 *   symlinks=skip|allow              Symlink policy (default: skip)
 *   password=<str>                   Optional archive password
 *   keep_root=0|1                    Wrap extracted files under <stem>/ (default: 0)
 *   exts=<.e1|.e2>                   Extra container extensions (pipe-separated)
 *   soft=0|1                         Warn & skip on non-security backend error
 *   verbose=0|1                      Log each converted archive and backend used
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#include <direct.h>
#else
#include <dirent.h>
#include <limits.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utime.h>
#endif

#ifndef LIBARCHIVE_STATIC
#define LIBARCHIVE_STATIC 1
#endif
#include "archive.h"
#include "archive_entry.h"
#include "../fpm.h"

namespace {

static const uint64_t kDefaultMaxFiles = 100000ULL;
static const uint64_t kDefaultMaxBytes = 16ULL * 1024ULL * 1024ULL * 1024ULL;
static const uint64_t kDefaultMaxRatio = 200ULL;
static const uint64_t kDefaultRatioFloor = 16ULL * 1024ULL * 1024ULL;

#define LA_EOF    ARCHIVE_EOF
#define LA_OK     ARCHIVE_OK
#define LA_WARN   ARCHIVE_WARN
#define LA_FAILED ARCHIVE_FAILED
#define LA_FATAL  ARCHIVE_FATAL

#define LA_AE_IFMT  AE_IFMT
#define LA_AE_IFREG AE_IFREG
#define LA_AE_IFLNK AE_IFLNK
#define LA_AE_IFDIR AE_IFDIR

enum BackendMode {
  BACKEND_AUTO = 0,
  BACKEND_LIBARCHIVE = 1,
  BACKEND_7Z = 2,
  BACKEND_UNAR = 3
};

enum ExtractStatus {
  EX_OK = 0,
  EX_FAILED = 1,    /* Backend missing or failed to read container (may fallback) */
  EX_SECURITY = 2   /* Security violation or hard limit exceeded (never fallback, always abort) */
};

struct ConvertState {
  BackendMode backend;
  uint64_t max_files;
  uint64_t max_bytes;
  uint64_t max_ratio;
  bool max_ratio_explicit;
  bool allow_symlinks;
  bool keep_root;
  bool soft_fail;
  bool verbose;
  std::string password;
  std::string sevenzip_path;
  std::string unar_path;
  std::vector<std::string> extra_exts;

  uint64_t converted_archives;
  uint64_t extracted_files;
  uint64_t extracted_bytes;

  ConvertState()
      : backend(BACKEND_AUTO), max_files(kDefaultMaxFiles),
        max_bytes(kDefaultMaxBytes), max_ratio(kDefaultMaxRatio),
        max_ratio_explicit(false), allow_symlinks(false), keep_root(false),
        soft_fail(false), verbose(false), converted_archives(0),
        extracted_files(0), extracted_bytes(0) {}

  void wipe_secrets() {
    if (!password.empty()) {
      volatile char *p = (volatile char *)&password[0];
      for (size_t i = 0; i < password.size(); i++)
        p[i] = 0;
      password.clear();
    }
  }

  void reset_stats() {
    converted_archives = 0;
    extracted_files = 0;
    extracted_bytes = 0;
  }
};

static std::map<void *, ConvertState> *g_states = NULL;

static std::map<void *, ConvertState> &states() {
  if (!g_states)
    g_states = new std::map<void *, ConvertState>();
  return *g_states;
}

/* --- String & size helpers --- */

static std::string to_lower_ascii(const std::string &s) {
  std::string out = s;
  for (size_t i = 0; i < out.size(); i++)
    out[i] = (char)tolower((unsigned char)out[i]);
  return out;
}

static std::string trim_ascii(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && isspace((unsigned char)s[a]))
    a++;
  while (b > a && isspace((unsigned char)s[b - 1]))
    b--;
  return s.substr(a, b - a);
}

static bool parse_bool(const std::string &v, bool &out) {
  std::string l = to_lower_ascii(trim_ascii(v));
  if (l == "1" || l == "true" || l == "yes" || l == "on") {
    out = true;
    return true;
  }
  if (l == "0" || l == "false" || l == "no" || l == "off") {
    out = false;
    return true;
  }
  return false;
}

static bool parse_u64(const std::string &v, uint64_t &out) {
  std::string s = trim_ascii(v);
  if (s.empty() || s[0] == '-')
    return false;
  char *end = NULL;
  unsigned long long val = strtoull(s.c_str(), &end, 10);
  if (end == s.c_str() || *end != '\0')
    return false;
  out = (uint64_t)val;
  return true;
}

static bool parse_size(const std::string &v, uint64_t &out) {
  std::string s = to_lower_ascii(trim_ascii(v));
  if (s.empty() || s[0] == '-')
    return false;
  char *end = NULL;
  unsigned long long val = strtoull(s.c_str(), &end, 10);
  if (end == s.c_str())
    return false;
  uint64_t mult = 1ULL;
  std::string suf = end;
  if (suf.empty() || suf == "b") {
    mult = 1ULL;
  } else if (suf == "k" || suf == "kb" || suf == "kib") {
    mult = 1024ULL;
  } else if (suf == "m" || suf == "mb" || suf == "mib") {
    mult = 1024ULL * 1024ULL;
  } else if (suf == "g" || suf == "gb" || suf == "gib") {
    mult = 1024ULL * 1024ULL * 1024ULL;
  } else if (suf == "t" || suf == "tb" || suf == "tib") {
    mult = 1024ULL * 1024ULL * 1024ULL * 1024ULL;
  } else {
    return false;
  }
  if (val > UINT64_MAX / mult)
    return false;
  out = (uint64_t)val * mult;
  return true;
}

static void host_log(FPM_CALLBACK cb, void *inst, int level,
                     const std::string &msg) {
  if (cb)
    cb(inst, FPM_CB_LOG, (void *)msg.c_str(), level);
}

static bool get_param_str_checked(FPM_CALLBACK cb, void *inst,
                                  std::string &out, std::string &err) {
  out.clear();
  if (!cb)
    return true;
  char buf[4096];
  buf[0] = '\0';
  int n = cb(inst, FPM_CB_GET_PARAMSTR, buf, (int64_t)sizeof(buf));
  if (n < 0)
    return true;
  if (n >= (int)sizeof(buf)) {
    err = "option string exceeds 4095 bytes";
    return false;
  }
  buf[n] = '\0';
  out.assign(buf, (size_t)n);
  volatile char *vb = (volatile char *)buf;
  for (size_t i = 0; i < sizeof(buf); i++)
    vb[i] = 0;
  return true;
}

static bool parse_options(const std::string &params, ConvertState &st,
                          std::string &err) {
  if (params.empty())
    return true;
  size_t pos = 0;
  while (pos < params.size()) {
    size_t sep = params.find_first_of(",;", pos);
    std::string tok = (sep == std::string::npos)
                          ? params.substr(pos)
                          : params.substr(pos, sep - pos);
    pos = (sep == std::string::npos) ? params.size() : sep + 1;
    tok = trim_ascii(tok);
    if (tok.empty())
      continue;
    size_t eq = tok.find('=');
    if (eq == std::string::npos) {
      err = "invalid option (expected key=value): " + tok;
      return false;
    }
    std::string k = to_lower_ascii(trim_ascii(tok.substr(0, eq)));
    std::string v = tok.substr(eq + 1);
    if (k == "backend") {
      std::string lv = to_lower_ascii(trim_ascii(v));
      if (lv == "auto")
        st.backend = BACKEND_AUTO;
      else if (lv == "libarchive" || lv == "archive")
        st.backend = BACKEND_LIBARCHIVE;
      else if (lv == "7z" || lv == "7zip")
        st.backend = BACKEND_7Z;
      else if (lv == "unar")
        st.backend = BACKEND_UNAR;
      else {
        err = "unknown backend: " + v + " (use auto|libarchive|7z|unar)";
        return false;
      }
    } else if (k == "max_files") {
      if (!parse_u64(v, st.max_files) || st.max_files == 0) {
        err = "invalid max_files: " + v;
        return false;
      }
    } else if (k == "max_bytes") {
      if (!parse_size(v, st.max_bytes) || st.max_bytes == 0) {
        err = "invalid max_bytes: " + v;
        return false;
      }
    } else if (k == "max_ratio") {
      if (!parse_u64(v, st.max_ratio) || st.max_ratio == 0) {
        err = "invalid max_ratio: " + v;
        return false;
      }
      st.max_ratio_explicit = true;
    } else if (k == "symlinks") {
      std::string lv = to_lower_ascii(trim_ascii(v));
      if (lv == "skip" || lv == "0" || lv == "false")
        st.allow_symlinks = false;
      else if (lv == "allow" || lv == "1" || lv == "true")
        st.allow_symlinks = true;
      else {
        err = "invalid symlinks policy: " + v + " (use skip|allow)";
        return false;
      }
    } else if (k == "password" || k == "pw") {
      st.password = v;
    } else if (k == "sevenzip" || k == "7z") {
      st.sevenzip_path = trim_ascii(v);
    } else if (k == "unar") {
      st.unar_path = trim_ascii(v);
    } else if (k == "keep_root") {
      if (!parse_bool(v, st.keep_root)) {
        err = "invalid keep_root: " + v;
        return false;
      }
    } else if (k == "exts") {
      size_t ep = 0;
      while (ep < v.size()) {
        size_t bar = v.find('|', ep);
        std::string ext =
            (bar == std::string::npos) ? v.substr(ep) : v.substr(ep, bar - ep);
        ep = (bar == std::string::npos) ? v.size() : bar + 1;
        ext = to_lower_ascii(trim_ascii(ext));
        if (!ext.empty()) {
          if (ext[0] != '.')
            ext = "." + ext;
          st.extra_exts.push_back(ext);
        }
      }
    } else if (k == "soft") {
      if (!parse_bool(v, st.soft_fail)) {
        err = "invalid soft: " + v;
        return false;
      }
    } else if (k == "verbose") {
      if (!parse_bool(v, st.verbose)) {
        err = "invalid verbose: " + v;
        return false;
      }
    } else {
      err = "unknown option: " + k;
      return false;
    }
  }
  return true;
}

/* --- UTF-8 / Win32 helpers --- */

#ifdef _WIN32
static std::wstring utf8_to_wide(const std::string &s) {
  if (s.empty())
    return std::wstring();
  int wn = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, NULL, 0);
  if (wn <= 1)
    return std::wstring();
  std::wstring out((size_t)wn - 1, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &out[0], wn);
  return out;
}

static std::string wide_to_utf8(const std::wstring &w) {
  if (w.empty())
    return std::string();
  int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, NULL, 0, NULL, NULL);
  if (n <= 1)
    return std::string();
  std::string out((size_t)n - 1, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &out[0], n, NULL, NULL);
  return out;
}
#endif

static FILE *open_rb(const std::string &path) {
#ifdef _WIN32
  std::wstring wp = utf8_to_wide(path);
  return wp.empty() ? NULL : _wfopen(wp.c_str(), L"rb");
#else
  return fopen(path.c_str(), "rb");
#endif
}

static bool get_file_size_u64(const std::string &path, uint64_t &out_size) {
  out_size = 0;
#ifdef _WIN32
  std::wstring wp = utf8_to_wide(path);
  if (wp.empty())
    return false;
  WIN32_FILE_ATTRIBUTE_DATA fad;
  if (!GetFileAttributesExW(wp.c_str(), GetFileExInfoStandard, &fad))
    return false;
  if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
    return false;
  out_size = ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
  return true;
#else
  struct stat st;
  if (lstat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
    return false;
  out_size = (uint64_t)st.st_size;
  return true;
#endif
}

static bool ratio_exceeded(const ConvertState &st, uint64_t src_size,
                           uint64_t extracted_bytes) {
  uint64_t effective_src = src_size > 0 ? src_size : 1ULL;
  if (!st.max_ratio_explicit && extracted_bytes < kDefaultRatioFloor)
    return false;
  if (st.max_ratio > UINT64_MAX / effective_src)
    return false;
  return extracted_bytes > st.max_ratio * effective_src;
}

/* --- Container detection (extension + magic bytes) --- */

static bool ends_with_ci(const std::string &low, const char *suffix) {
  size_t sl = strlen(suffix);
  return low.size() > sl && low.compare(low.size() - sl, sl, suffix) == 0;
}

static bool has_container_extension(const std::string &path,
                                    const ConvertState &st) {
  size_t sl = path.find_last_of("/\\");
  std::string base = (sl == std::string::npos) ? path : path.substr(sl + 1);
  std::string low = to_lower_ascii(base);

  if (ends_with_ci(low, ".arc"))
    return false;

  for (size_t i = 0; i < st.extra_exts.size(); i++) {
    if (ends_with_ci(low, st.extra_exts[i].c_str()))
      return true;
  }

  static const char *const kExts[] = {
      ".tar.gz",   ".tar.bz2", ".tar.xz", ".tar.zst", ".tar.lz4",
      ".tar.lz",   ".tar.lzma",".tar.sz", ".tar.br",  ".tar.z",
      ".zip",      ".cbz",     ".7z",     ".tar",     ".tgz",
      ".tbz",      ".tbz2",    ".txz",    ".tzst",    ".tlz",
      ".tlz4",     ".rar",     ".cbr",    ".iso",     ".cab",
      ".cpio",     ".ar",      ".deb",    ".rpm",     ".xar",
      ".lha",      ".lzh",     ".arj",    ".wim",     NULL};
  for (int i = 0; kExts[i]; i++) {
    if (ends_with_ci(low, kExts[i]))
      return true;
  }
  return false;
}

static bool has_container_magic(const std::string &path,
                                const ConvertState &st) {
  FILE *fp = open_rb(path);
  if (!fp)
    return false;
  uint8_t hdr[512];
  size_t n = fread(hdr, 1, sizeof(hdr), fp);
  fclose(fp);
  if (n < 4)
    return false;

  /* ZIP */
  if (hdr[0] == 'P' && hdr[1] == 'K' &&
      ((hdr[2] == 3 && hdr[3] == 4) || (hdr[2] == 5 && hdr[3] == 6) ||
       (hdr[2] == 7 && hdr[3] == 8)))
    return true;
  /* 7z */
  if (n >= 6 && hdr[0] == 0x37 && hdr[1] == 0x7A && hdr[2] == 0xBC &&
      hdr[3] == 0xAF && hdr[4] == 0x27 && hdr[5] == 0x1C)
    return true;
  /* RAR4 / RAR5 */
  if (n >= 7 && memcmp(hdr, "Rar!\x1A\x07", 6) == 0)
    return true;
  /* gzip */
  if (hdr[0] == 0x1F && hdr[1] == 0x8B)
    return true;
  /* bzip2 */
  if (hdr[0] == 'B' && hdr[1] == 'Z' && hdr[2] == 'h')
    return true;
  /* xz */
  if (n >= 6 && hdr[0] == 0xFD && hdr[1] == '7' && hdr[2] == 'z' &&
      hdr[3] == 'X' && hdr[4] == 'Z' && hdr[5] == 0x00)
    return true;
  /* zstd */
  if (hdr[0] == 0x28 && hdr[1] == 0xB5 && hdr[2] == 0x2F && hdr[3] == 0xFD)
    return true;
  /* lz4 frame */
  if (hdr[0] == 0x04 && hdr[1] == 0x22 && hdr[2] == 0x4D && hdr[3] == 0x18)
    return true;
  /* lzip */
  if (memcmp(hdr, "LZIP", 4) == 0)
    return true;
  /* CAB */
  if (memcmp(hdr, "MSCF", 4) == 0)
    return true;
  /* ar / deb */
  if (n >= 8 && memcmp(hdr, "!<arch>\n", 8) == 0)
    return true;
  /* rpm */
  if (hdr[0] == 0xED && hdr[1] == 0xAB && hdr[2] == 0xEE && hdr[3] == 0xDB)
    return true;
  /* xar */
  if (memcmp(hdr, "xar!", 4) == 0)
    return true;
  /* wim */
  if (n >= 8 && memcmp(hdr, "MSWIM\0\0\0", 8) == 0)
    return true;
  /* cpio (newc/odc) */
  if (n >= 6 &&
      (memcmp(hdr, "070701", 6) == 0 || memcmp(hdr, "070702", 6) == 0 ||
       memcmp(hdr, "070707", 6) == 0))
    return true;
  /* tar ustar */
  if (n >= 262 && memcmp(hdr + 257, "ustar", 5) == 0)
    return true;
  /* lha / lzh */
  if (n >= 7 && hdr[2] == '-' && hdr[3] == 'l' && hdr[4] == 'h' &&
      hdr[6] == '-')
    return true;
  /* arj */
  if (hdr[0] == 0x60 && hdr[1] == 0xEA)
    return true;
  /* If user passed explicit extra_exts, trust extension + let backend verify */
  size_t sl = path.find_last_of("/\\");
  std::string low =
      to_lower_ascii((sl == std::string::npos) ? path : path.substr(sl + 1));
  for (size_t i = 0; i < st.extra_exts.size(); i++) {
    if (ends_with_ci(low, st.extra_exts[i].c_str()))
      return true;
  }
  /* ISO9660 primary volume descriptor lives at offset 0x8001 ("CD001") */
  if (ends_with_ci(low, ".iso")) {
    FILE *fp2 = open_rb(path);
    if (fp2) {
      if (fseek(fp2, 0x8001L, SEEK_SET) == 0) {
        uint8_t iso_sig[5];
        if (fread(iso_sig, 1, 5, fp2) == 5 &&
            memcmp(iso_sig, "CD001", 5) == 0) {
          fclose(fp2);
          return true;
        }
      }
      fclose(fp2);
    }
  }
  /* Legacy tar (no ustar magic) and .tar.lzma/.tar.sz/.tar.br/.tar.z */
  if (ends_with_ci(low, ".tar") || ends_with_ci(low, ".tar.lzma") ||
      ends_with_ci(low, ".tar.sz") || ends_with_ci(low, ".tar.br") ||
      ends_with_ci(low, ".tar.z")) {
    return true;
  }
  return false;
}

static bool is_container_candidate(const std::string &path,
                                   const ConvertState &st) {
  if (!has_container_extension(path, st))
    return false;
  uint64_t sz = 0;
  if (!get_file_size_u64(path, sz) || sz == 0)
    return false;
  return has_container_magic(path, st);
}

/* --- Path safety & filesystem helpers --- */

static bool is_win_reserved_name(const std::string &seg) {
  size_t dot = seg.find('.');
  std::string stem = (dot == std::string::npos) ? seg : seg.substr(0, dot);
  std::string up;
  up.reserve(stem.size());
  for (size_t i = 0; i < stem.size(); i++)
    up.push_back((char)toupper((unsigned char)stem[i]));
  if (up == "CON" || up == "PRN" || up == "AUX" || up == "NUL" ||
      up == "CONIN$" || up == "CONOUT$")
    return true;
  if (up.size() == 4 &&
      (up.compare(0, 3, "COM") == 0 || up.compare(0, 3, "LPT") == 0) &&
      up[3] >= '1' && up[3] <= '9')
    return true;
  return false;
}

static bool sanitize_rel_path(const std::string &raw, std::string &clean,
                              bool &is_root_dot, std::string &reason) {
  clean.clear();
  is_root_dot = false;
  if (raw.empty()) {
    is_root_dot = true;
    return true;
  }
  /* Reject control chars including NUL and DEL (0x7F) */
  for (size_t i = 0; i < raw.size(); i++) {
    unsigned char c = (unsigned char)raw[i];
    if (c == 0 || c < 0x20 || c == 0x7Fu) {
      reason = "control character in entry path";
      return false;
    }
  }
  /* Reject absolute POSIX paths */
  if (raw[0] == '/' || raw[0] == '\\') {
    reason = "absolute entry path: " + raw;
    return false;
  }
  /* Reject Windows drive-prefixed paths (e.g. C:\foo or C:foo) */
  if (raw.size() >= 2 && isalpha((unsigned char)raw[0]) && raw[1] == ':') {
    reason = "drive-letter entry path: " + raw;
    return false;
  }

  std::vector<std::string> parts;
  size_t i = 0;
  while (i < raw.size()) {
    while (i < raw.size() && (raw[i] == '/' || raw[i] == '\\'))
      i++;
    if (i >= raw.size())
      break;
    size_t j = i;
    while (j < raw.size() && raw[j] != '/' && raw[j] != '\\')
      j++;
    std::string seg = raw.substr(i, j - i);
    i = j;
    if (seg == ".")
      continue;
    if (seg == "..") {
      reason = "path traversal ('..') in entry: " + raw;
      return false;
    }
    if (seg.find(':') != std::string::npos) {
      reason = "colon / ADS in entry segment: " + raw;
      return false;
    }
    if (!seg.empty() && (seg[seg.size() - 1] == '.' || seg[seg.size() - 1] == ' ')) {
      reason = "trailing dot/space in entry segment: " + raw;
      return false;
    }
    if (is_win_reserved_name(seg)) {
      reason = "reserved Windows device name in entry: " + raw;
      return false;
    }
    if (!seg.empty())
      parts.push_back(seg);
  }
  if (parts.empty()) {
    is_root_dot = true;
    return true;
  }
  for (size_t k = 0; k < parts.size(); k++) {
    if (k > 0)
      clean.push_back('/');
    clean += parts[k];
  }
  return true;
}

static bool symlink_target_escapes(const std::string &entry_rel,
                                   const std::string &target) {
  if (target.empty())
    return false;
  if (target[0] == '/' || target[0] == '\\')
    return true;
  if (target.size() >= 2 && isalpha((unsigned char)target[0]) &&
      target[1] == ':')
    return true;

  /* Start from entry's parent directory depth */
  std::vector<std::string> stack;
  size_t sl = entry_rel.find_last_of('/');
  if (sl != std::string::npos) {
    size_t i = 0;
    while (i < sl) {
      size_t j = entry_rel.find('/', i);
      if (j == std::string::npos || j > sl)
        j = sl;
      if (j > i)
        stack.push_back(entry_rel.substr(i, j - i));
      i = j + 1;
    }
  }

  /* Walk target components */
  size_t i = 0;
  while (i < target.size()) {
    while (i < target.size() && (target[i] == '/' || target[i] == '\\'))
      i++;
    if (i >= target.size())
      break;
    size_t j = i;
    while (j < target.size() && target[j] != '/' && target[j] != '\\')
      j++;
    std::string seg = target.substr(i, j - i);
    i = j;
    if (seg == ".")
      continue;
    if (seg == "..") {
      if (stack.empty())
        return true;
      stack.pop_back();
    } else {
      stack.push_back(seg);
    }
  }
  return false;
}

static std::string join_os(const std::string &a, const std::string &b) {
  if (a.empty())
    return b;
  char last = a[a.size() - 1];
  if (last == '/' || last == '\\')
    return a + b;
  return a + "/" + b;
}

static bool ensure_dirs_for_path(const std::string &dest_dir,
                                 const std::string &rel_dir,
                                 std::string &err) {
  if (rel_dir.empty())
    return true;
  std::string cur = dest_dir;
  size_t i = 0;
  while (i < rel_dir.size()) {
    size_t j = rel_dir.find('/', i);
    if (j == std::string::npos)
      j = rel_dir.size();
    std::string seg = rel_dir.substr(i, j - i);
    i = j + 1;
    if (seg.empty())
      continue;
    cur = join_os(cur, seg);
#ifdef _WIN32
    std::wstring wcur = utf8_to_wide(cur);
    if (wcur.empty()) {
      err = "invalid UTF-8 directory path";
      return false;
    }
    DWORD attr = GetFileAttributesW(wcur.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
      if (!CreateDirectoryW(wcur.c_str(), NULL) &&
          GetLastError() != ERROR_ALREADY_EXISTS) {
        err = "cannot create directory: " + cur;
        return false;
      }
    } else if (!(attr & FILE_ATTRIBUTE_DIRECTORY) ||
               (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
      err = "unsafe non-directory component: " + cur;
      return false;
    }
#else
    struct stat st;
    if (lstat(cur.c_str(), &st) != 0) {
      if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
        err = "cannot create directory: " + cur;
        return false;
      }
    } else if (!S_ISDIR(st.st_mode)) {
      err = "unsafe non-directory component: " + cur;
      return false;
    }
#endif
  }
  return true;
}

static void clear_dir_contents(const std::string &dir) {
  if (dir.empty())
    return;
#ifdef _WIN32
  std::wstring pat = utf8_to_wide(join_os(dir, "*"));
  if (pat.empty())
    return;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pat.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE)
    return;
  do {
    std::wstring name(fd.cFileName);
    if (name == L"." || name == L"..")
      continue;
    std::string child = join_os(dir, wide_to_utf8(name));
    std::wstring wchild = utf8_to_wide(child);
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        clear_dir_contents(child);
      RemoveDirectoryW(wchild.c_str());
    } else {
      SetFileAttributesW(wchild.c_str(), FILE_ATTRIBUTE_NORMAL);
      DeleteFileW(wchild.c_str());
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
#else
  DIR *d = opendir(dir.c_str());
  if (!d)
    return;
  struct dirent *e;
  while ((e = readdir(d)) != NULL) {
    if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
      continue;
    std::string child = join_os(dir, e->d_name);
    struct stat st;
    if (lstat(child.c_str(), &st) == 0) {
      if (S_ISDIR(st.st_mode)) {
        clear_dir_contents(child);
        rmdir(child.c_str());
      } else {
        unlink(child.c_str());
      }
    }
  }
  closedir(d);
#endif
}

static void apply_file_meta(const std::string &path, unsigned int perm,
                            bool has_mtime, int64_t mtime) {
#ifdef _WIN32
  (void)perm;
  if (has_mtime && mtime > 0) {
    std::wstring wp = utf8_to_wide(path);
    HANDLE h = CreateFileW(wp.c_str(), FILE_WRITE_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
      uint64_t ticks = ((uint64_t)mtime + 11644473600ULL) * 10000000ULL;
      FILETIME ft;
      ft.dwLowDateTime = (DWORD)(ticks & 0xFFFFFFFFULL);
      ft.dwHighDateTime = (DWORD)(ticks >> 32);
      SetFileTime(h, NULL, NULL, &ft);
      CloseHandle(h);
    }
  }
#else
  if (perm != 0) {
    chmod(path.c_str(), (mode_t)((perm & 0777) | 0400));
  }
  if (has_mtime && mtime >= 0) {
    struct utimbuf ut;
    ut.actime = (time_t)mtime;
    ut.modtime = (time_t)mtime;
    utime(path.c_str(), &ut);
  }
#endif
}

/* --- Backend 1: statically linked minimal read-only libarchive 3.8.12 --- */

static void enable_minimal_libarchive(struct archive *a) {
  archive_read_support_filter_none(a);
  archive_read_support_filter_gzip(a);
  archive_read_support_filter_bzip2(a);
  archive_read_support_filter_xz(a);
  archive_read_support_filter_lzma(a);
  archive_read_support_filter_lzip(a);
  archive_read_support_filter_zstd(a);
  archive_read_support_filter_lz4(a);
  archive_read_support_filter_compress(a);

  archive_read_support_format_empty(a);
  archive_read_support_format_zip(a);
  archive_read_support_format_7zip(a);
  archive_read_support_format_tar(a);
  archive_read_support_format_rar(a);
  archive_read_support_format_rar5(a);
  archive_read_support_format_iso9660(a);
  archive_read_support_format_cab(a);
  archive_read_support_format_cpio(a);
  archive_read_support_format_ar(a);
  archive_read_support_format_lha(a);
}

static bool copy_file_bytes(const std::string &src, const std::string &dst,
                            uint64_t &out_bytes, std::string &err) {
  out_bytes = 0;
  FILE *in = open_rb(src);
  if (!in) {
    err = "cannot open hardlink source: " + src;
    return false;
  }
#ifdef _WIN32
  std::wstring wdst = utf8_to_wide(dst);
  FILE *out = wdst.empty() ? NULL : _wfopen(wdst.c_str(), L"wb");
#else
  int fd = open(dst.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
  FILE *out = (fd >= 0) ? fdopen(fd, "wb") : NULL;
  if (!out && fd >= 0)
    close(fd);
#endif
  if (!out) {
    fclose(in);
    err = "cannot create file: " + dst;
    return false;
  }
  uint8_t buf[65536];
  size_t r;
  while ((r = fread(buf, 1, sizeof(buf), in)) > 0) {
    if (fwrite(buf, 1, r, out) != r) {
      err = "write error: " + dst;
      fclose(in);
      fclose(out);
      return false;
    }
    out_bytes += (uint64_t)r;
  }
  bool ok = !ferror(in) && !ferror(out);
  fclose(in);
  fclose(out);
  if (!ok)
    err = "I/O error copying hardlink: " + dst;
  return ok;
}

static ExtractStatus extract_via_libarchive(
    FPM_CALLBACK cb, void *inst, const ConvertState &st,
    const std::string &src_path, uint64_t src_size, const std::string &dest_dir,
    uint64_t max_files, uint64_t max_bytes, uint64_t &out_files,
    uint64_t &out_bytes, std::string &err) {
  (void)cb;
  (void)inst;
  out_files = 0;
  out_bytes = 0;
  struct archive *a = archive_read_new();
  if (!a) {
    err = "archive_read_new failed";
    return EX_FAILED;
  }
  enable_minimal_libarchive(a);
  if (!st.password.empty())
    archive_read_add_passphrase(a, st.password.c_str());

  int open_rc;
#ifdef _WIN32
  std::wstring wsrc = utf8_to_wide(src_path);
  if (!wsrc.empty())
    open_rc = archive_read_open_filename_w(a, wsrc.c_str(), 65536);
  else
    open_rc = archive_read_open_filename(a, src_path.c_str(), 65536);
#else
  open_rc = archive_read_open_filename(a, src_path.c_str(), 65536);
#endif
  if (open_rc != LA_OK && open_rc != LA_WARN) {
    const char *es = archive_error_string(a);
    err = es ? es : "cannot open archive with libarchive";
    archive_read_close(a);
    archive_read_free(a);
    return EX_FAILED;
  }

  ExtractStatus status = EX_OK;
  uint64_t entries_seen = 0;
  uint64_t files_written = 0;
  uint64_t total_written = 0;

  struct archive_entry *ae = NULL;
  for (;;) {
    int r = archive_read_next_header(a, &ae);
    if (r == LA_EOF)
      break;
    if (r == LA_FAILED || r == LA_FATAL) {
      const char *es = archive_error_string(a);
      err = es ? es : "libarchive header error";
      status = EX_FAILED;
      break;
    }

    const char *raw_name = archive_entry_pathname_utf8(ae);
    if (!raw_name)
      raw_name = archive_entry_pathname(ae);
    if (!raw_name) {
      err = "archive entry has NULL path";
      status = EX_SECURITY;
      break;
    }

    std::string rel;
    bool is_root_dot = false;
    if (!sanitize_rel_path(raw_name, rel, is_root_dot, err)) {
      status = EX_SECURITY;
      break;
    }
    if (is_root_dot)
      continue;

    entries_seen++;
    if (entries_seen > max_files) {
      err = "archive exceeds max_files limit";
      status = EX_SECURITY;
      break;
    }

    unsigned int ftype = (unsigned int)archive_entry_filetype(ae) & LA_AE_IFMT;
    unsigned int perm = (unsigned int)archive_entry_perm(ae);
    bool has_mtime = archive_entry_mtime_is_set(ae) != 0;
    int64_t mtime = has_mtime ? (int64_t)archive_entry_mtime(ae) : 0;
    std::string dst_full = join_os(dest_dir, rel);

    size_t sl = rel.find_last_of('/');
    std::string parent_rel = (sl == std::string::npos) ? "" : rel.substr(0, sl);

    if (ftype == LA_AE_IFDIR) {
      if (!ensure_dirs_for_path(dest_dir, rel, err)) {
        status = EX_SECURITY;
        break;
      }
      continue;
    }

    const char *hlink = archive_entry_hardlink_utf8(ae);
    if (!hlink)
      hlink = archive_entry_hardlink(ae);
    if (hlink && *hlink) {
      std::string hrel;
      bool hdot = false;
      if (!sanitize_rel_path(hlink, hrel, hdot, err) || hdot) {
        status = EX_SECURITY;
        break;
      }
      if (!ensure_dirs_for_path(dest_dir, parent_rel, err)) {
        status = EX_SECURITY;
        break;
      }
      uint64_t copied = 0;
      if (!copy_file_bytes(join_os(dest_dir, hrel), dst_full, copied, err)) {
        status = EX_FAILED;
        break;
      }
      if (copied > max_bytes || total_written > max_bytes - copied) {
        err = "archive exceeds max_bytes limit";
        status = EX_SECURITY;
        break;
      }
      total_written += copied;
      if (ratio_exceeded(st, src_size, total_written)) {
        err = "archive exceeds max_ratio limit (possible zip bomb)";
        status = EX_SECURITY;
        break;
      }
      files_written++;
      apply_file_meta(dst_full, perm, has_mtime, mtime);
      continue;
    }

    if (ftype == LA_AE_IFLNK) {
      const char *target = archive_entry_symlink_utf8(ae);
      if (!target)
        target = archive_entry_symlink(ae);
      if (!target)
        continue;
      if (symlink_target_escapes(rel, target)) {
        err = std::string("symlink escapes extraction root: ") + rel + " -> " +
              target;
        status = EX_SECURITY;
        break;
      }
      if (!st.allow_symlinks)
        continue;
#ifndef _WIN32
      if (!ensure_dirs_for_path(dest_dir, parent_rel, err)) {
        status = EX_SECURITY;
        break;
      }
      unlink(dst_full.c_str());
      if (symlink(target, dst_full.c_str()) != 0) {
        err = "cannot create symlink: " + dst_full;
        status = EX_FAILED;
        break;
      }
      files_written++;
#endif
      continue;
    }

    if (ftype != LA_AE_IFREG && ftype != 0)
      continue; /* Skip FIFOs, device nodes, sockets */

    if (archive_entry_size_is_set(ae)) {
      int64_t declared = (int64_t)archive_entry_size(ae);
      if (declared < 0 || (uint64_t)declared > max_bytes ||
          total_written > max_bytes - (uint64_t)declared) {
        err = "archive entry exceeds max_bytes limit";
        status = EX_SECURITY;
        break;
      }
      if (ratio_exceeded(st, src_size, total_written + (uint64_t)declared)) {
        err = "archive exceeds max_ratio limit (possible zip bomb)";
        status = EX_SECURITY;
        break;
      }
    }

    if (!ensure_dirs_for_path(dest_dir, parent_rel, err)) {
      status = EX_SECURITY;
      break;
    }

#ifdef _WIN32
    std::wstring wdst = utf8_to_wide(dst_full);
    FILE *out = wdst.empty() ? NULL : _wfopen(wdst.c_str(), L"wb");
#else
    unlink(dst_full.c_str());
    int fd =
        open(dst_full.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
    FILE *out = (fd >= 0) ? fdopen(fd, "wb") : NULL;
    if (!out && fd >= 0)
      close(fd);
#endif
    if (!out) {
      err = "cannot create output file: " + dst_full;
      status = EX_FAILED;
      break;
    }

    uint64_t file_pos = 0;
    const void *buff = NULL;
    size_t size = 0;
    la_int64_t offset = 0;
    for (;;) {
      int br = archive_read_data_block(a, &buff, &size, &offset);
      if (br == LA_EOF)
        break;
      if (br == LA_FAILED || br == LA_FATAL) {
        const char *es = archive_error_string(a);
        err = es ? es : "libarchive read error";
        status = EX_FAILED;
        break;
      }
      if (offset < 0 || (uint64_t)offset > max_bytes) {
        err = "archive entry sparse offset exceeds max_bytes limit";
        status = EX_SECURITY;
        break;
      }
      uint64_t uoff = (uint64_t)offset;
      if (uoff > file_pos) {
        uint64_t gap = uoff - file_pos;
        if (gap > max_bytes || total_written > max_bytes - gap) {
          err = "archive exceeds max_bytes limit";
          status = EX_SECURITY;
          break;
        }
        if (ratio_exceeded(st, src_size, total_written + gap)) {
          err = "archive exceeds max_ratio limit (possible zip bomb)";
          status = EX_SECURITY;
          break;
        }
        static const uint8_t zbuf[8192] = {0};
        while (gap > 0) {
          size_t chunk = gap > sizeof(zbuf) ? sizeof(zbuf) : (size_t)gap;
          if (fwrite(zbuf, 1, chunk, out) != chunk) {
            err = "write error: " + dst_full;
            status = EX_FAILED;
            break;
          }
          gap -= chunk;
          file_pos += chunk;
          total_written += chunk;
        }
        if (status != EX_OK)
          break;
      }
      if (size > max_bytes || total_written > max_bytes - (uint64_t)size) {
        err = "archive exceeds max_bytes limit";
        status = EX_SECURITY;
        break;
      }
      if (ratio_exceeded(st, src_size, total_written + (uint64_t)size)) {
        err = "archive exceeds max_ratio limit (possible zip bomb)";
        status = EX_SECURITY;
        break;
      }
      if (size > 0 && fwrite(buff, 1, size, out) != size) {
        err = "write error: " + dst_full;
        status = EX_FAILED;
        break;
      }
      total_written += (uint64_t)size;
      file_pos = uoff + (uint64_t)size;
    }

    fclose(out);
    if (status != EX_OK)
      break;
    apply_file_meta(dst_full, perm, has_mtime, mtime);
    files_written++;
  }

  archive_read_close(a);
  archive_read_free(a);

  if (status != EX_OK) {
    clear_dir_contents(dest_dir);
    return status;
  }
  out_files = files_written;
  out_bytes = total_written;
  return EX_OK;
}

/* --- Backend 2/3: CLI fallback (7z / unar) with zero shell injection --- */

static bool is_existing_regular_exec(const std::string &path) {
  if (path.empty())
    return false;
#ifdef _WIN32
  std::wstring wp = utf8_to_wide(path);
  if (wp.empty())
    return false;
  DWORD attr = GetFileAttributesW(wp.c_str());
  return attr != INVALID_FILE_ATTRIBUTES &&
         !(attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
#else
  struct stat st;
  return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
         access(path.c_str(), X_OK) == 0;
#endif
}

static std::string resolve_trusted_tool(const char *tool_name,
                                        const std::string &explicit_path) {
  if (!explicit_path.empty()) {
    return is_existing_regular_exec(explicit_path) ? explicit_path : std::string();
  }
#ifdef _WIN32
  std::string fname = std::string(tool_name) + ".exe";
  std::vector<std::string> dirs;
  wchar_t mod_buf[MAX_PATH];
  DWORD mn = GetModuleFileNameW(NULL, mod_buf, MAX_PATH);
  if (mn > 0 && mn < MAX_PATH) {
    std::string ms = wide_to_utf8(mod_buf);
    size_t sl = ms.find_last_of("\\/");
    if (sl != std::string::npos)
      dirs.push_back(ms.substr(0, sl));
  }
  const wchar_t *envs[] = {L"ProgramFiles", L"ProgramFiles(x86)"};
  for (size_t i = 0; i < 2; i++) {
    wchar_t pbuf[MAX_PATH];
    DWORD pn = GetEnvironmentVariableW(envs[i], pbuf, MAX_PATH);
    if (pn > 0 && pn < MAX_PATH) {
      std::string ps = wide_to_utf8(pbuf);
      dirs.push_back(join_os(ps, "7-Zip"));
      dirs.push_back(join_os(ps, "The Unarchiver"));
    }
  }
  for (size_t i = 0; i < dirs.size(); i++) {
    std::string cand = join_os(dirs[i], fname);
    if (is_existing_regular_exec(cand))
      return cand;
  }
  /* Also scan absolute entries of PATH (never relative or CWD). */
  const char *path_env = getenv("PATH");
  if (path_env) {
    std::string pe = path_env;
    size_t pos = 0;
    while (pos < pe.size()) {
      size_t sep = pe.find(';', pos);
      std::string dir = (sep == std::string::npos) ? pe.substr(pos)
                                                   : pe.substr(pos, sep - pos);
      pos = (sep == std::string::npos) ? pe.size() : sep + 1;
      if (dir.size() >= 3 && isalpha((unsigned char)dir[0]) && dir[1] == ':' &&
          (dir[2] == '\\' || dir[2] == '/')) {
        std::string cand = join_os(dir, fname);
        if (is_existing_regular_exec(cand))
          return cand;
      }
    }
  }
  return std::string();
#else
  std::vector<std::string> dirs;
  dirs.push_back("/usr/bin");
  dirs.push_back("/usr/local/bin");
  dirs.push_back("/bin");
  const char *path_env = getenv("PATH");
  if (path_env) {
    std::string pe = path_env;
    size_t pos = 0;
    while (pos < pe.size()) {
      size_t sep = pe.find(':', pos);
      std::string dir = (sep == std::string::npos) ? pe.substr(pos)
                                                   : pe.substr(pos, sep - pos);
      pos = (sep == std::string::npos) ? pe.size() : sep + 1;
      if (!dir.empty() && dir[0] == '/')
        dirs.push_back(dir);
    }
  }
  for (size_t i = 0; i < dirs.size(); i++) {
    std::string cand = join_os(dirs[i], tool_name);
    if (is_existing_regular_exec(cand))
      return cand;
  }
  return std::string();
#endif
}

static int run_subprocess(const std::string &exe_path,
                          const std::vector<std::string> &args) {
  if (exe_path.empty() || args.empty())
    return -1;
#ifdef _WIN32
  std::wstring wexe = utf8_to_wide(exe_path);
  if (wexe.empty())
    return -1;
  std::wstring cmdline;
  for (size_t i = 0; i < args.size(); i++) {
    if (i > 0)
      cmdline.push_back(L' ');
    std::wstring wa = utf8_to_wide(args[i]);
    bool need_quote = wa.empty() || wa.find_first_of(L" \t\n\v\"") != std::wstring::npos;
    if (!need_quote) {
      cmdline += wa;
    } else {
      cmdline.push_back(L'"');
      for (size_t j = 0; j < wa.size(); j++) {
        size_t bs = 0;
        while (j < wa.size() && wa[j] == L'\\') {
          j++;
          bs++;
        }
        if (j == wa.size()) {
          cmdline.append(bs * 2, L'\\');
          break;
        } else if (wa[j] == L'"') {
          cmdline.append(bs * 2 + 1, L'\\');
          cmdline.push_back(L'"');
        } else {
          cmdline.append(bs, L'\\');
          cmdline.push_back(wa[j]);
        }
      }
      cmdline.push_back(L'"');
    }
  }
  std::vector<wchar_t> buf(cmdline.begin(), cmdline.end());
  buf.push_back(L'\0');
  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof(si));
  memset(&pi, 0, sizeof(pi));
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  BOOL ok = CreateProcessW(wexe.c_str(), &buf[0], NULL, NULL, FALSE,
                           CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
  if (!buf.empty()) {
    volatile wchar_t *vb = &buf[0];
    for (size_t bi = 0; bi < buf.size(); bi++) vb[bi] = 0;
  }
  if (!ok) {
    return -1;
  }
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  return (int)code;
#else
  pid_t pid = fork();
  if (pid < 0)
    return -1;
  if (pid == 0) {
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      dup2(devnull, STDIN_FILENO);
      dup2(devnull, STDOUT_FILENO);
      dup2(devnull, STDERR_FILENO);
      if (devnull > 2)
        close(devnull);
    }
    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (size_t i = 0; i < args.size(); i++)
      argv.push_back(const_cast<char *>(args[i].c_str()));
    argv.push_back(NULL);
    execv(exe_path.c_str(), &argv[0]);
    _exit(127);
  }
  int wstatus = 0;
  while (waitpid(pid, &wstatus, 0) < 0) {
    if (errno != EINTR)
      return -1;
  }
  if (WIFEXITED(wstatus))
    return WEXITSTATUS(wstatus);
  return -1;
#endif
}

static ExtractStatus audit_extracted_tree(
    const ConvertState &st, const std::string &root_dir,
    const std::string &cur_dir, const std::string &cur_rel, uint64_t src_size,
    uint64_t max_files, uint64_t max_bytes, uint64_t &entries_seen,
    uint64_t &files_count, uint64_t &total_bytes, std::string &err) {
#ifdef _WIN32
  std::wstring pat = utf8_to_wide(join_os(cur_dir, "*"));
  if (pat.empty())
    return EX_OK;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pat.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE)
    return EX_OK;
  ExtractStatus status = EX_OK;
  do {
    std::wstring wname(fd.cFileName);
    if (wname == L"." || wname == L"..")
      continue;
    std::string name = wide_to_utf8(wname);
    std::string child_fs = join_os(cur_dir, name);
    std::string child_rel = cur_rel.empty() ? name : (cur_rel + "/" + name);
    entries_seen++;
    if (entries_seen > max_files) {
      err = "archive exceeds max_files limit";
      status = EX_SECURITY;
      break;
    }
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
      std::wstring wc = utf8_to_wide(child_fs);
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        RemoveDirectoryW(wc.c_str());
      else
        DeleteFileW(wc.c_str());
      if (!st.allow_symlinks)
        continue;
      err = "unsafe reparse point extracted: " + child_rel;
      status = EX_SECURITY;
      break;
    }
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      status = audit_extracted_tree(st, root_dir, child_fs, child_rel, src_size,
                                    max_files, max_bytes, entries_seen,
                                    files_count, total_bytes, err);
      if (status != EX_OK)
        break;
    } else {
      uint64_t fsz = ((uint64_t)fd.nFileSizeHigh << 32) |
                     (uint64_t)fd.nFileSizeLow;
      if (fsz > max_bytes || total_bytes > max_bytes - fsz) {
        err = "archive exceeds max_bytes limit";
        status = EX_SECURITY;
        break;
      }
      total_bytes += fsz;
      if (ratio_exceeded(st, src_size, total_bytes)) {
        err = "archive exceeds max_ratio limit (possible zip bomb)";
        status = EX_SECURITY;
        break;
      }
      files_count++;
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return status;
#else
  DIR *d = opendir(cur_dir.c_str());
  if (!d)
    return EX_OK;
  ExtractStatus status = EX_OK;
  struct dirent *e;
  while ((e = readdir(d)) != NULL) {
    if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
      continue;
    std::string child_fs = join_os(cur_dir, e->d_name);
    std::string child_rel =
        cur_rel.empty() ? std::string(e->d_name) : (cur_rel + "/" + e->d_name);
    struct stat sb;
    if (lstat(child_fs.c_str(), &sb) != 0)
      continue;
    entries_seen++;
    if (entries_seen > max_files) {
      err = "archive exceeds max_files limit";
      status = EX_SECURITY;
      break;
    }
    if (S_ISLNK(sb.st_mode)) {
      char target[PATH_MAX];
      ssize_t tlen = readlink(child_fs.c_str(), target, sizeof(target) - 1);
      if (tlen < 0) {
        unlink(child_fs.c_str());
        continue;
      }
      target[tlen] = '\0';
      if (symlink_target_escapes(child_rel, target)) {
        err = std::string("symlink escapes extraction root: ") + child_rel +
              " -> " + target;
        status = EX_SECURITY;
        break;
      }
      if (!st.allow_symlinks) {
        unlink(child_fs.c_str());
        continue;
      }
      files_count++;
    } else if (S_ISDIR(sb.st_mode)) {
      status = audit_extracted_tree(st, root_dir, child_fs, child_rel, src_size,
                                    max_files, max_bytes, entries_seen,
                                    files_count, total_bytes, err);
      if (status != EX_OK)
        break;
    } else if (S_ISREG(sb.st_mode)) {
      uint64_t fsz = (uint64_t)sb.st_size;
      if (fsz > max_bytes || total_bytes > max_bytes - fsz) {
        err = "archive exceeds max_bytes limit";
        status = EX_SECURITY;
        break;
      }
      total_bytes += fsz;
      if (ratio_exceeded(st, src_size, total_bytes)) {
        err = "archive exceeds max_ratio limit (possible zip bomb)";
        status = EX_SECURITY;
        break;
      }
      files_count++;
    } else {
      unlink(child_fs.c_str());
    }
  }
  closedir(d);
  return status;
#endif
}

static ExtractStatus extract_via_7z(const ConvertState &st,
                                    const std::string &src_path,
                                    uint64_t src_size,
                                    const std::string &dest_dir,
                                    uint64_t max_files, uint64_t max_bytes,
                                    uint64_t &out_files, uint64_t &out_bytes,
                                    std::string &err) {
  out_files = 0;
  out_bytes = 0;
  std::string exe_path = resolve_trusted_tool("7z", st.sevenzip_path);
  if (exe_path.empty()) {
    err = "7z executable not found in trusted system directories";
    return EX_FAILED;
  }
  std::vector<std::string> args;
  args.push_back(exe_path);
  args.push_back("x");
  args.push_back("-y");
  args.push_back("-bd");
  args.push_back(std::string("-p") + st.password);
  args.push_back(std::string("-o") + dest_dir);
  args.push_back("--");
  args.push_back(src_path);
  int rc = run_subprocess(exe_path, args);
  for (size_t ai = 0; ai < args.size(); ai++) {
    if (!args[ai].empty()) {
      volatile char *p = (volatile char *)&args[ai][0];
      for (size_t j = 0; j < args[ai].size(); j++) p[j] = 0;
    }
  }
  if (rc != 0) {
    clear_dir_contents(dest_dir);
    err = (rc == 127 || rc < 0) ? "7z executable not found"
                                : "7z extraction failed";
    return EX_FAILED;
  }
  uint64_t entries_seen = 0;
  ExtractStatus aud = audit_extracted_tree(
      st, dest_dir, dest_dir, "", src_size, max_files, max_bytes, entries_seen,
      out_files, out_bytes, err);
  if (aud != EX_OK) {
    clear_dir_contents(dest_dir);
    return aud;
  }
  return EX_OK;
}

static ExtractStatus extract_via_unar(const ConvertState &st,
                                      const std::string &src_path,
                                      uint64_t src_size,
                                      const std::string &dest_dir,
                                      uint64_t max_files, uint64_t max_bytes,
                                      uint64_t &out_files, uint64_t &out_bytes,
                                      std::string &err) {
  out_files = 0;
  out_bytes = 0;
  std::string exe_path = resolve_trusted_tool("unar", st.unar_path);
  if (exe_path.empty()) {
    err = "unar executable not found in trusted system directories";
    return EX_FAILED;
  }
  std::vector<std::string> args;
  args.push_back(exe_path);
  args.push_back("-quiet");
  args.push_back("-force-overwrite");
  args.push_back("-no-directory");
  args.push_back("-output-directory");
  args.push_back(dest_dir);
  if (!st.password.empty()) {
    args.push_back("-password");
    args.push_back(st.password);
  }
  args.push_back("--");
  args.push_back(src_path);
  int rc = run_subprocess(exe_path, args);
  for (size_t ai = 0; ai < args.size(); ai++) {
    if (!args[ai].empty()) {
      volatile char *p = (volatile char *)&args[ai][0];
      for (size_t j = 0; j < args[ai].size(); j++) p[j] = 0;
    }
  }
  if (rc != 0) {
    clear_dir_contents(dest_dir);
    err = (rc == 127 || rc < 0) ? "unar executable not found"
                                : "unar extraction failed";
    return EX_FAILED;
  }
  uint64_t entries_seen = 0;
  ExtractStatus aud = audit_extracted_tree(
      st, dest_dir, dest_dir, "", src_size, max_files, max_bytes, entries_seen,
      out_files, out_bytes, err);
  if (aud != EX_OK) {
    clear_dir_contents(dest_dir);
    return aud;
  }
  return EX_OK;
}

static const char *kConvertHelp =
    "Convert external archive containers (.zip, .7z, .tar.*, .rar, .iso, .cab, ...)\n"
    "into standalone .arc archives in one step (static libarchive + 7z/unar fallback).\n"
    "\n"
    "Example:\n"
    "  arc a --fpm=convert out.arc input.7z -m5\n"
    "  arc a --fpm=convert:keep_root=1,backend=auto out.arc a.zip b.tar.gz\n"
    "\n"
    "Options (--fpm=convert:<k=v,...>):\n"
    "  backend=auto|libarchive|7z|unar  Extraction backend (default: auto)\n"
    "  max_files=<n>                    Max extracted entries (default: 100000)\n"
    "  max_bytes=<sz>                   Max extracted bytes (default: 16g)\n"
    "  max_ratio=<n>                    Zip-bomb ratio guard (default: 200)\n"
    "  symlinks=skip|allow              Symlink policy (default: skip)\n"
    "  password=<str>                   Optional archive password\n"
    "  keep_root=0|1                    Wrap entries under <stem>/ (default: 0)\n"
    "  exts=<.e1|.e2>                   Extra container extensions\n"
    "  soft=0|1                         Warn & skip on backend error (security aborts)\n"
    "  verbose=0|1                      Log each converted archive";

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK cb,
                                          void *instance) {
  if (!cb)
    return FPM_ERROR_INVALID_PARAM;
  switch (operation) {
  case FPM_INIT: {
    cb(instance, FPM_CB_SET_ID, (void *)"convert", 0);
    cb(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    cb(instance, FPM_CB_SET_DESC,
       (void *)"Convert external archives (.zip/.7z/.tar.*/.rar) via libarchive or 7z/unar",
       0);
    cb(instance, FPM_CB_SET_HELP, (void *)kConvertHelp, 0);
    cb(instance, FPM_CB_SET_CAPS, NULL,
       (int64_t)(FPM_CAP_HOOK | FPM_CAP_CONTAINER));

    ConvertState st;
    std::string param_str, err;
    if (!get_param_str_checked(cb, instance, param_str, err) ||
        !parse_options(param_str, st, err)) {
      st.wipe_secrets();
      host_log(cb, instance, FPM_LOG_ERROR, err);
      return FPM_ERROR_INVALID_PARAM;
    }
    if (st.soft_fail)
      cb(instance, FPM_CB_SET_SOFT_FAIL, NULL, 1);
    states()[instance] = st;
    return FPM_OK;
  }

  case FPM_DONE:
    if (g_states) {
      std::map<void *, ConvertState>::iterator it = g_states->find(instance);
      if (it != g_states->end()) {
        it->second.wipe_secrets();
        g_states->erase(it);
      }
      if (g_states->empty()) {
        delete g_states;
        g_states = NULL;
      }
    }
    return FPM_OK;

  case FPM_ARCHIVE_BEGIN:
    return FPM_OK;

  case FPM_ENTRY:
    return FPM_OK;

  case FPM_CONTAINER_EXTRACT: {
    if (!g_states || g_states->find(instance) == g_states->end())
      return FPM_ERROR_INVALID_PARAM;
    ConvertState &st = (*g_states)[instance];
    const void *raw = NULL;
    int sz = cb(instance, FPM_CB_GET_EVENT_DATA, &raw, 0);
    if (sz < (int)sizeof(FpmContainerRequest) || !raw)
      return FPM_ERROR_INVALID_PARAM;
    FpmContainerRequest *req =
        const_cast<FpmContainerRequest *>((const FpmContainerRequest *)raw);
    if (!req->src_path || !*req->src_path)
      return FPM_ACTION_SKIP;

    std::string src(req->src_path);
    if (req->flags & FPM_CONTAINER_FLAG_PROBE) {
      return is_container_candidate(src, st) ? FPM_OK : FPM_ACTION_SKIP;
    }
    if (!req->dest_dir || !*req->dest_dir)
      return FPM_ERROR_INVALID_PARAM;

    uint64_t src_size = 0;
    if (!get_file_size_u64(src, src_size))
      return FPM_ACTION_SKIP;

    uint64_t max_files = req->max_files > 0 ? req->max_files : st.max_files;
    uint64_t max_bytes = req->max_bytes > 0 ? req->max_bytes : st.max_bytes;
    std::string dest(req->dest_dir);

    uint64_t out_files = 0, out_bytes = 0;
    std::string err;
    const char *used_backend = NULL;
    ExtractStatus status = EX_FAILED;

    if (st.backend == BACKEND_LIBARCHIVE || st.backend == BACKEND_AUTO) {
      status = extract_via_libarchive(cb, instance, st, src, src_size, dest,
                                      max_files, max_bytes, out_files,
                                      out_bytes, err);
      if (status == EX_OK)
        used_backend = "libarchive";
    }
    if (status == EX_FAILED &&
        (st.backend == BACKEND_7Z || st.backend == BACKEND_AUTO)) {
      std::string err7;
      status = extract_via_7z(st, src, src_size, dest, max_files, max_bytes,
                              out_files, out_bytes, err7);
      if (status == EX_OK)
        used_backend = "7z";
      else if (err.empty() || st.backend == BACKEND_7Z)
        err = err7;
      else
        err += "; " + err7;
    }
    if (status == EX_FAILED &&
        (st.backend == BACKEND_UNAR || st.backend == BACKEND_AUTO)) {
      std::string erru;
      status = extract_via_unar(st, src, src_size, dest, max_files, max_bytes,
                                out_files, out_bytes, erru);
      if (status == EX_OK)
        used_backend = "unar";
      else if (err.empty() || st.backend == BACKEND_UNAR)
        err = erru;
      else
        err += "; " + erru;
    }

    if (status == EX_SECURITY) {
      host_log(cb, instance, FPM_LOG_ERROR,
               "blocked unsafe container '" + src + "': " + err);
      return FPM_ACTION_ABORT;
    }
    if (status != EX_OK) {
      if (st.soft_fail) {
        host_log(cb, instance, FPM_LOG_WARN,
                 "skipping container '" + src + "': " + err);
        return FPM_ACTION_SKIP;
      }
      host_log(cb, instance, FPM_LOG_ERROR,
               "failed to extract container '" + src + "': " + err);
      return FPM_ACTION_ABORT;
    }

    req->out_file_count = out_files;
    req->out_total_bytes = out_bytes;
    if (st.keep_root)
      req->out_flags |= FPM_CONTAINER_FLAG_KEEP_ROOT;

    st.converted_archives++;
    st.extracted_files += out_files;
    st.extracted_bytes += out_bytes;

    if (st.verbose) {
      char buf[256];
      snprintf(buf, sizeof(buf),
               "converted '%s' -> %llu file(s), %llu bytes (via %s)",
               src.c_str(), (unsigned long long)out_files,
               (unsigned long long)out_bytes,
               used_backend ? used_backend : "unknown");
      host_log(cb, instance, FPM_LOG_INFO, buf);
    }
    return FPM_OK;
  }

  case FPM_ARCHIVE_END: {
    if (g_states && g_states->find(instance) != g_states->end()) {
      ConvertState &st = (*g_states)[instance];
      if (st.converted_archives > 0) {
        char buf[256];
        snprintf(buf, sizeof(buf),
                 "converted %llu container(s): %llu file(s), %llu bytes total",
                 (unsigned long long)st.converted_archives,
                 (unsigned long long)st.extracted_files,
                 (unsigned long long)st.extracted_bytes);
        host_log(cb, instance, FPM_LOG_INFO, buf);
      }
      st.reset_stats();
    }
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}
