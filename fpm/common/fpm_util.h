/*
 * fpm_util.h - Shared hardening & atomic I/O helpers for FreeArc-c FPM plugins
 *
 * Pure inline C++ helpers (no static C++ destructors; safe under dlopen/atexit).
 * Provides:
 *   - Atomic non-predictable temp file creation + fsync + replace (AtomicFile, write_all_atomic)
 *   - Checked FPM_CB_GET_PARAMSTR reader (rejects silent truncation)
 *   - Strict bool / uint64 / finite double parsers
 *   - Strict RFC 8259 JSON string escaping with UTF-8 validation
 */
#ifndef FREEARC_FPM_COMMON_UTIL_H
#define FREEARC_FPM_COMMON_UTIL_H

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "../fpm.h"

namespace fpm_util {

static inline void secure_zero(void *ptr, size_t len) {
  volatile unsigned char *p = (volatile unsigned char *)ptr;
  while (len--)
    *p++ = 0;
}

#ifdef _WIN32
static inline std::wstring utf8_to_wide(const std::string &path) {
  if (path.empty())
    return std::wstring();
  int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, NULL, 0);
  if (wlen <= 1)
    return std::wstring();
  std::wstring out((size_t)(wlen - 1), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &out[0], wlen);
  return out;
}
#endif

static inline FILE *open_utf8(const std::string &path, const char *mode) {
  if (path.empty() || !mode)
    return NULL;
#ifdef _WIN32
  std::wstring wp = utf8_to_wide(path);
  std::wstring wm = utf8_to_wide(mode);
  if (wp.empty() || wm.empty())
    return NULL;
  return _wfopen(wp.c_str(), wm.c_str());
#else
  return fopen(path.c_str(), mode);
#endif
}

static inline void remove_utf8(const std::string &path) {
  if (path.empty())
    return;
#ifdef _WIN32
  std::wstring wp = utf8_to_wide(path);
  if (!wp.empty())
    DeleteFileW(wp.c_str());
#else
  unlink(path.c_str());
#endif
}

static inline bool file_exists_utf8(const std::string &path) {
  if (path.empty())
    return false;
#ifdef _WIN32
  std::wstring wp = utf8_to_wide(path);
  if (wp.empty())
    return false;
  DWORD attr = GetFileAttributesW(wp.c_str());
  return attr != INVALID_FILE_ATTRIBUTES &&
         !(attr & FILE_ATTRIBUTE_DIRECTORY);
#else
  struct stat st;
  return lstat(path.c_str(), &st) == 0 && !S_ISDIR(st.st_mode);
#endif
}

class AtomicFile {
public:
  AtomicFile() : fp_(NULL) {}
  ~AtomicFile() { abort(); }

  FILE *fp() const { return fp_; }
  const std::string &temp_path() const { return tmp_; }

