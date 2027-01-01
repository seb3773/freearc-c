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
  std::string desc;
  std::string help;
  bool thread_safe;
  int stream_mode;
  CLS_MAIN *main_fn;
  std::string path;
  volatile int refs;
  volatile int in_flight;
  std::vector<void *> init_allocs;
#ifdef FREEARC_WIN
  HMODULE handle;
  CRITICAL_SECTION call_cs;
#else
  void *handle;
  pthread_mutex_t call_mtx;
#endif
  ClsPluginInfo()
      : thread_safe(false), stream_mode(0), main_fn(NULL), refs(1),
        in_flight(0), handle(NULL) {
    name[0] = '\0';
    id[0] = '\0';
    version[0] = '\0';
  }
};

static std::vector<ClsPluginInfo *> g_cls_plugins;
static std::vector<std::string> g_cls_scanned_dirs;
static std::string g_cls_ini_dir;
static std::string g_cls_exe_dir;
static std::string g_cls_explicit_dir;
static std::string g_cls_embedded_dir;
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
  std::vector<wchar_t> buf(32768);
  DWORD len = GetModuleFileNameW(hm, &buf[0], (DWORD)buf.size() - 1);
  if (len == 0 || len >= (DWORD)buf.size())
    return "";
  buf[len] = L'\0';
  return dir_from_fullpath(wide_to_utf8_cls(&buf[0]));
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

static void free_tracked_allocs(std::vector<void *> &vec) {
  for (size_t i = 0; i < vec.size(); i++)
    free(vec[i]);
  vec.clear();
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
  case CLS_STREAM_MODE:
    if (n >= 0 && ptr == NULL)
      info->stream_mode = n;
    return CLS_OK;
  case CLS_DESC: {
    char tmp[256];
    copy_bounded_str(tmp, sizeof(tmp), (const char *)ptr,
                     n > 0 ? (size_t)n : sizeof(tmp) - 1);
    info->desc = tmp;
    return CLS_OK;
  }
  case CLS_HELP: {
    char tmp[4096];
    copy_bounded_str(tmp, sizeof(tmp), (const char *)ptr,
                     n > 0 ? (size_t)n : sizeof(tmp) - 1);
    info->help = tmp;
    return CLS_OK;
  }
  case CLS_MALLOC: {
    if (!ptr || n < 0)
      return CLS_ERROR_GENERAL;
    void *p = malloc(n > 0 ? (size_t)n : 1);
    if (!p)
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    info->init_allocs.push_back(p);
    *(void **)ptr = p;
    return CLS_OK;
  }
  case CLS_FREE: {
    if (ptr) {
      for (size_t i = 0; i < info->init_allocs.size(); i++) {
        if (info->init_allocs[i] == ptr) {
          info->init_allocs[i] = info->init_allocs.back();
          info->init_allocs.pop_back();
          break;
        }
      }
      free(ptr);
    }
    return CLS_OK;
  }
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
  volatile int host_abort_err;
  bool alloc_cleaned;
  bool mtx_initialized;
  bool owned_by_tls_slot;
  std::vector<void *> call_allocs;
#ifdef FREEARC_WIN
  CRITICAL_SECTION alloc_cs;
#else
  pthread_mutex_t alloc_mtx;
#endif

  ClsCallContext(CLS_METHOD *m, const char *p, CALLBACK_FUNC *cb, void *aux,
                 bool mutate, bool tls_owned = false)
      : method(m), params(p), callback(cb), auxdata(aux), allow_mutate(mutate),
        host_abort_err(0), alloc_cleaned(false), mtx_initialized(true),
        owned_by_tls_slot(tls_owned) {
#ifdef FREEARC_WIN
    InitializeCriticalSection(&alloc_cs);
#else
    pthread_mutex_init(&alloc_mtx, NULL);
#endif
  }

  void reset(CLS_METHOD *m, const char *p, CALLBACK_FUNC *cb, void *aux,
             bool mutate) {
    cleanup();
    method = m;
    params = p;
    callback = cb;
    auxdata = aux;
    allow_mutate = mutate;
    host_abort_err = 0;
    alloc_cleaned = false;
  }

  void track_alloc(void *p) {
#ifdef FREEARC_WIN
    EnterCriticalSection(&alloc_cs);
    call_allocs.push_back(p);
    LeaveCriticalSection(&alloc_cs);
#else
    pthread_mutex_lock(&alloc_mtx);
    call_allocs.push_back(p);
    pthread_mutex_unlock(&alloc_mtx);
#endif
  }

  void untrack_alloc(void *p) {
#ifdef FREEARC_WIN
    EnterCriticalSection(&alloc_cs);
#else
    pthread_mutex_lock(&alloc_mtx);
#endif
    for (size_t i = 0; i < call_allocs.size(); i++) {
      if (call_allocs[i] == p) {
        call_allocs[i] = call_allocs.back();
        call_allocs.pop_back();
        break;
      }
    }
#ifdef FREEARC_WIN
    LeaveCriticalSection(&alloc_cs);
#else
    pthread_mutex_unlock(&alloc_mtx);
#endif
  }

  void cleanup() {
    if (alloc_cleaned)
      return;
    alloc_cleaned = true;
    free_tracked_allocs(call_allocs);
  }

  ~ClsCallContext() {
    cleanup();
    if (mtx_initialized) {
      mtx_initialized = false;
#ifdef FREEARC_WIN
      DeleteCriticalSection(&alloc_cs);
#else
      pthread_mutex_destroy(&alloc_mtx);
#endif
    }
  }
};

