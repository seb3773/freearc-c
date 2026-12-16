#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#ifdef FREEARC_WIN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#endif

#include "C_CLS.h"
#include "../_CLS/cls.h"

#ifdef FREEARC_WIN
struct ClsLock {
  static volatile LONG cs_init;
  static CRITICAL_SECTION cs;
  static void ensure() {
    if (InterlockedCompareExchange(&cs_init, 0, 0) != 2) {
      if (InterlockedCompareExchange(&cs_init, 1, 0) == 0) {
        InitializeCriticalSection(&cs);
        InterlockedExchange(&cs_init, 2);
      } else {
        while (InterlockedCompareExchange(&cs_init, 0, 0) != 2)
          Sleep(0);
      }
    }
  }
  ClsLock() {
    ensure();
    EnterCriticalSection(&cs);
  }
  ~ClsLock() { LeaveCriticalSection(&cs); }
};
volatile LONG ClsLock::cs_init = 0;
CRITICAL_SECTION ClsLock::cs;
#else
struct ClsLock {
  static pthread_mutex_t mtx;
  ClsLock() { pthread_mutex_lock(&mtx); }
  ~ClsLock() { pthread_mutex_unlock(&mtx); }
};
pthread_mutex_t ClsLock::mtx = PTHREAD_MUTEX_INITIALIZER;
#endif

struct ClsPluginInfo {
  char name[128];
  char id[256];
  char version[64];
  bool thread_safe;
  CLS_MAIN *main_fn;
  std::string path;
#ifdef FREEARC_WIN
  HMODULE handle;
  CRITICAL_SECTION call_cs;
#else
  void *handle;
  pthread_mutex_t call_mtx;
#endif
  ClsPluginInfo() : thread_safe(false), main_fn(NULL), handle(NULL) {
    name[0] = '\0';
    id[0] = '\0';
    version[0] = '\0';
  }
};

static std::vector<ClsPluginInfo *> g_cls_plugins;
static std::vector<std::string> g_cls_scanned_dirs;
static std::string g_cls_ini_dir;
static std::string g_cls_exe_dir;
static bool g_cls_initialized = false;

static void ascii_tolower(std::string &s) {
  for (size_t i = 0; i < s.size(); i++)
    s[i] = (char)tolower((unsigned char)s[i]);
}

static void copy_bounded_str(char *dst, size_t cap, const char *src,
                             size_t max_src) {
  if (!dst || cap == 0)
    return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  size_t len = 0;
  while (len < max_src && len + 1 < cap && src[len] != '\0')
    len++;
  if (len > 0)
    memcpy(dst, src, len);
  dst[len] = '\0';
}

static std::string dir_from_fullpath(const std::string &p) {
  size_t pos = p.find_last_of("\\/");
  if (pos == std::string::npos)
    return "";
#ifdef FREEARC_WIN
  if (pos == 2 && isalpha((unsigned char)p[0]) && p[1] == ':')
    return p.substr(0, 3);
#endif
  if (pos == 0)
    return p.substr(0, 1);
  return p.substr(0, pos);
}

static std::string join_dir_file(const std::string &dir,
                                 const std::string &file) {
  if (dir.empty())
    return file;
  char last = dir[dir.size() - 1];
  if (last == '/' || last == '\\')
    return dir + file;
  return dir + STR_PATH_DELIMITER + file;
}

#ifdef FREEARC_WIN
static std::wstring utf8_to_wide_cls(const std::string &s) {
  if (s.empty())
    return std::wstring();
  int len =
      MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), -1, NULL, 0);
  UINT cp = CP_UTF8;
  DWORD flags = MB_ERR_INVALID_CHARS;
  if (len <= 0) {
    cp = CP_ACP;
    flags = 0;
    len = MultiByteToWideChar(cp, flags, s.c_str(), -1, NULL, 0);
  }
  if (len <= 0)
    return std::wstring();
  std::wstring out((size_t)len, L'\0');
  if (MultiByteToWideChar(cp, flags, s.c_str(), -1, &out[0], len) <= 0)
    return std::wstring();
  if (!out.empty() && out.back() == L'\0')
    out.pop_back();
  return out;
}

