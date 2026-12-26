#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)

#include <ctype.h>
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
#include <dlfcn.h>
#include <limits.h>
#include <time.h>
#include <unistd.h>
#endif

#include "FpmHost.h"
#include "Version.h"

namespace {

struct FpmLoadedPlugin {
  std::string spec_name;
  std::string params;
  std::string id;
  std::string version;
  std::string desc;
  std::string archive_path;
  int64_t caps;
  int soft_fail;
  int begin_sent;
  const void *event_data;
  uint32_t event_size;
  FPM_MAIN *main_fn;
#ifdef FREEARC_WIN
  HMODULE handle;
#else
  void *handle;
#endif
  FpmLoadedPlugin()
      : caps(0), soft_fail(0), begin_sent(0), event_data(NULL), event_size(0),
        main_fn(NULL), handle(NULL) {}
};

static std::string g_fpm_exe_dir;
static std::string g_fpm_explicit_dir;
static std::vector<std::string> g_fpm_specs;
static std::vector<FpmLoadedPlugin *> g_fpm_plugins;
static int g_fpm_loaded = 0;
static int g_fpm_quiet = 0;
static int g_fpm_stem_naming = 0;
static int g_fpm_end_sent = 0;
static int g_fpm_tap_count = 0;
static int g_fpm_pre_add_count = 0;

static void copy_cstr(char *dst, int64_t cap, const char *src) {
  if (!dst || cap <= 0)
    return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  size_t len = strlen(src);
  if (len >= (size_t)cap)
    len = (size_t)cap - 1;
  memcpy(dst, src, len);
  dst[len] = '\0';
}

static std::string dir_of_path(const std::string &p) {
  size_t sl = p.find_last_of("/\\");
  return (sl == std::string::npos) ? std::string() : p.substr(0, sl);
}

static std::string join_path(const std::string &dir, const std::string &name) {
  if (dir.empty())
    return name;
  char last = dir[dir.size() - 1];
  if (last == '/' || last == '\\')
    return dir + name;
#ifdef FREEARC_WIN
  return dir + "\\" + name;
#else
  return dir + "/" + name;
#endif
}

static bool file_exists_utf8(const std::string &path) {
#ifdef FREEARC_WIN
  int wn = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, NULL, 0);
  if (wn <= 0)
    return false;
  std::wstring wp((size_t)wn, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wp[0], wn);
  DWORD attr = GetFileAttributesW(wp.c_str());
  return (attr != INVALID_FILE_ATTRIBUTES) && !(attr & FILE_ATTRIBUTE_DIRECTORY);
#else
  return access(path.c_str(), R_OK) == 0;
#endif
}

static void split_spec(const std::string &spec, std::string &target,
                       std::string &params) {
  size_t search_from = 0;
  if (spec.size() >= 3 && isalpha((unsigned char)spec[0]) && spec[1] == ':' &&
      (spec[2] == '/' || spec[2] == '\\')) {
    search_from = 2; /* Preserve Windows drive letter */
  }
  size_t colon = spec.find(':', search_from);
  if (colon == std::string::npos) {
    target = spec;
    params.clear();
  } else {
    target = spec.substr(0, colon);
    params = spec.substr(colon + 1);
  }
}

static void resolve_exe_dir_default() {
  if (!g_fpm_exe_dir.empty())
    return;
#ifdef FREEARC_WIN
  wchar_t wbuf[32768];
  DWORD wn = GetModuleFileNameW(NULL, wbuf, 32767);
  if (wn > 0 && wn < 32767) {
    wbuf[wn] = L'\0';
    int n = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, NULL, 0, NULL, NULL);
    if (n > 1) {
      std::string full((size_t)n - 1, '\0');
      WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, &full[0], n, NULL, NULL);
      g_fpm_exe_dir = dir_of_path(full);
    }
  }
#else
  char buf[PATH_MAX];
  ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n > 0) {
    buf[n] = '\0';
    g_fpm_exe_dir = dir_of_path(buf);
  }
#endif
}