static int map_host_cb_err(ClsCallContext *ctx, int err) {
  if (err >= 0)
    return err;
  /* Preserve -10 (FREEARC_ERRCODE_OPERATION_TERMINATED) and any unmapped host
     error separately so it cannot collide with CLS_ERROR_OUTBLOCK_TOO_SMALL (-10). */
  int mapped = freearc_to_cls_err(err);
  if (err == FREEARC_ERRCODE_OPERATION_TERMINATED || mapped == err) {
    int expected = 0;
    __atomic_compare_exchange_n(&ctx->host_abort_err, &expected, err, false,
                                __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    return CLS_ERROR_GENERAL;
  }
  return mapped;
}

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
        return map_host_cb_err(ctx, r);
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
    return r < 0 ? map_host_cb_err(ctx, r) : r;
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
        return map_host_cb_err(ctx, w);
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
    return w < 0 ? map_host_cb_err(ctx, w) : w;
  }
  case CLS_MALLOC: {
    if (!ptr || n < 0)
      return CLS_ERROR_GENERAL;
    void *p = malloc(n > 0 ? (size_t)n : 1);
    if (!p)
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    ctx->track_alloc(p);
    *(void **)ptr = p;
    return CLS_OK;
  }
  case CLS_FREE:
    if (ptr) {
      ctx->untrack_alloc(ptr);
      free(ptr);
    }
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
    free_tracked_allocs(info->init_allocs);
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
  add_unique_dir(dirs, g_cls_embedded_dir);
  add_unique_dir(dirs, g_cls_explicit_dir);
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

static void evict_idle_plugins_locked(void);

extern "C" void SetClsSearchDirs(const char *ini_dir, const char *exe_dir) {
  ClsLock lock;
  std::string next_ini = ini_dir ? ini_dir : "";
  std::string next_exe = (exe_dir && *exe_dir) ? exe_dir : g_cls_exe_dir;
  if (next_ini != g_cls_ini_dir || next_exe != g_cls_exe_dir) {
    g_cls_ini_dir = next_ini;
    g_cls_exe_dir = next_exe;
    g_cls_scanned_dirs.clear();
    evict_idle_plugins_locked();
    g_cls_initialized = false;
  }
  refresh_cls_locked();
}

static void teardown_plugin_info(ClsPluginInfo *info);

static void evict_idle_plugins_locked(void) {
  for (size_t i = g_cls_plugins.size(); i > 0; i--) {
    ClsPluginInfo *p = g_cls_plugins[i - 1];
    if (__atomic_load_n(&p->refs, __ATOMIC_ACQUIRE) <= 1 &&
        __atomic_load_n(&p->in_flight, __ATOMIC_ACQUIRE) == 0) {
      g_cls_plugins.erase(g_cls_plugins.begin() + (i - 1));
      teardown_plugin_info(p);
    }
  }
}

extern "C" void SetClsExplicitDir(const char *dir) {
  ClsLock lock;
  std::string next = (dir && *dir) ? dir : "";
  if (next != g_cls_explicit_dir) {
    g_cls_explicit_dir = next;
    g_cls_scanned_dirs.clear();
    evict_idle_plugins_locked();
    g_cls_initialized = false;
  }
}

