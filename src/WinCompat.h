#ifndef FREEARC_WINCOMPAT_H
#define FREEARC_WINCOMPAT_H

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#include <direct.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <wchar.h>
#include <string>
#include <vector>

/* POSIX mode bit fallbacks for Windows */
#ifndef S_IFMT
#define S_IFMT   0170000
#endif
#ifndef S_IFLNK
#define S_IFLNK  0120000
#endif
#ifndef S_IFSOCK
#define S_IFSOCK 0140000
#endif

#ifndef S_ISLNK
#define S_ISLNK(m)  (((m) & S_IFMT) == S_IFLNK)
#endif
#ifndef S_ISSOCK
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
#endif

#ifndef S_ISUID
#define S_ISUID 04000
#endif
#ifndef S_ISGID
#define S_ISGID 02000
#endif
#ifndef S_ISVTX
#define S_ISVTX 01000
#endif

#ifndef S_IRUSR
#define S_IRUSR 0400
#define S_IWUSR 0200
#define S_IXUSR 0100
#endif
#ifndef S_IRGRP
#define S_IRGRP 0040
#define S_IWGRP 0020
#define S_IXGRP 0010
#endif
#ifndef S_IROTH
#define S_IROTH 0004
#define S_IWOTH 0002
#define S_IXOTH 0001
#endif

static inline std::wstring win_utf8_to_wide(const char *s) {
  if (!s || !*s)
    return std::wstring();
  int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
  UINT cp = CP_UTF8;
  DWORD flags = MB_ERR_INVALID_CHARS;
  if (len <= 0) {
    cp = CP_ACP;
    flags = 0;
    len = MultiByteToWideChar(CP_ACP, 0, s, -1, NULL, 0);
    if (len <= 0)
      return std::wstring();
  }
  std::wstring w((size_t)len, L'\0');
  int written = MultiByteToWideChar(cp, flags, s, -1, &w[0], len);
  if (written <= 0)
    return std::wstring();
  w.resize((size_t)written - 1);
  return w;
}

static inline std::string win_wide_to_utf8(const wchar_t *w) {
  if (!w || !*w)
    return std::string();
  int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
  if (len <= 0)
    return std::string();
  std::string s((size_t)len, '\0');
  int written = WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], len, NULL, NULL);
  if (written <= 0)
    return std::string();
  s.resize((size_t)written - 1);
  return s;
}

static inline FILE *win_fopen_utf8(const char *path, const char *mode) {
  std::wstring wp = win_utf8_to_wide(path);
  std::wstring wm = win_utf8_to_wide(mode);
  if (wp.empty() || wm.empty())
    return NULL;
  return _wfopen(wp.c_str(), wm.c_str());
}

static inline int win_rename_utf8(const char *oldp, const char *newp) {
  std::wstring wo = win_utf8_to_wide(oldp);
  std::wstring wn = win_utf8_to_wide(newp);
  if (wo.empty() || wn.empty()) {
    errno = ENOENT;
    return -1;
  }
  return _wrename(wo.c_str(), wn.c_str());
}

#ifndef FREEARC_LIBRARY
static inline void win_init_utf8_argv(int &argc, char **&argv) {
  int wargc = 0;
  LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
  if (!wargv || wargc <= 0) {
    if (wargv) LocalFree(wargv);
    return;
  }

  static std::vector<std::string> utf8_storage;
  static std::vector<char *> utf8_ptrs;
  utf8_storage.resize((size_t)wargc);
  utf8_ptrs.resize((size_t)wargc + 1);
  for (int i = 0; i < wargc; i++) {
    utf8_storage[(size_t)i] = win_wide_to_utf8(wargv[i]);
    utf8_ptrs[(size_t)i] = (char *)utf8_storage[(size_t)i].c_str();
  }
  utf8_ptrs[(size_t)wargc] = NULL;
  LocalFree(wargv);

  argc = wargc;
  argv = &utf8_ptrs[0];
}

// Switch console I/O to UTF-8 for CLI lifetime and restore original codepages on exit.
struct WinUtf8CliGuard {
  UINT orig_out_cp;
  UINT orig_in_cp;
  bool changed_out;
  bool changed_in;

  WinUtf8CliGuard(int &argc, char **&argv)
      : orig_out_cp(GetConsoleOutputCP()), orig_in_cp(GetConsoleCP()),
        changed_out(false), changed_in(false) {
    if (orig_out_cp != 0 && orig_out_cp != CP_UTF8) {
      SetConsoleOutputCP(CP_UTF8);
      changed_out = true;
    } else if (orig_out_cp == 0) {
      SetConsoleOutputCP(CP_UTF8);
    }
    if (orig_in_cp != 0 && orig_in_cp != CP_UTF8) {
      SetConsoleCP(CP_UTF8);
      changed_in = true;
    } else if (orig_in_cp == 0) {
      SetConsoleCP(CP_UTF8);
    }
    win_init_utf8_argv(argc, argv);
  }