static std::string wide_to_utf8_cls(const wchar_t *w) {
  if (!w || !*w)
    return std::string();
  int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
  if (len <= 0)
    return std::string();
  std::string out((size_t)len, '\0');
  if (WideCharToMultiByte(CP_UTF8, 0, w, -1, &out[0], len, NULL, NULL) <= 0)
    return std::string();
  if (!out.empty() && out.back() == '\0')
    out.pop_back();
  return out;
}

static std::string get_module_dir_win(bool self_module) {
  HMODULE hm = NULL;
  if (self_module) {
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)&RefreshClsCompressors, &hm))
      return "";
  }
  wchar_t buf[32768];
  DWORD len = GetModuleFileNameW(
      hm, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])) - 1);
  if (len == 0 || len >= (DWORD)(sizeof(buf) / sizeof(buf[0])))
    return "";
  buf[len] = L'\0';
  return dir_from_fullpath(wide_to_utf8_cls(buf));
}
#else
static std::string get_self_so_dir_unix() {
  Dl_info dli;
  memset(&dli, 0, sizeof(dli));
  if (dladdr((const void *)&RefreshClsCompressors, &dli) != 0 &&
      dli.dli_fname && strchr(dli.dli_fname, '/')) {
    char resolved[PATH_MAX];
    if (realpath(dli.dli_fname, resolved))
      return dir_from_fullpath(resolved);
    return dir_from_fullpath(dli.dli_fname);
  }
  return "";
}

static std::string get_exe_dir_unix() {
  char buf[PATH_MAX];
  ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (len > 0) {
    buf[len] = '\0';
    return dir_from_fullpath(buf);
  }
  return "";
}
#endif

static bool same_dir_key(const std::string &a, const std::string &b) {
#ifdef FREEARC_WIN
  std::string la = a, lb = b;
  ascii_tolower(la);
  ascii_tolower(lb);
  return la == lb;
#else
  return a == b;
#endif
}

static void add_unique_dir(std::vector<std::string> &dirs,
                           const std::string &dir) {
  if (dir.empty())
    return;
  std::string clean = dir;
  while (clean.size() > 1 &&
         (clean[clean.size() - 1] == '/' || clean[clean.size() - 1] == '\\')) {
#ifdef FREEARC_WIN
    if (clean.size() == 3 && isalpha((unsigned char)clean[0]) &&
        clean[1] == ':')
      break;
#endif
    clean.resize(clean.size() - 1);
  }
  for (size_t i = 0; i < dirs.size(); i++) {
    if (same_dir_key(dirs[i], clean))
      return;
  }
  dirs.push_back(clean);
}

static int cls_to_freearc_err(int err) {
  if (err >= 0)
    return err;
  switch (err) {
  case CLS_ERROR_GENERAL:
    return FREEARC_ERRCODE_GENERAL;
  case CLS_ERROR_NOT_IMPLEMENTED:
    return FREEARC_ERRCODE_NOT_IMPLEMENTED;
  case CLS_ERROR_NOT_ENOUGH_MEMORY:
    return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
  case CLS_ERROR_READ:
    return FREEARC_ERRCODE_READ;
  case CLS_ERROR_WRITE:
    return FREEARC_ERRCODE_WRITE;
  case CLS_ERROR_ONLY_DECOMPRESS:
    return FREEARC_ERRCODE_ONLY_DECOMPRESS;
  case CLS_ERROR_INVALID_COMPRESSOR:
    return FREEARC_ERRCODE_INVALID_COMPRESSOR;
  case CLS_ERROR_BAD_COMPRESSED_DATA:
    return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
  case CLS_ERROR_NO_MORE_DATA_REQUIRED:
    return FREEARC_ERRCODE_NO_MORE_DATA_REQUIRED;
  case CLS_ERROR_OUTBLOCK_TOO_SMALL:
    return FREEARC_ERRCODE_OUTBLOCK_TOO_SMALL;
  default:
    return err;
  }
}