extern "C" int RefreshClsCompressors(void) {
  ClsLock lock;
  g_cls_scanned_dirs.clear();
  evict_idle_plugins_locked();
  return refresh_cls_locked();
}

struct ClsTlsCtxHolder {
  ClsCallContext *ctx;
  ClsTlsCtxHolder() : ctx(NULL) {}
  ~ClsTlsCtxHolder() {
    if (ctx) {
      delete ctx;
      ctx = NULL;
    }
  }
};

static FA_THREAD_LOCAL ClsPluginInfo *tl_inflight_cls = NULL;
static FA_THREAD_LOCAL ClsPluginInfo *tl_locked_cls = NULL;
static FA_THREAD_LOCAL ClsCallContext *tl_active_cls_ctx = NULL;
static thread_local ClsTlsCtxHolder tl_cls_ctx_holder;

static ClsCallContext *acquire_tls_cls_ctx(CLS_METHOD *m, const char *p,
                                           CALLBACK_FUNC *cb, void *aux,
                                           bool mutate) {
  if (tl_active_cls_ctx == NULL) {
    if (!tl_cls_ctx_holder.ctx) {
      tl_cls_ctx_holder.ctx = new ClsCallContext(m, p, cb, aux, mutate, true);
    } else {
      tl_cls_ctx_holder.ctx->reset(m, p, cb, aux, mutate);
    }
    return tl_cls_ctx_holder.ctx;
  }
  return new ClsCallContext(m, p, cb, aux, mutate, false);
}

static void release_tls_cls_ctx(ClsCallContext *ctx) {
  if (!ctx)
    return;
  ctx->cleanup();
  if (!ctx->owned_by_tls_slot)
    delete ctx;
}