static std::string resolve_plugin_path(const std::string &target) {
  if (target.empty())
    return std::string();
  if (target.find('/') != std::string::npos ||
      target.find('\\') != std::string::npos) {
    return file_exists_utf8(target) ? target : std::string();
  }

  std::string lower = target;
  for (size_t i = 0; i < lower.size(); i++)
    lower[i] = (char)tolower((unsigned char)lower[i]);

#ifdef FREEARC_WIN
  const char *ext = ".dll";
#else
  const char *ext = ".so";
#endif
  std::string fname = lower;
  if (fname.compare(0, 4, "fpm-") != 0)
    fname = "fpm-" + fname;
  if (fname.size() < strlen(ext) ||
      fname.compare(fname.size() - strlen(ext), strlen(ext), ext) != 0) {
    fname += ext;
  }

  resolve_exe_dir_default();

  /* Never auto-search CWD for executable plugins. */
  if (!g_fpm_explicit_dir.empty()) {
    std::string p = join_path(g_fpm_explicit_dir, fname);
    if (file_exists_utf8(p))
      return p;
  }
  if (!g_fpm_exe_dir.empty()) {
    std::string p1 = join_path(join_path(g_fpm_exe_dir, "fpm"), fname);
    if (file_exists_utf8(p1))
      return p1;
    std::string p2 = join_path(g_fpm_exe_dir, fname);
    if (file_exists_utf8(p2))
      return p2;
  }
  return std::string();
}