static int freearc_to_cls_err(int err) {
  if (err >= 0)
    return err;
  switch (err) {
  case FREEARC_ERRCODE_GENERAL:
    return CLS_ERROR_GENERAL;
  case FREEARC_ERRCODE_INVALID_COMPRESSOR:
    return CLS_ERROR_INVALID_COMPRESSOR;
  case FREEARC_ERRCODE_ONLY_DECOMPRESS:
    return CLS_ERROR_ONLY_DECOMPRESS;
  case FREEARC_ERRCODE_OUTBLOCK_TOO_SMALL:
    return CLS_ERROR_OUTBLOCK_TOO_SMALL;
  case FREEARC_ERRCODE_NOT_ENOUGH_MEMORY:
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  case FREEARC_ERRCODE_READ:
    return CLS_ERROR_READ;
  case FREEARC_ERRCODE_BAD_COMPRESSED_DATA:
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  case FREEARC_ERRCODE_NOT_IMPLEMENTED:
    return CLS_ERROR_NOT_IMPLEMENTED;
  case FREEARC_ERRCODE_NO_MORE_DATA_REQUIRED:
    return CLS_ERROR_NO_MORE_DATA_REQUIRED;
  case FREEARC_ERRCODE_WRITE:
    return CLS_ERROR_WRITE;
  default:
    return err;
  }
}