  bool open_temp(const std::string &dst, bool secret_mode = false) {
    abort();
    if (dst.empty())
      return false;
    dst_ = dst;
#ifdef _WIN32
    static volatile LONG g_seq = 0L;
    std::wstring wdst = utf8_to_wide(dst_);
    if (wdst.empty())
      return false;
    for (int attempt = 0; attempt < 32; attempt++) {
      long seq = InterlockedIncrement(&g_seq);
      char uniq[64];
      snprintf(uniq, sizeof(uniq), ".tmp.%lu.%llu.%ld",
               (unsigned long)GetCurrentProcessId(),
               (unsigned long long)GetTickCount64(), seq);
      tmp_ = dst_ + uniq;
      std::wstring wtmp = utf8_to_wide(tmp_);
      if (wtmp.empty()) {
        tmp_.clear();
        return false;
      }
      HANDLE h = CreateFileW(wtmp.c_str(), GENERIC_WRITE, 0, NULL, CREATE_NEW,
                             FILE_ATTRIBUTE_NORMAL, NULL);
      if (h == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_FILE_EXISTS ||
            GetLastError() == ERROR_ALREADY_EXISTS)
          continue;
        tmp_.clear();
        return false;
      }
      int fd = _open_osfhandle((intptr_t)h, _O_WRONLY | _O_BINARY);
      if (fd < 0) {
        CloseHandle(h);
        DeleteFileW(wtmp.c_str());
        tmp_.clear();
        return false;
      }
      fp_ = _fdopen(fd, "wb");
      if (!fp_) {
        _close(fd);
        DeleteFileW(wtmp.c_str());
        tmp_.clear();
        return false;
      }
      (void)secret_mode;
      return true;
    }
    tmp_.clear();
    return false;
#else
    std::string tmpl_str = dst_ + ".tmp.XXXXXX";
    std::vector<char> tmpl(tmpl_str.begin(), tmpl_str.end());
    tmpl.push_back('\0');
    int fd = mkstemp(&tmpl[0]);
    if (fd < 0)
      return false;
    tmp_.assign(&tmpl[0]);
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    (void)fchmod(fd, secret_mode ? 0600 : 0644);
    fp_ = fdopen(fd, "wb");
    if (!fp_) {
      close(fd);
      unlink(tmp_.c_str());
      tmp_.clear();
      return false;
    }
    return true;
#endif
  }

  bool commit() {
    if (!fp_)
      return false;
    bool ok = (ferror(fp_) == 0);
    if (ok && fflush(fp_) != 0)
      ok = false;
#ifdef _WIN32
    if (ok && _commit(_fileno(fp_)) != 0)
      ok = false;
    if (fclose(fp_) != 0)
      ok = false;
    fp_ = NULL;
    std::wstring wtmp = utf8_to_wide(tmp_);
    std::wstring wdst = utf8_to_wide(dst_);
    if (!ok || wtmp.empty() || wdst.empty()) {
      remove_utf8(tmp_);
      tmp_.clear();
      dst_.clear();
      return false;
    }
    DWORD attr = GetFileAttributesW(wdst.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES &&
        (attr & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
      DeleteFileW(wtmp.c_str());
      tmp_.clear();
      dst_.clear();
      return false;
    }
    if (!MoveFileExW(wtmp.c_str(), wdst.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      DeleteFileW(wtmp.c_str());
      tmp_.clear();
      dst_.clear();
      return false;
    }
#else
    if (ok && fsync(fileno(fp_)) != 0)
      ok = false;
    if (fclose(fp_) != 0)
      ok = false;
    fp_ = NULL;
    if (!ok) {
      unlink(tmp_.c_str());
      tmp_.clear();
      dst_.clear();
      return false;
    }
    struct stat st;
    if (lstat(dst_.c_str(), &st) == 0 &&
        (S_ISLNK(st.st_mode) || S_ISDIR(st.st_mode))) {
      unlink(tmp_.c_str());
      tmp_.clear();
      dst_.clear();
      return false;
    }
    if (rename(tmp_.c_str(), dst_.c_str()) != 0) {
      unlink(tmp_.c_str());
      tmp_.clear();
      dst_.clear();
      return false;
    }
#endif
    tmp_.clear();
    dst_.clear();
    return true;
  }

  void abort() {
    if (fp_) {
      fclose(fp_);
      fp_ = NULL;
    }
    if (!tmp_.empty()) {
      remove_utf8(tmp_);
      tmp_.clear();
    }
    dst_.clear();
  }

private:
  AtomicFile(const AtomicFile &);
  AtomicFile &operator=(const AtomicFile &);
  FILE *fp_;
  std::string dst_;
  std::string tmp_;
};

static inline bool write_all_atomic(const std::string &dst, const char *data,
                                    size_t len, bool secret_mode = false) {
  AtomicFile af;
  if (!af.open_temp(dst, secret_mode))
    return false;
  if (len > 0 && fwrite(data, 1, len, af.fp()) != len) {
    af.abort();
    return false;
  }
  return af.commit();
}

static inline bool write_all_atomic(const std::string &dst,
                                    const std::string &data,
                                    bool secret_mode = false) {
  return write_all_atomic(dst, data.data(), data.size(), secret_mode);
}

static inline bool get_param_str(FPM_CALLBACK cb, void *instance,
                                 size_t max_bytes, std::string &out,
                                 std::string &err) {
  out.clear();
  if (!cb || max_bytes < 2) {
    err = "internal callback/buffer error";
    return false;
  }
  std::vector<char> buf(max_bytes, '\0');
  int n = cb(instance, FPM_CB_GET_PARAMSTR, &buf[0], (int64_t)buf.size());
  if (n < 0 || (size_t)n >= buf.size()) {
    err = "option string exceeds maximum supported length";
    return false;
  }
  if (n > 0)
    out.assign(&buf[0], (size_t)n);
  secure_zero(&buf[0], buf.size());
  return true;
}

static inline bool parse_strict_bool(const std::string &v, bool &out) {
  std::string lv;
  lv.reserve(v.size());
  for (size_t i = 0; i < v.size(); i++)
    lv.push_back((char)tolower((unsigned char)v[i]));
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

static inline bool parse_strict_u64(const std::string &v, uint64_t &out) {
  if (v.empty())
    return false;
  for (size_t i = 0; i < v.size(); i++) {
    if (v[i] < '0' || v[i] > '9')
      return false;
  }
  errno = 0;
  char *end = NULL;
  unsigned long long val = strtoull(v.c_str(), &end, 10);
  if (errno == ERANGE || !end || *end != '\0')
    return false;
  out = (uint64_t)val;
  return true;
}

static inline bool parse_strict_f64(const std::string &v, double &out) {
  if (v.empty() || isspace((unsigned char)v[0]))
    return false;
  errno = 0;
  char *end = NULL;
  double val = strtod(v.c_str(), &end);
  if (errno == ERANGE || !end || *end != '\0' || !isfinite(val))
    return false;
  out = val;
  return true;
}

/* Strict RFC 8259 UTF-8 JSON escaper: preserves valid UTF-8 sequences and
 * escapes invalid high bytes as \u00XX so output is always valid JSON. */
static inline void append_json_str(std::string &out, const char *s) {
  out.push_back('"');
  const unsigned char *p = (const unsigned char *)(s ? s : "");
  while (*p) {
    unsigned char c = *p;
    switch (c) {
    case '"':
      out += "\\\"";
      p++;
      break;
    case '\\':
      out += "\\\\";
      p++;
      break;
    case '\b':
      out += "\\b";
      p++;
      break;
    case '\f':
      out += "\\f";
      p++;
      break;
    case '\n':
      out += "\\n";
      p++;
      break;
    case '\r':
      out += "\\r";
      p++;
      break;
    case '\t':
      out += "\\t";
      p++;
      break;
    default:
      if (c < 0x20) {
        char esc[8];
        snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
        out += esc;
        p++;
      } else if (c < 0x80) {
        out.push_back((char)c);
        p++;
      } else if ((c & 0xE0) == 0xC0 && c >= 0xC2 && (p[1] & 0xC0) == 0x80) {
        out.push_back((char)p[0]);
        out.push_back((char)p[1]);
        p += 2;
      } else if ((c & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 &&
                 (p[2] & 0xC0) == 0x80) {
        uint32_t cp = ((uint32_t)(c & 0x0F) << 12) |
                      ((uint32_t)(p[1] & 0x3F) << 6) |
                      (uint32_t)(p[2] & 0x3F);
        if (cp >= 0x800 && !(cp >= 0xD800 && cp <= 0xDFFF)) {
          out.push_back((char)p[0]);
          out.push_back((char)p[1]);
          out.push_back((char)p[2]);
          p += 3;
        } else {
          char esc[8];
          snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
          out += esc;
          p++;
        }
      } else if ((c & 0xF8) == 0xF0 && c <= 0xF4 && (p[1] & 0xC0) == 0x80 &&
                 (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
        uint32_t cp = ((uint32_t)(c & 0x07) << 18) |
                      ((uint32_t)(p[1] & 0x3F) << 12) |
                      ((uint32_t)(p[2] & 0x3F) << 6) |
                      (uint32_t)(p[3] & 0x3F);
        if (cp >= 0x10000 && cp <= 0x10FFFF) {
          out.push_back((char)p[0]);
          out.push_back((char)p[1]);
          out.push_back((char)p[2]);
          out.push_back((char)p[3]);
          p += 4;
        } else {
          char esc[8];
          snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
          out += esc;
          p++;
        }
      } else {
        char esc[8];
        snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
        out += esc;
        p++;
      }
      break;
    }
  }
  out.push_back('"');
}

static inline void write_json_str(FILE *fp, const char *s) {
  std::string tmp;
  append_json_str(tmp, s);
  if (fp)
    fwrite(tmp.data(), 1, tmp.size(), fp);
}

} /* namespace fpm_util */

#endif /* FREEARC_FPM_COMMON_UTIL_H */

