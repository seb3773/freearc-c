/*
 * unarc_lib_bench.c - Minimal Linux CLI host exercising libunarc.so
 * via Legacy FreeArcExtract() and Modern unarc_run() APIs.
 *
 * Usage:
 *   unarc_lib_bench [--lib <path>] [--api legacy|modern] [--silent] <args...>
 */

#ifdef _WIN32
#  error "unarc_lib_bench.c is intended for POSIX/Linux hosts (use unarc_dll_bench.c on Windows)."
#endif

#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define UNARC_STATIC
#include "../src/unarc.h"

typedef int (*pfn_FreeArcExtract)(unarc_legacy_callback callback, ...);
typedef void (UNARC_CALL *pfn_UnloadDLL)(void);
typedef int (UNARC_CALL *pfn_unarc_run)(int argc, const char *const *argv, unarc_callback callback, void *userdata);
typedef const char * (UNARC_CALL *pfn_unarc_last_error)(void);
typedef const char * (UNARC_CALL *pfn_unarc_error_string)(int errcode);
typedef void (UNARC_CALL *pfn_unarc_cleanup)(void);

static int g_silent = 0;

static int UNARC_CALL bench_legacy_cb(char *what, unarc_number int1, unarc_number int2, char *str) {
  (void)int1;
  (void)int2;
  if (!what) return 1;
  if (strcmp(what, "overwrite?") == 0) return 'a';
  if (strcmp(what, "password?") == 0)  return 'n';
  if (strcmp(what, "error") == 0) {
    if (!g_silent && str && str[0]) fprintf(stderr, "%s\n", str);
    return 1;
  }
  return 1;
}

static int UNARC_CALL bench_modern_cb(
    const char *what, int64_t p1, int64_t p2, char *str, size_t cap, void *ud) {
  (void)p1;
  (void)p2;
  (void)cap;
  (void)ud;
  if (!what) return 0;
  if (strcmp(what, "overwrite?") == 0) return 'a';
  if (strcmp(what, "password?") == 0)  return 'n';
  if (strcmp(what, "error") == 0) {
    if (!g_silent && str && str[0]) fprintf(stderr, "%s\n", str);
    return 0;
  }
  return 0;
}

static void *load_unarc_so(const char *explicit_path) {
  if (explicit_path && explicit_path[0]) {
    return dlopen(explicit_path, RTLD_NOW);
  }
  char exe_path[PATH_MAX];
  ssize_t n = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
  if (n > 0) {
    exe_path[n] = '\0';
    char *slash = strrchr(exe_path, '/');
    if (slash) {
      size_t prefix = (size_t)(slash - exe_path) + 1;
      if (prefix + strlen("libunarc.so") + 1 < sizeof(exe_path)) {
        memcpy(slash + 1, "libunarc.so", strlen("libunarc.so") + 1);
        void *h = dlopen(exe_path, RTLD_NOW);
        if (h) return h;
      }
    }
  }
  return dlopen("libunarc.so", RTLD_NOW);
}

static int invoke_legacy_args(pfn_FreeArcExtract fn, int n, char **args) {
  const char *a[33];
  if (n > 32) return UNARC_ERR_GENERAL;
  for (int i = 0; i < n; i++) a[i] = args[i];
  for (int i = n; i < 33; i++) a[i] = NULL;
  return fn(bench_legacy_cb,
            a[0],  a[1],  a[2],  a[3],  a[4],  a[5],  a[6],  a[7],
            a[8],  a[9],  a[10], a[11], a[12], a[13], a[14], a[15],
            a[16], a[17], a[18], a[19], a[20], a[21], a[22], a[23],
            a[24], a[25], a[26], a[27], a[28], a[29], a[30], a[31],
            NULL);
}