static int __cdecl cls_init_cb(void *instance, int op, void *ptr, int n) {
  ClsPluginInfo *info = (ClsPluginInfo *)instance;
  if (!info)
    return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_ID:
    copy_bounded_str(info->id, sizeof(info->id), (const char *)ptr,
                     n > 0 ? (size_t)n : sizeof(info->id) - 1);
    return CLS_OK;
  case CLS_VERSION:
    copy_bounded_str(info->version, sizeof(info->version), (const char *)ptr,
                     n > 0 ? (size_t)n : sizeof(info->version) - 1);
    return CLS_OK;
  case CLS_THREAD_SAFE:
    info->thread_safe = (n != 0);
    return CLS_OK;
  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

struct ClsCallContext {
  CLS_METHOD *method;
  const char *params;
  CALLBACK_FUNC *callback;
  void *auxdata;
  bool allow_mutate;
};

static int __cdecl cls_method_cb(void *_instance, int op, void *ptr, int n) {
  ClsCallContext *ctx = (ClsCallContext *)_instance;
  CLS_METHOD *inst = ctx ? ctx->method : NULL;
  if (!ctx || !inst)
    return CLS_ERROR_GENERAL;

  switch (op) {
  case CLS_FULL_READ: {
    if (n < 0 || (n > 0 && !ptr))
      return CLS_ERROR_GENERAL;
    if (!ctx->callback)
      return CLS_ERROR_READ;
    char *dst = (char *)ptr;
    int total = 0;
    while (total < n) {
      int r = ctx->callback("read", dst + total, n - total, ctx->auxdata);
      if (r < 0)
        return freearc_to_cls_err(r);
      if (r == 0)
        break;
      total += r;
    }
    return total;
  }
  case CLS_PARTIAL_READ: {
    if (n < 0 || (n > 0 && !ptr))
      return CLS_ERROR_GENERAL;
    if (!ctx->callback)
      return CLS_ERROR_READ;
    int r = ctx->callback("read", ptr, n, ctx->auxdata);
    return r < 0 ? freearc_to_cls_err(r) : r;
  }
  case CLS_FULL_WRITE: {
    if (n < 0 || (n > 0 && !ptr))
      return CLS_ERROR_GENERAL;
    if (!ctx->callback)
      return CLS_ERROR_WRITE;
    const char *src = (const char *)ptr;
    int total = 0;
    while (total < n) {
      int w = ctx->callback("write", (void *)(src + total), n - total,
                            ctx->auxdata);
      if (w < 0)
        return freearc_to_cls_err(w);
      if (w == 0)
        return CLS_ERROR_WRITE;
      total += w;
    }
    return total;
  }
  case CLS_PARTIAL_WRITE: {
    if (n < 0 || (n > 0 && !ptr))
      return CLS_ERROR_GENERAL;
    if (!ctx->callback)
      return CLS_ERROR_WRITE;
    int w = ctx->callback("write", ptr, n, ctx->auxdata);
    return w < 0 ? freearc_to_cls_err(w) : w;
  }
  case CLS_MALLOC: {
    if (!ptr || n < 0)
      return CLS_ERROR_GENERAL;
    void *p = malloc(n > 0 ? (size_t)n : 1);
    if (!p)
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    *(void **)ptr = p;
    return CLS_OK;
  }
  case CLS_FREE:
    free(ptr);
    return CLS_OK;
  case CLS_GET_PARAMSTR:
    if (!ptr || n <= 0)
      return CLS_ERROR_GENERAL;
    copy_bounded_str((char *)ptr, (size_t)n, ctx->params ? ctx->params : "",
                     sizeof(inst->params));
    return CLS_OK;
  case CLS_SET_PARAMSTR:
    if (!ptr || n < 0)
      return CLS_ERROR_GENERAL;
    if (!ctx->allow_mutate)
      return CLS_OK;
    copy_bounded_str(inst->params, sizeof(inst->params), (const char *)ptr,
                     n > 0 ? (size_t)n : sizeof(inst->params) - 1);
    return CLS_OK;
  case CLS_THREADS:
    if (ctx->allow_mutate && n > 0)
      inst->threads_x100 = n;
    if (inst->threads_x100 > 0)
      return inst->threads_x100;
    return GetCompressionThreads() > 0 ? GetCompressionThreads() * 100 : 100;
  case CLS_MEMORY:
    if (n > 0) {
      if (ctx->allow_mutate)
        inst->cmem = (MemSize)n;
      return CLS_OK;
    }
    return (inst->cmem > (MemSize)INT_MAX) ? INT_MAX : (int)inst->cmem;
  case CLS_DECOMPRESSION_MEMORY:
    if (n > 0) {
      if (ctx->allow_mutate)
        inst->dmem = (MemSize)n;
      return CLS_OK;
    }
    return (inst->dmem > (MemSize)INT_MAX) ? INT_MAX : (int)inst->dmem;
  case CLS_DECOMPRESSOR_VERSION:
    if (n > 0) {
      if (ctx->allow_mutate)
        inst->decomp_ver = n;
      return CLS_OK;
    }
    return inst->decomp_ver;
  case CLS_BLOCK:
    if (n > 0) {
      if (ctx->allow_mutate)
        inst->block_size = (MemSize)n;
      return CLS_OK;
    }
    return (inst->block_size > (MemSize)INT_MAX) ? INT_MAX
                                                 : (int)inst->block_size;
  case CLS_EXPAND_DATA:
    if (n >= 0 && ptr == NULL) {
      if (ctx->allow_mutate)
        inst->expand_data = n;
      return CLS_OK;
    }
    return inst->expand_data;
  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

static bool has_plugin_name_locked(const std::string &lower_name) {
  for (size_t i = 0; i < g_cls_plugins.size(); i++) {
    if (strcmp(g_cls_plugins[i]->name, lower_name.c_str()) == 0)
      return true;
  }
  return false;
}

static void register_plugin_locked(const std::string &method_name,
                                   const std::string &full_path) {
  if (method_name.empty() ||
      method_name.size() >= sizeof(((ClsPluginInfo *)0)->name))
    return;
  std::string lower = method_name;
  ascii_tolower(lower);
  if (has_plugin_name_locked(lower))
    return;

#ifdef FREEARC_WIN
  std::wstring wpath = utf8_to_wide_cls(full_path);
  if (wpath.empty())
    return;
  HMODULE mod = LoadLibraryW(wpath.c_str());
  if (!mod)
    return;
  CLS_MAIN *fn = (CLS_MAIN *)(void *)GetProcAddress(mod, "ClsMain");
  if (!fn) {
    FreeLibrary(mod);
    return;
  }
#else
  void *mod = dlopen(full_path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!mod)
    return;
  CLS_MAIN *fn = (CLS_MAIN *)dlsym(mod, "ClsMain");
  if (!fn) {
    dlclose(mod);
    return;
  }
#endif

  ClsPluginInfo *info = new ClsPluginInfo();
  copy_bounded_str(info->name, sizeof(info->name), lower.c_str(), lower.size());
  info->thread_safe = false;
  info->main_fn = fn;
  info->path = full_path;
  info->handle = mod;
#ifdef FREEARC_WIN
  InitializeCriticalSection(&info->call_cs);
#else
  pthread_mutex_init(&info->call_mtx, NULL);
#endif

  int rc = info->main_fn(CLS_INIT, cls_init_cb, info);
  if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) {
#ifdef FREEARC_WIN
    DeleteCriticalSection(&info->call_cs);
    FreeLibrary(info->handle);
#else
    pthread_mutex_destroy(&info->call_mtx);
    dlclose(info->handle);
#endif
    delete info;
    return;
  }

  g_cls_plugins.push_back(info);
}

static void scan_dir_locked(const std::string &dir) {
  for (size_t i = 0; i < g_cls_scanned_dirs.size(); i++) {
    if (same_dir_key(g_cls_scanned_dirs[i], dir))
      return;
  }
  g_cls_scanned_dirs.push_back(dir);

#ifdef FREEARC_WIN
  std::string pat = join_dir_file(dir, "cls-*.dll");
  std::wstring wpat = utf8_to_wide_cls(pat);
  if (wpat.empty())
    return;
  WIN32_FIND_DATAW fd;
  HANDLE ff = FindFirstFileW(wpat.c_str(), &fd);
  if (ff == INVALID_HANDLE_VALUE)
    return;
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
      continue;
    std::string fname = wide_to_utf8_cls(fd.cFileName);
    std::string lower = fname;
    ascii_tolower(lower);
    if (lower.size() <= 8 || lower.compare(0, 4, "cls-") != 0 ||
        lower.compare(lower.size() - 4, 4, ".dll") != 0)
      continue;
    std::string method = lower.substr(4, lower.size() - 8);
    register_plugin_locked(method, join_dir_file(dir, fname));
  } while (FindNextFileW(ff, &fd));
  FindClose(ff);
#else
  DIR *d = opendir(dir.c_str());
  if (!d)
    return;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    std::string fname = ent->d_name;
    if (fname.size() <= 7 || fname.compare(0, 4, "cls-") != 0 ||
        fname.compare(fname.size() - 3, 3, ".so") != 0)
      continue;
    std::string method = fname.substr(4, fname.size() - 7);
    register_plugin_locked(method, join_dir_file(dir, fname));
  }
  closedir(d);
#endif
}