static void teardown_plugin_info(ClsPluginInfo *info) {
  if (!info)
    return;
  if (info->main_fn)
    info->main_fn(CLS_DONE, cls_init_cb, info);
  free_tracked_allocs(info->init_allocs);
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

static void release_plugin_ref(ClsPluginInfo *info, bool allow_unload_if_idle) {
  if (!info)
    return;
  if (__atomic_sub_fetch(&info->refs, 1, __ATOMIC_ACQ_REL) == 0) {
    if (allow_unload_if_idle &&
        __atomic_load_n(&info->in_flight, __ATOMIC_ACQUIRE) == 0) {
      teardown_plugin_info(info);
    }
  }
}

extern "C" void UnwindClsThreadState(void) {
  if (tl_locked_cls) {
#ifdef FREEARC_WIN
    LeaveCriticalSection(&tl_locked_cls->call_cs);
#else
    pthread_mutex_unlock(&tl_locked_cls->call_mtx);
#endif
    tl_locked_cls = NULL;
  }
  if (tl_inflight_cls) {
    __atomic_sub_fetch(&tl_inflight_cls->in_flight, 1, __ATOMIC_ACQ_REL);
    tl_inflight_cls = NULL;
  }
  if (tl_active_cls_ctx) {
    ClsCallContext *ctx = tl_active_cls_ctx;
    tl_active_cls_ctx = NULL;
    release_tls_cls_ctx(ctx);
  }
}

extern "C" void CleanupClsCompressors(void) {
  std::vector<ClsPluginInfo *> to_release;
  {
    ClsLock lock;
    to_release.swap(g_cls_plugins);
    g_cls_scanned_dirs.clear();
    g_cls_initialized = false;
  }
  for (size_t i = 0; i < to_release.size(); i++)
    release_plugin_ref(to_release[i], true);
}

extern "C" void SetClsEmbeddedDir(const char *embed_dir) {
  std::vector<ClsPluginInfo *> to_release;
  {
    ClsLock lock;
    g_cls_embedded_dir = (embed_dir && *embed_dir) ? embed_dir : "";
    to_release.swap(g_cls_plugins);
    g_cls_scanned_dirs.clear();
    g_cls_initialized = false;
  }
  for (size_t i = 0; i < to_release.size(); i++)
    release_plugin_ref(to_release[i], true);
  if (embed_dir && *embed_dir) {
    ClsLock lock;
    refresh_cls_locked();
  }
}

CLS_METHOD::CLS_METHOD(const ClsPluginInfo *plug, const char *method_name,
                       const char *method_params)
    : plugin(plug), cmem(0), dmem(0), dict(0), block_size(0), threads_x100(0),
      decomp_ver(0), expand_data(0), prepared(false) {
  copy_bounded_str(name, sizeof(name), method_name, sizeof(name) - 1);
  copy_bounded_str(params, sizeof(params), method_params, sizeof(params) - 1);
}

CLS_METHOD::~CLS_METHOD() {
  release_plugin_ref(const_cast<ClsPluginInfo *>(plugin), true);
  plugin = NULL;
}

static int invoke_plugin(const ClsPluginInfo *plug, int op, ClsCallContext *ctx,
                         int *out_abort_err = NULL) {
  if (out_abort_err)
    *out_abort_err = 0;
  if (!plug || !plug->main_fn) {
    release_tls_cls_ctx(ctx);
    return CLS_ERROR_GENERAL;
  }
  ClsPluginInfo *mut = const_cast<ClsPluginInfo *>(plug);
  __atomic_add_fetch(&mut->in_flight, 1, __ATOMIC_ACQ_REL);
  tl_inflight_cls = mut;
  ClsCallContext *prev_ctx = tl_active_cls_ctx;
  tl_active_cls_ctx = ctx;

  int rc;
  if (plug->thread_safe) {
    rc = plug->main_fn(op, cls_method_cb, ctx);
  } else {
#ifdef FREEARC_WIN
    EnterCriticalSection(&mut->call_cs);
    tl_locked_cls = mut;
    rc = plug->main_fn(op, cls_method_cb, ctx);
    tl_locked_cls = NULL;
    LeaveCriticalSection(&mut->call_cs);
#else
    pthread_mutex_lock(&mut->call_mtx);
    tl_locked_cls = mut;
    rc = plug->main_fn(op, cls_method_cb, ctx);
    tl_locked_cls = NULL;
    pthread_mutex_unlock(&mut->call_mtx);
#endif
  }

  tl_active_cls_ctx = prev_ctx;
  tl_inflight_cls = NULL;
  __atomic_sub_fetch(&mut->in_flight, 1, __ATOMIC_ACQ_REL);
  if (out_abort_err)
    *out_abort_err = __atomic_load_n(&ctx->host_abort_err, __ATOMIC_ACQUIRE);
  release_tls_cls_ctx(ctx);
  return rc;
}

int CLS_METHOD::prepare_method(void) {
  ClsCallContext *ctx = acquire_tls_cls_ctx(this, params, NULL, NULL, true);
  if (!ctx)
    return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
  int rc = invoke_plugin(plugin, CLS_PREPARE_METHOD, ctx);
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
  if (strequ(what, "cls_non_ts_id") && data && plugin && !plugin->thread_safe) {
    *(void **)data = (void *)plugin;
    return 1;
  }
  return COMPRESSION_METHOD::doit(what, param, data, cb);
}

int CLS_METHOD::decompress(CALLBACK_FUNC *cb, void *data) {
  ClsCallContext *ctx = acquire_tls_cls_ctx(this, params, cb, data, false);
  if (!ctx)
    return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
  int abort_err = 0;
  int rc = invoke_plugin(plugin, CLS_DECOMPRESS, ctx, &abort_err);
  if (abort_err != 0)
    return abort_err;
  if (rc < 0)
    return cls_to_freearc_err(rc);
  return rc;
}

MemSize CLS_METHOD::GetDecompressionMem(void) {
  return dmem ? dmem : BUFFER_SIZE;
}

#ifndef FREEARC_DECOMPRESS_ONLY
int CLS_METHOD::compress(CALLBACK_FUNC *cb, void *data) {
  ClsCallContext *ctx = acquire_tls_cls_ctx(this, params, cb, data, false);
  if (!ctx)
    return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
  int abort_err = 0;
  int rc = invoke_plugin(plugin, CLS_COMPRESS, ctx, &abort_err);
  if (abort_err != 0)
    return abort_err;
  if (rc < 0)
    return cls_to_freearc_err(rc);
  return rc;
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

  ClsPluginInfo *found = NULL;
  {
    ClsLock lock;
    if (!g_cls_initialized)
      refresh_cls_locked();
    for (size_t i = 0; i < g_cls_plugins.size(); i++) {
      if (strcmp(g_cls_plugins[i]->name, req.c_str()) == 0) {
        found = g_cls_plugins[i];
        __atomic_add_fetch(&found->refs, 1, __ATOMIC_ACQ_REL);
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

struct ClsProbeContext {
  const uint8_t *buf;
  size_t len;
  size_t pos;
  std::vector<void *> allocs;
#ifdef FREEARC_WIN
  CRITICAL_SECTION cs;
  void lock()   { EnterCriticalSection(&cs); }
  void unlock() { LeaveCriticalSection(&cs); }
  ClsProbeContext() : buf(NULL), len(0), pos(0) { InitializeCriticalSection(&cs); }
  ~ClsProbeContext() { free_tracked_allocs(allocs); DeleteCriticalSection(&cs); }
#else
  pthread_mutex_t mtx;
  void lock()   { pthread_mutex_lock(&mtx); }
  void unlock() { pthread_mutex_unlock(&mtx); }
  ClsProbeContext() : buf(NULL), len(0), pos(0) { pthread_mutex_init(&mtx, NULL); }
  ~ClsProbeContext() { free_tracked_allocs(allocs); pthread_mutex_destroy(&mtx); }
#endif
};

static int __cdecl cls_probe_cb(void *instance, int op, void *ptr, int n) {
  ClsProbeContext *ctx = (ClsProbeContext *)instance;
  if (!ctx)
    return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_FULL_READ:
  case CLS_PARTIAL_READ: {
    if (!ptr || n < 0)
      return CLS_ERROR_GENERAL;
    ctx->lock();
    if (n == 0 || ctx->pos >= ctx->len) {
      ctx->unlock();
      return 0;
    }
    size_t take = ctx->len - ctx->pos;
    if (take > (size_t)n)
      take = (size_t)n;
    memcpy(ptr, ctx->buf + ctx->pos, take);
    ctx->pos += take;
    ctx->unlock();
    return (int)take;
  }
  case CLS_MALLOC: {
    if (!ptr || n < 0)
      return CLS_ERROR_GENERAL;
    void *p = malloc(n > 0 ? (size_t)n : 1);
    if (!p)
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    ctx->lock();
    ctx->allocs.push_back(p);
    ctx->unlock();
    *(void **)ptr = p;
    return CLS_OK;
  }
  case CLS_FREE: {
    if (ptr) {
      ctx->lock();
      for (size_t i = 0; i < ctx->allocs.size(); i++) {
        if (ctx->allocs[i] == ptr) {
          ctx->allocs[i] = ctx->allocs.back();
          ctx->allocs.pop_back();
          break;
        }
      }
      ctx->unlock();
      free(ptr);
    }
    return CLS_OK;
  }
  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

static ClsPluginInfo *acquire_plugin_by_name(const char *method_name) {
  if (!method_name || !method_name[0])
    return NULL;
  std::string req = method_name;
  ascii_tolower(req);
  ClsLock lock;
  if (!g_cls_initialized)
    refresh_cls_locked();
  for (size_t i = 0; i < g_cls_plugins.size(); i++) {
    if (strcmp(g_cls_plugins[i]->name, req.c_str()) == 0) {
      ClsPluginInfo *p = g_cls_plugins[i];
      __atomic_add_fetch(&p->refs, 1, __ATOMIC_ACQ_REL);
      return p;
    }
  }
  return NULL;
}

extern "C" int GetClsStreamMode(const char *method_name) {
  ClsPluginInfo *plug = acquire_plugin_by_name(method_name);
  if (!plug)
    return 0;
  int mode = plug->stream_mode;
  release_plugin_ref(plug, true);
  return mode;
}

extern "C" int GetClsPluginPath(const char *method_name, char *buf, int cap) {
  if (!buf || cap <= 0)
    return 0;
  buf[0] = '\0';
  ClsPluginInfo *plug = acquire_plugin_by_name(method_name);
  if (!plug)
    return 0;
  size_t len = plug->path.size();
  int copied = 0;
  if (len + 1 <= (size_t)cap) {
    memcpy(buf, plug->path.c_str(), len + 1);
    copied = (int)len;
  }
  release_plugin_ref(plug, true);
  return copied;
}

static std::string format_cls_stream_mode(int mode) {
  if (mode == 0)
    return "0";
  std::string flags;
  if (mode & CLS_MODE_STREAMING)
    flags += (flags.empty() ? "" : ",") + std::string("stream");
  if (mode & CLS_MODE_WHOLE_FILE)
    flags += (flags.empty() ? "" : ",") + std::string("whole");
  if (mode & CLS_MODE_BLOCK_SAFE)
    flags += (flags.empty() ? "" : ",") + std::string("blk");
  if (mode & CLS_MODE_DETERMINISTIC)
    flags += (flags.empty() ? "" : ",") + std::string("det");
  char num[64];
  if (flags.empty())
    snprintf(num, sizeof(num), "%d", mode);
  else
    snprintf(num, sizeof(num), "%d (%s)", mode, flags.c_str());
  return num;
}

static bool dir_has_cls_with_ext(const std::string &dir, const char *ext) {
  if (dir.empty() || !ext)
    return false;
  size_t elen = strlen(ext);
#ifdef FREEARC_WIN
  std::string pat = join_dir_file(dir, std::string("cls-*") + ext);
  int wn = MultiByteToWideChar(CP_UTF8, 0, pat.c_str(), -1, NULL, 0);
  if (wn <= 0)
    return false;
  std::wstring wpat((size_t)wn, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, pat.c_str(), -1, &wpat[0], wn);
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(wpat.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE)
    return false;
  bool found = false;
  do {
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
      found = true;
      break;
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return found;
#else
  DIR *d = opendir(dir.c_str());
  if (!d)
    return false;
  bool found = false;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    std::string fn(de->d_name);
    ascii_tolower(fn);
    if (fn.size() > 4 + elen && fn.compare(0, 4, "cls-") == 0 &&
        fn.compare(fn.size() - elen, elen, ext) == 0) {
      found = true;
      break;
    }
  }
  closedir(d);
  return found;
#endif
}

extern "C" int ListClsPlugins(void) {
  struct Entry {
    std::string name, lib, id, version, mode_str, desc, path;
    bool ts;
  };
  std::vector<Entry> entries;
  {
    ClsLock lock;
    if (!g_cls_initialized)
      refresh_cls_locked();
    entries.reserve(g_cls_plugins.size());
    for (size_t i = 0; i < g_cls_plugins.size(); i++) {
      const ClsPluginInfo *p = g_cls_plugins[i];
      Entry e;
      e.name = p->name;
      e.id = p->id[0] ? p->id : "-";
      e.version = p->version[0] ? p->version : "-";
      e.ts = p->thread_safe;
      e.mode_str = format_cls_stream_mode(p->stream_mode);
      e.desc = p->desc.empty() ? "-" : p->desc;
      e.path = p->path;
      size_t sl = p->path.find_last_of("/\\");
      e.lib = (sl == std::string::npos) ? p->path : p->path.substr(sl + 1);
      entries.push_back(e);
    }
  }
  for (size_t i = 0; i < entries.size(); i++) {
    for (size_t j = i + 1; j < entries.size(); j++) {
      if (entries[j].name < entries[i].name)
        std::swap(entries[i], entries[j]);
    }
  }
  if (entries.empty()) {
#ifdef FREEARC_WIN
    const char *want_ext = ".dll";
    const char *other_ext = ".so";
#else
    const char *want_ext = ".so";
    const char *other_ext = ".dll";
#endif
    printf("No CLS plugins (cls-*%s) detected (use --cls-dir=<dir>, place "
           "beside arc, or pass -cfg=<arc.ini>).\n",
           want_ext);
    if (!g_cls_explicit_dir.empty() &&
        dir_has_cls_with_ext(g_cls_explicit_dir, other_ext)) {
      printf("Note: '%s' contains cls-*%s plugins for another platform (this "
             "binary loads %s).\n",
             g_cls_explicit_dir.c_str(), other_ext, want_ext);
    }
    return 0;
  }
  printf("%-14s %-18s %-18s %-9s %-3s %-5s %-22s %-42s %s\n", "Name", "Library",
         "ID", "Version", "TS", "Probe", "Mode", "Description", "Path");
  puts("---------------------------------------------------------------------"
       "---------------------------------------------------------------------"
       "--------------------");
  unsigned char dummy[16] = {0};
  for (size_t i = 0; i < entries.size(); i++) {
    int pr = ProbeClsPlugin(entries[i].name.c_str(), dummy, (int)sizeof(dummy));
    printf("%-14s %-18s %-18s %-9s %-3d %-5s %-22s %-42s %s\n",
           entries[i].name.c_str(), entries[i].lib.c_str(),
           entries[i].id.c_str(), entries[i].version.c_str(),
           entries[i].ts ? 1 : 0, (pr >= 0) ? "yes" : "no",
           entries[i].mode_str.c_str(), entries[i].desc.c_str(),
           entries[i].path.c_str());
  }
  printf("\n%zu CLS plugin(s) detected. Use 'arc --cls-info <name>' for "
         "options.\n",
         entries.size());
  fflush(stdout);
  return (int)entries.size();
}

extern "C" int ShowClsPluginInfo(const char *method_name) {
  if (!method_name || !*method_name) {
    fprintf(stderr, "ERROR: --cls-info requires a plugin name\n");
    return -1;
  }
  std::string key(method_name);
  ascii_tolower(key);
  if (key.compare(0, 4, "cls-") == 0)
    key.erase(0, 4);
  if (key.size() > 3 && key.compare(key.size() - 3, 3, ".so") == 0)
    key.resize(key.size() - 3);
  else if (key.size() > 4 && key.compare(key.size() - 4, 4, ".dll") == 0)
    key.resize(key.size() - 4);

  ClsPluginInfo *plug = acquire_plugin_by_name(key.c_str());
  if (!plug) {
    fprintf(stderr, "ERROR: CLS plugin '%s' not found.\n", method_name);
    return -1;
  }
  std::string name = plug->name;
  std::string id = plug->id[0] ? plug->id : "-";
  std::string ver = plug->version[0] ? plug->version : "-";
  std::string mode_str = format_cls_stream_mode(plug->stream_mode);
  std::string desc = plug->desc.empty() ? "-" : plug->desc;
  std::string help = plug->help;
  std::string path = plug->path;
  bool ts = plug->thread_safe;
  size_t sl = path.find_last_of("/\\");
  std::string lib = (sl == std::string::npos) ? path : path.substr(sl + 1);
  release_plugin_ref(plug, true);

  unsigned char dummy[16] = {0};
  int pr = ProbeClsPlugin(name.c_str(), dummy, (int)sizeof(dummy));

  printf("CLS Plugin : %s\n", name.c_str());
  printf("Library    : %s\n", lib.c_str());
  printf("ID         : %s\n", id.c_str());
  printf("Version    : %s\n", ver.c_str());
  printf("Thread-safe: %s\n", ts ? "yes" : "no");
  printf("Probe      : %s\n", (pr >= 0) ? "yes" : "no");
  printf("Stream mode: %s\n", mode_str.c_str());
  printf("Path       : %s\n", path.c_str());
  printf("Description: %s\n", desc.c_str());
  printf("\nUsage / Options:\n");
  if (!help.empty()) {
    puts(help.c_str());
  } else {
    puts("  (not provided by this plugin)");
  }
  fflush(stdout);
  return 0;
}

extern "C" int ProbeClsPlugin(const char *method_name, const void *buf,
                              int len) {
  if (!buf || len < 0)
    return CLS_ERROR_GENERAL;
  ClsPluginInfo *plug = acquire_plugin_by_name(method_name);
  if (!plug || !plug->main_fn) {
    if (plug)
      release_plugin_ref(plug, true);
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
  ClsProbeContext pctx;
  pctx.buf = (const uint8_t *)buf;
  pctx.len = (size_t)len;
  pctx.pos = 0;
  __atomic_add_fetch(&plug->in_flight, 1, __ATOMIC_ACQ_REL);
  tl_inflight_cls = plug;
  int rc;
  if (plug->thread_safe) {
    rc = plug->main_fn(CLS_PROBE, cls_probe_cb, &pctx);
  } else {
#ifdef FREEARC_WIN
    EnterCriticalSection(&plug->call_cs);
    tl_locked_cls = plug;
    rc = plug->main_fn(CLS_PROBE, cls_probe_cb, &pctx);
    tl_locked_cls = NULL;
    LeaveCriticalSection(&plug->call_cs);
#else
    pthread_mutex_lock(&plug->call_mtx);
    tl_locked_cls = plug;
    rc = plug->main_fn(CLS_PROBE, cls_probe_cb, &pctx);
    tl_locked_cls = NULL;
    pthread_mutex_unlock(&plug->call_mtx);
#endif
  }
  tl_inflight_cls = NULL;
  __atomic_sub_fetch(&plug->in_flight, 1, __ATOMIC_ACQ_REL);
  release_plugin_ref(plug, true);
  if (rc > 100)
    return 100;
  return rc;
}