int main(int argc, char **argv) {
  if (argc <= 1) {
    fprintf(stderr, "Usage: unarc_lib_bench [--lib <path>] [--api legacy|modern] [--silent] <args...>\n");
    return 2;
  }

  const char *lib_path = NULL;
  int use_modern = 0;
  int idx = 1;
  while (idx < argc) {
    if (strcmp(argv[idx], "--lib") == 0 && idx + 1 < argc) {
      lib_path = argv[idx + 1];
      idx += 2;
    } else if (strcmp(argv[idx], "--api") == 0 && idx + 1 < argc) {
      if (strcasecmp(argv[idx + 1], "modern") == 0) use_modern = 1;
      else if (strcasecmp(argv[idx + 1], "legacy") == 0) use_modern = 0;
      else {
        fprintf(stderr, "ERROR: unknown --api '%s' (expected legacy or modern)\n", argv[idx + 1]);
        return 2;
      }
      idx += 2;
    } else if (strcmp(argv[idx], "--silent") == 0) {
      g_silent = 1;
      idx++;
    } else {
      break;
    }
  }

  if (idx >= argc) {
    fprintf(stderr, "ERROR: missing unarc command arguments\n");
    return 2;
  }

  void *h = load_unarc_so(lib_path);
  if (!h) {
    fprintf(stderr, "ERROR: failed to load libunarc.so: %s\n", dlerror());
    return 3;
  }

  pfn_FreeArcExtract     fn_legacy   = (pfn_FreeArcExtract)dlsym(h, "FreeArcExtract");
  pfn_UnloadDLL          fn_unload   = (pfn_UnloadDLL)dlsym(h, "UnloadDLL");
  pfn_unarc_run          fn_run      = (pfn_unarc_run)dlsym(h, "unarc_run");
  pfn_unarc_last_error   fn_last_err = (pfn_unarc_last_error)dlsym(h, "unarc_last_error");
  pfn_unarc_error_string fn_err_str  = (pfn_unarc_error_string)dlsym(h, "unarc_error_string");
  pfn_unarc_cleanup      fn_cleanup  = (pfn_unarc_cleanup)dlsym(h, "unarc_cleanup");

  int rc = UNARC_ERR_NOT_IMPLEMENTED;
  int rem_argc = argc - idx;
  char **rem_argv = &argv[idx];

  if (use_modern) {
    if (!fn_run) {
      fprintf(stderr, "ERROR: unarc_run symbol not found in library\n");
      dlclose(h);
      return 4;
    }
    rc = fn_run(rem_argc, (const char *const *)rem_argv, bench_modern_cb, NULL);
    if (rc != UNARC_OK && !g_silent) {
      const char *last = fn_last_err ? fn_last_err() : "";
      const char *desc = fn_err_str ? fn_err_str(rc) : "";
      if (last && last[0]) fprintf(stderr, "libunarc error (%d): %s\n", rc, last);
      else fprintf(stderr, "libunarc error (%d): %s\n", rc, desc);
    }
    if (fn_cleanup) fn_cleanup();
  } else {
    if (!fn_legacy) {
      fprintf(stderr, "ERROR: FreeArcExtract symbol not found in library\n");
      dlclose(h);
      return 4;
    }
    rc = invoke_legacy_args(fn_legacy, rem_argc, rem_argv);
    if (rc != UNARC_OK && !g_silent) {
      const char *last = fn_last_err ? fn_last_err() : "";
      const char *desc = fn_err_str ? fn_err_str(rc) : "";
      if (last && last[0]) fprintf(stderr, "libunarc error (%d): %s\n", rc, last);
      else fprintf(stderr, "libunarc error (%d): %s\n", rc, desc);
    }
    if (fn_unload) fn_unload();
  }

  if (!g_silent) {
    printf("unarc_lib_bench: api=%s lib=%s rc=%d (%s)\n",
           use_modern ? "modern" : "legacy",
           lib_path ? lib_path : "adjacent",
           rc,
           (rc == UNARC_OK) ? "OK" : "ERROR");
  }

  dlclose(h);
  return (rc == UNARC_OK) ? 0 : (rc < 0 ? -rc : rc);
}