static int refresh_cls_locked(void) {
  std::vector<std::string> dirs;
#ifdef FREEARC_WIN
  add_unique_dir(dirs, get_module_dir_win(true));
  add_unique_dir(dirs, get_module_dir_win(false));
  add_unique_dir(dirs, g_cls_exe_dir);
  add_unique_dir(dirs, g_cls_ini_dir);
#else
  add_unique_dir(dirs, get_self_so_dir_unix());
  add_unique_dir(dirs, get_exe_dir_unix());
  add_unique_dir(dirs, g_cls_exe_dir);
  add_unique_dir(dirs, g_cls_ini_dir);
  add_unique_dir(dirs, "/usr/local/lib/freearc");
  add_unique_dir(dirs, "/usr/lib/freearc");
#endif
  for (size_t i = 0; i < dirs.size(); i++)
    scan_dir_locked(dirs[i]);
  g_cls_initialized = true;
  return (int)g_cls_plugins.size();
}

extern "C" void SetClsSearchDirs(const char *ini_dir, const char *exe_dir) {
  ClsLock lock;
  if (ini_dir)
    g_cls_ini_dir = ini_dir;
  if (exe_dir && *exe_dir)
    g_cls_exe_dir = exe_dir;
  refresh_cls_locked();
}

extern "C" int RefreshClsCompressors(void) {
  ClsLock lock;
  return refresh_cls_locked();
}

extern "C" void CleanupClsCompressors(void) {
  ClsLock lock;
  for (size_t i = 0; i < g_cls_plugins.size(); i++) {
    ClsPluginInfo *info = g_cls_plugins[i];
    if (!info)
      continue;
    if (info->main_fn)
      info->main_fn(CLS_DONE, cls_init_cb, info);
#ifdef FREEARC_WIN
    DeleteCriticalSection(&info->call_cs);
    if (info->handle)
      FreeLibrary(info->handle);
#else
    pthread_mutex_destroy(&info->call_mtx);
    if (info->handle)
      dlclose(info->handle);
#endif
    delete info;
  }
  g_cls_plugins.clear();
  g_cls_scanned_dirs.clear();
  g_cls_initialized = false;
}

CLS_METHOD::CLS_METHOD(const ClsPluginInfo *plug, const char *method_name,
                       const char *method_params)
    : plugin(plug), cmem(0), dmem(0), dict(0), block_size(0), threads_x100(0),
      decomp_ver(0), expand_data(0), prepared(false) {
  copy_bounded_str(name, sizeof(name), method_name, sizeof(name) - 1);
  copy_bounded_str(params, sizeof(params), method_params, sizeof(params) - 1);
}