  ~WinUtf8CliGuard() {
    if (changed_out)
      SetConsoleOutputCP(orig_out_cp);
    if (changed_in)
      SetConsoleCP(orig_in_cp);
  }
};
#endif /* !FREEARC_LIBRARY */

// POSIX CRT UTF-8 wrappers opted in only by CLI translation units (keeps unarc.dll headers clean).
#ifdef FREEARC_WIN_POSIX_UTF8
#include <dirent.h>
#include <errno.h>

template <typename StatT>
static inline int win_stat_utf8(const char *path, StatT *st) {
  std::wstring wp = win_utf8_to_wide(path);
  if (wp.empty()) {
    errno = ENOENT;
    return -1;
  }
  struct _stat64 st64;
  int rc = _wstat64(wp.c_str(), &st64);
  if (rc == 0 && st) {
    memset(st, 0, sizeof(*st));
    st->st_dev   = st64.st_dev;
    st->st_ino   = st64.st_ino;
    st->st_mode  = st64.st_mode;
    st->st_nlink = st64.st_nlink;
    st->st_uid   = st64.st_uid;
    st->st_gid   = st64.st_gid;
    st->st_rdev  = st64.st_rdev;
    st->st_size  = st64.st_size;
    st->st_atime = st64.st_atime;
    st->st_mtime = st64.st_mtime;
    st->st_ctime = st64.st_ctime;
  }
  return rc;
}

static inline int win_mkdir_utf8(const char *path) {
  std::wstring wp = win_utf8_to_wide(path);
  if (wp.empty()) { errno = ENOENT; return -1; }
  return _wmkdir(wp.c_str());
}

static inline int win_rmdir_utf8(const char *path) {
  std::wstring wp = win_utf8_to_wide(path);
  if (wp.empty()) { errno = ENOENT; return -1; }
  return _wrmdir(wp.c_str());
}

static inline int win_unlink_utf8(const char *path) {
  std::wstring wp = win_utf8_to_wide(path);
  if (wp.empty()) { errno = ENOENT; return -1; }
  return _wunlink(wp.c_str());
}

static inline int win_access_utf8(const char *path, int mode) {
  std::wstring wp = win_utf8_to_wide(path);
  if (wp.empty()) { errno = ENOENT; return -1; }
  return _waccess(wp.c_str(), mode);
}

static inline int win_chmod_utf8(const char *path, int pmode) {
  std::wstring wp = win_utf8_to_wide(path);
  if (wp.empty()) { errno = ENOENT; return -1; }
  return _wchmod(wp.c_str(), pmode);
}

struct win_dirent_utf8 {
  char d_name[MAX_PATH * 4];
};

struct WIN_DIR_UTF8 {
  _WDIR *wd;
  struct win_dirent_utf8 ent;
};

static inline WIN_DIR_UTF8 *win_opendir_utf8(const char *path) {
  std::wstring wp = win_utf8_to_wide(path);
  if (wp.empty())
    return NULL;
  _WDIR *wd = _wopendir(wp.c_str());
  if (!wd)
    return NULL;
  WIN_DIR_UTF8 *d = new WIN_DIR_UTF8();
  d->wd = wd;
  d->ent.d_name[0] = '\0';
  return d;
}

static inline struct win_dirent_utf8 *win_readdir_utf8(WIN_DIR_UTF8 *d) {
  if (!d || !d->wd)
    return NULL;
  struct _wdirent *we = _wreaddir(d->wd);
  if (!we)
    return NULL;
  std::string u8 = win_wide_to_utf8(we->d_name);
  snprintf(d->ent.d_name, sizeof(d->ent.d_name), "%s", u8.c_str());
  return &d->ent;
}

static inline int win_closedir_utf8(WIN_DIR_UTF8 *d) {
  if (!d)
    return -1;
  int rc = d->wd ? _wclosedir(d->wd) : 0;
  delete d;
  return rc;
}

#define fopen(p, m)      win_fopen_utf8((p), (m))
#define lstat(p, st)     win_stat_utf8((p), (st))
#define mkdir(p)         win_mkdir_utf8((p))
#define rmdir(p)         win_rmdir_utf8((p))
#define unlink(p)        win_unlink_utf8((p))
#define access(p, m)     win_access_utf8((p), (m))
#define chmod(p, m)      win_chmod_utf8((p), (m))

#define DIR              WIN_DIR_UTF8
#define dirent           win_dirent_utf8
#define opendir(p)       win_opendir_utf8((p))
#define readdir(d)       win_readdir_utf8((d))
#define closedir(d)      win_closedir_utf8((d))
#else
/* lstat alias when Win32 POSIX UTF-8 wrapper is not opted in */
#define lstat(path, st) stat(path, st)
#endif /* FREEARC_WIN_POSIX_UTF8 */

#endif /* _WIN32 */

#endif /* FREEARC_WINCOMPAT_H */