static std::string build_sidecar_path(const std::string &arc_path,
                                      const char *suffix, int stem_naming) {
  std::string base = arc_path.empty() ? std::string("archive") : arc_path;
  if (stem_naming) {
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
  return base + (suffix ? suffix : "");
}

static int __cdecl fpm_host_callback(void *instance, int op, void *ptr,
                                     int64_t n) {
  FpmLoadedPlugin *p = (FpmLoadedPlugin *)instance;
  if (!p)
    return FPM_ERROR_INVALID_PARAM;

  switch (op) {
  case FPM_CB_GET_PARAMSTR:
    copy_cstr((char *)ptr, n, p->params.c_str());
    return (int)p->params.size();

  case FPM_CB_LOG: {
    const char *msg = ptr ? (const char *)ptr : "";
    if (n == FPM_LOG_ERROR) {
      fprintf(stderr, "[fpm:%s] %s\n",
              p->id.empty() ? p->spec_name.c_str() : p->id.c_str(), msg);
    } else if (n == FPM_LOG_WARN) {
      if (!g_fpm_quiet)
        fprintf(stderr, "[fpm:%s] WARNING: %s\n",
                p->id.empty() ? p->spec_name.c_str() : p->id.c_str(), msg);
    } else {
      if (!g_fpm_quiet)
        fprintf(stdout, "[fpm:%s] %s\n",
                p->id.empty() ? p->spec_name.c_str() : p->id.c_str(), msg);
    }
    return FPM_OK;
  }

  case FPM_CB_GET_ARCHIVE_PATH:
    copy_cstr((char *)ptr, n, p->archive_path.c_str());
    return (int)p->archive_path.size();

  case FPM_CB_GET_EXE_DIR:
    resolve_exe_dir_default();
    copy_cstr((char *)ptr, n, g_fpm_exe_dir.c_str());
    return (int)g_fpm_exe_dir.size();

  case FPM_CB_GET_VERSION:
    copy_cstr((char *)ptr, n, FREEARC_C_VERSION);
    return (int)strlen(FREEARC_C_VERSION);

  case FPM_CB_GET_EVENT_DATA:
    if (!ptr || !p->event_data)
      return FPM_ERROR_INVALID_PARAM;
    *(const void **)ptr = p->event_data;
    return (int)p->event_size;

  case FPM_CB_GET_SIDECAR_PATH: {
    if (!ptr || n <= 0)
      return FPM_ERROR_INVALID_PARAM;
    char *buf = (char *)ptr;
    buf[n - 1] = '\0';
    std::string suffix(buf);
    std::string out =
        build_sidecar_path(p->archive_path, suffix.c_str(), g_fpm_stem_naming);
    copy_cstr(buf, n, out.c_str());
    return (int)out.size();
  }

  case FPM_CB_SET_CAPS:
    p->caps = n;
    return FPM_OK;

  case FPM_CB_SET_ID:
    p->id = ptr ? (const char *)ptr : "";
    return FPM_OK;

  case FPM_CB_SET_VERSION:
    p->version = ptr ? (const char *)ptr : "";
    return FPM_OK;

  case FPM_CB_SET_DESC:
    p->desc = ptr ? (const char *)ptr : "";
    return FPM_OK;

  case FPM_CB_SET_SOFT_FAIL:
    p->soft_fail = (n != 0) ? 1 : 0;
    return FPM_OK;

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}

static void close_plugin_handle(FpmLoadedPlugin *p) {
  if (!p)
    return;
  if (p->main_fn)
    (void)p->main_fn(FPM_DONE, fpm_host_callback, p);
  if (p->handle) {
#ifdef FREEARC_WIN
    FreeLibrary(p->handle);
#else
    dlclose(p->handle);
#endif
  }
  delete p;
}

} /* namespace */

extern "C" {

void fpm_host_set_exe_path(const char *argv0) {
  if (!argv0 || !*argv0)
    return;
  std::string d = dir_of_path(argv0);
  if (!d.empty())
    g_fpm_exe_dir = d;
}

void fpm_host_set_dir(const char *dir) {
  g_fpm_explicit_dir = (dir && *dir) ? dir : "";
}

int fpm_host_add_spec(const char *spec) {
  if (!spec || !*spec)
    return FPM_ERROR_INVALID_PARAM;
  g_fpm_specs.push_back(spec);
  return FPM_OK;
}

void fpm_host_clear(void) {
  g_fpm_specs.clear();
}

int fpm_host_has_plugins(void) { return g_fpm_specs.empty() ? 0 : 1; }

int fpm_host_has_arc_tap(void) { return g_fpm_tap_count > 0 ? 1 : 0; }

int fpm_host_has_pre_add(void) { return g_fpm_pre_add_count > 0 ? 1 : 0; }

void fpm_host_set_quiet(int quiet) { g_fpm_quiet = quiet ? 1 : 0; }

void fpm_host_set_stem_naming(int stem) { g_fpm_stem_naming = stem ? 1 : 0; }

uint64_t fpm_host_now_ms(void) {
#ifdef FREEARC_WIN
  return (uint64_t)GetTickCount64();
#else
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
  return 0ULL;
#endif
}

int fpm_host_load_all(void) {
  if (g_fpm_loaded || g_fpm_specs.empty())
    return FPM_OK;
  g_fpm_loaded = 1;
  g_fpm_end_sent = 0;
  g_fpm_tap_count = 0;
  g_fpm_pre_add_count = 0;

  for (size_t i = 0; i < g_fpm_specs.size(); i++) {
    std::string target, params;
    split_spec(g_fpm_specs[i], target, params);
    std::string full_path = resolve_plugin_path(target);
    if (full_path.empty()) {
      fprintf(stderr, "ERROR: FPM plugin '%s' not found (searched %s%s/fpm, exe dir; CWD is never searched)\n",
              target.c_str(),
              g_fpm_explicit_dir.empty() ? "" : (g_fpm_explicit_dir + ", ").c_str(),
              g_fpm_exe_dir.empty() ? "<exe>" : g_fpm_exe_dir.c_str());
      fpm_host_unload_all();
      return FPM_ERROR_IO;
    }

#ifdef FREEARC_WIN
    int wn = MultiByteToWideChar(CP_UTF8, 0, full_path.c_str(), -1, NULL, 0);
    if (wn <= 0) {
      fpm_host_unload_all();
      return FPM_ERROR_IO;
    }
    std::wstring wpath((size_t)wn, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, full_path.c_str(), -1, &wpath[0], wn);
    HMODULE mod = LoadLibraryW(wpath.c_str());
    if (!mod) {
      fprintf(stderr, "ERROR: failed to load FPM plugin '%s'\n", full_path.c_str());
      fpm_host_unload_all();
      return FPM_ERROR_IO;
    }
    FPM_MAIN *fn = (FPM_MAIN *)(void *)GetProcAddress(mod, "FpmMain");
    if (!fn) {
      fprintf(stderr, "ERROR: FPM plugin '%s' does not export FpmMain\n", full_path.c_str());
      FreeLibrary(mod);
      fpm_host_unload_all();
      return FPM_ERROR_INVALID_PARAM;
    }
#else
    void *mod = dlopen(full_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!mod) {
      fprintf(stderr, "ERROR: failed to load FPM plugin '%s': %s\n",
              full_path.c_str(), dlerror());
      fpm_host_unload_all();
      return FPM_ERROR_IO;
    }
    FPM_MAIN *fn = (FPM_MAIN *)dlsym(mod, "FpmMain");
    if (!fn) {
      fprintf(stderr, "ERROR: FPM plugin '%s' does not export FpmMain\n",
              full_path.c_str());
      dlclose(mod);
      fpm_host_unload_all();
      return FPM_ERROR_INVALID_PARAM;
    }
#endif

    FpmLoadedPlugin *p = new FpmLoadedPlugin();
    p->spec_name = target;
    p->params = params;
    p->main_fn = fn;
    p->handle = mod;

    int rc = p->main_fn(FPM_INIT, fpm_host_callback, p);
    if (rc < 0 && rc != FPM_ERROR_NOT_IMPLEMENTED) {
      fprintf(stderr, "ERROR: FPM plugin '%s' FPM_INIT failed (%d)\n",
              full_path.c_str(), rc);
      close_plugin_handle(p);
      fpm_host_unload_all();
      return rc;
    }
    if (p->caps & FPM_CAP_ARC_TAP)
      g_fpm_tap_count++;
    if (p->caps & FPM_CAP_PRE_ADD)
      g_fpm_pre_add_count++;
    g_fpm_plugins.push_back(p);
  }
  return FPM_OK;
}

void fpm_host_unload_all(void) {
  for (size_t i = g_fpm_plugins.size(); i > 0; i--)
    close_plugin_handle(g_fpm_plugins[i - 1]);
  g_fpm_plugins.clear();
  g_fpm_loaded = 0;
  g_fpm_tap_count = 0;
  g_fpm_pre_add_count = 0;
}

static int dispatch_event(int op, const void *payload, uint32_t size,
                          const char *archive_path) {
  if (g_fpm_plugins.empty() || !payload)
    return FPM_OK;
  int hard_err = FPM_OK;
  for (size_t i = 0; i < g_fpm_plugins.size(); i++) {
    FpmLoadedPlugin *p = g_fpm_plugins[i];
    if (!(p->caps & FPM_CAP_HOOK))
      continue;
    if (op == FPM_ARCHIVE_BEGIN && p->begin_sent)
      continue;
    if (archive_path)
      p->archive_path = archive_path;
    p->event_data = payload;
    p->event_size = size;
    int rc = p->main_fn(op, fpm_host_callback, p);
    p->event_data = NULL;
    p->event_size = 0;
    if (op == FPM_ARCHIVE_BEGIN)
      p->begin_sent = 1;
    if (rc == FPM_ACTION_ABORT)
      return FPM_ACTION_ABORT;
    if (rc == FPM_ERROR_SOFT) {
      if (!g_fpm_quiet)
        fprintf(stderr, "[fpm:%s] WARNING: non-fatal plugin error on op %d\n",
                p->id.empty() ? p->spec_name.c_str() : p->id.c_str(), op);
    } else if (rc < 0 && rc != FPM_ERROR_NOT_IMPLEMENTED) {
      if (p->soft_fail) {
        if (!g_fpm_quiet)
          fprintf(stderr, "[fpm:%s] WARNING: hook op %d failed (%d)\n",
                  p->id.empty() ? p->spec_name.c_str() : p->id.c_str(), op,
                  rc);
      } else if (hard_err == FPM_OK) {
        hard_err = rc;
      }
    }
  }
  return hard_err;
}

int fpm_host_archive_begin(const FpmArchiveInfo *info) {
  if (!info)
    return FPM_OK;
  g_fpm_end_sent = 0;
  return dispatch_event(FPM_ARCHIVE_BEGIN, info, info->struct_size,
                        info->archive_path);
}

int fpm_host_entry(const FpmEntryInfo *entry) {
  return entry ? dispatch_event(FPM_ENTRY, entry, entry->struct_size, NULL)
               : FPM_OK;
}

static int dispatch_pre_add(int op, const void *payload, uint32_t size,
                            const char *archive_path) {
  if (g_fpm_pre_add_count <= 0 || !payload)
    return FPM_ACTION_ALLOW;
  int result = FPM_ACTION_ALLOW;
  for (size_t i = 0; i < g_fpm_plugins.size(); i++) {
    FpmLoadedPlugin *p = g_fpm_plugins[i];
    if (!(p->caps & FPM_CAP_PRE_ADD))
      continue;
    if (op == FPM_ARCHIVE_BEGIN && p->begin_sent)
      continue;
    if (archive_path)
      p->archive_path = archive_path;
    p->event_data = payload;
    p->event_size = size;
    int rc = p->main_fn(op, fpm_host_callback, p);
    p->event_data = NULL;
    p->event_size = 0;
    if (op == FPM_ARCHIVE_BEGIN)
      p->begin_sent = 1;
    if (rc == FPM_ACTION_ABORT)
      return FPM_ACTION_ABORT;
    if (rc == FPM_ACTION_STOP)
      return FPM_ACTION_STOP;
    if (rc == FPM_ACTION_SKIP)
      result = FPM_ACTION_SKIP;
    else if (rc == FPM_ERROR_SOFT) {
      if (!g_fpm_quiet)
        fprintf(stderr, "[fpm:%s] WARNING: non-fatal plugin error on op %d\n",
                p->id.empty() ? p->spec_name.c_str() : p->id.c_str(), op);
    } else if (rc < 0 && rc != FPM_ERROR_NOT_IMPLEMENTED) {
      if (p->soft_fail) {
        if (!g_fpm_quiet)
          fprintf(stderr, "[fpm:%s] WARNING: pre-add op %d failed (%d)\n",
                  p->id.empty() ? p->spec_name.c_str() : p->id.c_str(), op,
                  rc);
      } else {
        return rc;
      }
    }
  }
  return result;
}

int fpm_host_pre_add_begin(const FpmArchiveInfo *info) {
  if (!info)
    return FPM_ACTION_ALLOW;
  g_fpm_end_sent = 0;
  return dispatch_pre_add(FPM_ARCHIVE_BEGIN, info, info->struct_size,
                          info->archive_path);
}

int fpm_host_pre_add_entry(const FpmEntryInfo *entry) {
  return entry ? dispatch_pre_add(FPM_ENTRY, entry, entry->struct_size, NULL)
               : FPM_ACTION_ALLOW;
}

int fpm_host_archive_end(const FpmArchiveSummary *summary) {
  if (!summary || g_fpm_end_sent)
    return FPM_OK;
  g_fpm_end_sent = 1;
  int rc = dispatch_event(FPM_ARCHIVE_END, summary, summary->struct_size,
                          summary->archive_path);
  for (size_t i = 0; i < g_fpm_plugins.size(); i++)
    g_fpm_plugins[i]->begin_sent = 0;
  return rc;
}

int fpm_host_arc_bytes(const void *data, uint64_t len, uint32_t volume_index,
                       uint64_t offset) {
  if (g_fpm_tap_count <= 0 || !data || len == 0)
    return FPM_OK;
  FpmArcBytes ab;
  ab.struct_size = (uint32_t)sizeof(ab);
  ab.volume_index = volume_index;
  ab.offset = offset;
  ab.len = len;
  ab.data = data;
  int hard_err = FPM_OK;
  for (size_t i = 0; i < g_fpm_plugins.size(); i++) {
    FpmLoadedPlugin *p = g_fpm_plugins[i];
    if (!(p->caps & FPM_CAP_ARC_TAP))
      continue;
    p->event_data = &ab;
    p->event_size = ab.struct_size;
    int rc = p->main_fn(FPM_ARC_BYTES, fpm_host_callback, p);
    p->event_data = NULL;
    p->event_size = 0;
    if (rc < 0 && rc != FPM_ERROR_NOT_IMPLEMENTED && rc != FPM_ERROR_SOFT &&
        !p->soft_fail && hard_err == FPM_OK) {
      hard_err = rc;
    }
  }
  return hard_err;
}

void fpm_host_notify_error_exit(int cmd, const char *archive_path,
                                uint64_t start_ms, int exit_code) {
  if (!fpm_host_has_plugins() || g_fpm_end_sent)
    return;
  if (!g_fpm_loaded) {
    if (fpm_host_load_all() != 0)
      return;
  }
  uint64_t now_ms = fpm_host_now_ms();
  FpmArchiveSummary sum;
  memset(&sum, 0, sizeof(sum));
  sum.struct_size = (uint32_t)sizeof(sum);
  sum.cmd = (int32_t)cmd;
  sum.exit_code = exit_code ? exit_code : 1;
  sum.error_count = 1;
  sum.elapsed_ms = (start_ms > 0 && now_ms >= start_ms) ? (now_ms - start_ms) : 0;
  sum.archive_path = archive_path ? archive_path : "";
  sum.first_volume_path = sum.archive_path;
  (void)fpm_host_archive_end(&sum);
  fpm_host_unload_all();
}

} /* extern "C" */

#endif /* FREEARC_ENABLE_FPM && !FREEARC_SFX && !FREEARC_LIBRARY */