static int invoke_plugin(const ClsPluginInfo *plug, int op, ClsCallContext *ctx) {
  if (!plug || !plug->main_fn)
    return CLS_ERROR_GENERAL;
  if (plug->thread_safe)
    return plug->main_fn(op, cls_method_cb, ctx);
  ClsPluginInfo *mut = const_cast<ClsPluginInfo *>(plug);
#ifdef FREEARC_WIN
  EnterCriticalSection(&mut->call_cs);
  int rc = plug->main_fn(op, cls_method_cb, ctx);
  LeaveCriticalSection(&mut->call_cs);
#else
  pthread_mutex_lock(&mut->call_mtx);
  int rc = plug->main_fn(op, cls_method_cb, ctx);
  pthread_mutex_unlock(&mut->call_mtx);
#endif
  return rc;
}

int CLS_METHOD::prepare_method(void) {
  ClsCallContext ctx = {this, params, NULL, NULL, true};
  int rc = invoke_plugin(plugin, CLS_PREPARE_METHOD, &ctx);
  if (rc == CLS_ERROR_NOT_IMPLEMENTED) {
    prepared = true;
    return CLS_OK;
  }
  if (rc < 0)
    return cls_to_freearc_err(rc);
  prepared = true;
  return CLS_OK;
}

int CLS_METHOD::doit(char *what, int param, void *data, CALLBACK_FUNC *cb) {
  if (strequ(what, "external?"))
    return 1;
  return COMPRESSION_METHOD::doit(what, param, data, cb);
}

int CLS_METHOD::decompress(CALLBACK_FUNC *cb, void *data) {
  ClsCallContext ctx = {this, params, cb, data, false};
  int rc = invoke_plugin(plugin, CLS_DECOMPRESS, &ctx);
  return rc < 0 ? cls_to_freearc_err(rc) : rc;
}

MemSize CLS_METHOD::GetDecompressionMem(void) {
  return dmem ? dmem : BUFFER_SIZE;
}

#ifndef FREEARC_DECOMPRESS_ONLY
int CLS_METHOD::compress(CALLBACK_FUNC *cb, void *data) {
  ClsCallContext ctx = {this, params, cb, data, false};
  int rc = invoke_plugin(plugin, CLS_COMPRESS, &ctx);
  return rc < 0 ? cls_to_freearc_err(rc) : rc;
}

void CLS_METHOD::ShowCompressionMethod(char *buf) {
  if (!buf)
    return;
  size_t nlen = strlen(name);
  if (nlen >= (size_t)MAX_METHOD_STRLEN)
    nlen = (size_t)MAX_METHOD_STRLEN - 1;
  memcpy(buf, name, nlen);
  if (params[0] == '\0' || nlen + 2 >= (size_t)MAX_METHOD_STRLEN) {
    buf[nlen] = '\0';
    return;
  }
  buf[nlen] = ':';
  copy_bounded_str(buf + nlen + 1, (size_t)MAX_METHOD_STRLEN - nlen - 1,
                   params, sizeof(params));
}

MemSize CLS_METHOD::GetCompressionMem(void) {
  return cmem ? cmem : BUFFER_SIZE;
}

void CLS_METHOD::SetCompressionMem(MemSize mem) {
  cmem = mem;
  if (plugin)
    prepare_method();
}

void CLS_METHOD::SetDecompressionMem(MemSize mem) {
  dmem = mem;
  if (plugin)
    prepare_method();
}
#endif

COMPRESSION_METHOD *parse_CLS_dispatch(char **parameters) {
  if (!parameters || !parameters[0] || !parameters[0][0])
    return NULL;

  std::string req = parameters[0];
  ascii_tolower(req);

  const ClsPluginInfo *found = NULL;
  {
    ClsLock lock;
    if (!g_cls_initialized)
      refresh_cls_locked();
    for (size_t i = 0; i < g_cls_plugins.size(); i++) {
      if (strcmp(g_cls_plugins[i]->name, req.c_str()) == 0) {
        found = g_cls_plugins[i];
        break;
      }
    }
  }
  if (!found)
    return NULL;

  std::string joined;
  for (int i = 1; parameters[i]; i++) {
    if (i > 1)
      joined += ':';
    joined += parameters[i];
  }

  CLS_METHOD *m = new CLS_METHOD(found, found->name, joined.c_str());
  if (m->prepare_method() < 0) {
    delete m;
    return NULL;
  }
  return m;
}
