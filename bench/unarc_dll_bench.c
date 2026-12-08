/*
 * unarc_dll_bench.c - Minimal Windows CLI host exercising unarc.dll
 * via both Legacy FreeArcExtract() and Modern unarc_run() APIs.
 *
 * Usage:
 *   unarc_dll_bench.exe [--dll <path>] [--api legacy|modern] [--silent] <args...>
 *
 * Example:
 *   unarc_dll_bench.exe --dll .\unarc.dll --api legacy x -o+ -dpD:\out archive.arc
 *   unarc_dll_bench.exe --dll .\unarc.dll --api modern x -o+ -dpD:\out -- archive.arc
 */

#ifndef _WIN32
#  error "unarc_dll_bench.c is intended for Windows (x86_64-w64-mingw32)."
#endif

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static char *wide_to_utf8(const WCHAR *w) {
  if (!w) return NULL;
  int needed = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
  if (needed <= 0) return NULL;
  char *out = (char *)malloc((size_t)needed);
  if (!out) return NULL;
  if (WideCharToMultiByte(CP_UTF8, 0, w, -1, out, needed, NULL, NULL) <= 0) {
    free(out);
    return NULL;
  }
  return out;
}

static WCHAR *utf8_to_wide(const char *s) {
  if (!s) return NULL;
  int needed = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
  if (needed <= 0) return NULL;
  WCHAR *out = (WCHAR *)malloc((size_t)needed * sizeof(WCHAR));
  if (!out) return NULL;
  if (MultiByteToWideChar(CP_UTF8, 0, s, -1, out, needed) <= 0) {
    free(out);
    return NULL;
  }
  return out;
}

static HMODULE load_unarc_dll(const char *explicit_dll) {
  if (explicit_dll && explicit_dll[0]) {
    WCHAR *wpath = utf8_to_wide(explicit_dll);
    if (!wpath) return NULL;
    HMODULE h = LoadLibraryW(wpath);
    free(wpath);
    return h;
  }

  WCHAR mod_dir[32768];
  DWORD n = GetModuleFileNameW(NULL, mod_dir, (DWORD)(sizeof(mod_dir) / sizeof(mod_dir[0])) - 16);
  if (n > 0 && n < (sizeof(mod_dir) / sizeof(mod_dir[0])) - 16) {
    mod_dir[n] = L'\0';
    WCHAR *slash = NULL;
    for (WCHAR *p = mod_dir; *p; p++) {
      if (*p == L'\\' || *p == L'/') slash = p;
    }
    if (slash) {
      wcscpy(slash + 1, L"unarc.dll");
      HMODULE h = LoadLibraryW(mod_dir);
      if (h) return h;
    }
  }
  return LoadLibraryW(L"unarc.dll");
}

static int invoke_legacy_args(pfn_FreeArcExtract fn, int n, char **args) {
  /* Invoke FreeArcExtract(cb, arg0, ..., NULL) with up to 32 arguments. */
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

int main(void) {
  int wargc = 0;
  LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
  if (!wargv || wargc <= 1) {
    fprintf(stderr, "Usage: unarc_dll_bench.exe [--dll <path>] [--api legacy|modern] [--silent] <args...>\n");
    if (wargv) LocalFree(wargv);
    return 2;
  }

  char **utf8_args = (char **)calloc((size_t)wargc, sizeof(char *));
  if (!utf8_args) { LocalFree(wargv); return 2; }
  for (int i = 0; i < wargc; i++) {
    utf8_args[i] = wide_to_utf8(wargv[i]);
    if (!utf8_args[i]) {
      for (int j = 0; j < i; j++) free(utf8_args[j]);
      free(utf8_args);
      LocalFree(wargv);
      return 2;
    }
  }
  LocalFree(wargv);

  const char *dll_path = NULL;
  int use_modern = 0;
  int idx = 1;
  while (idx < wargc) {
    if (strcmp(utf8_args[idx], "--dll") == 0 && idx + 1 < wargc) {
      dll_path = utf8_args[idx + 1];
      idx += 2;
    } else if (strcmp(utf8_args[idx], "--api") == 0 && idx + 1 < wargc) {
      if (_stricmp(utf8_args[idx + 1], "modern") == 0) use_modern = 1;
      else if (_stricmp(utf8_args[idx + 1], "legacy") == 0) use_modern = 0;
      else {
        fprintf(stderr, "ERROR: unknown --api '%s' (expected legacy or modern)\n", utf8_args[idx + 1]);
        return 2;
      }
      idx += 2;
    } else if (strcmp(utf8_args[idx], "--silent") == 0) {
      g_silent = 1;
      idx++;
    } else {
      break;
    }
  }

  if (idx >= wargc) {
    fprintf(stderr, "ERROR: missing unarc command arguments\n");
    return 2;
  }

  HMODULE hDll = load_unarc_dll(dll_path);
  if (!hDll) {
    fprintf(stderr, "ERROR: failed to load unarc.dll (Win32 error=%lu)\n", (unsigned long)GetLastError());
    return 3;
  }

  pfn_FreeArcExtract     fn_legacy   = (pfn_FreeArcExtract)(void *)GetProcAddress(hDll, "FreeArcExtract");
  pfn_UnloadDLL          fn_unload   = (pfn_UnloadDLL)(void *)GetProcAddress(hDll, "UnloadDLL");
  pfn_unarc_run          fn_run      = (pfn_unarc_run)(void *)GetProcAddress(hDll, "unarc_run");
  pfn_unarc_last_error   fn_last_err = (pfn_unarc_last_error)(void *)GetProcAddress(hDll, "unarc_last_error");
  pfn_unarc_error_string fn_err_str  = (pfn_unarc_error_string)(void *)GetProcAddress(hDll, "unarc_error_string");
  pfn_unarc_cleanup      fn_cleanup  = (pfn_unarc_cleanup)(void *)GetProcAddress(hDll, "unarc_cleanup");

  int rc = UNARC_ERR_NOT_IMPLEMENTED;
  int rem_argc = wargc - idx;
  char **rem_argv = &utf8_args[idx];

  if (use_modern) {
    if (!fn_run) {
      fprintf(stderr, "ERROR: unarc_run export not found in DLL\n");
      FreeLibrary(hDll);
      return 4;
    }
    rc = fn_run(rem_argc, (const char *const *)rem_argv, bench_modern_cb, NULL);
    if (rc != UNARC_OK && !g_silent) {
      const char *last = fn_last_err ? fn_last_err() : "";
      const char *desc = fn_err_str ? fn_err_str(rc) : "";
      if (last && last[0]) fprintf(stderr, "DLL error (%d): %s\n", rc, last);
      else fprintf(stderr, "DLL error (%d): %s\n", rc, desc);
    }
    if (fn_cleanup) fn_cleanup();
  } else {
    if (!fn_legacy) {
      fprintf(stderr, "ERROR: FreeArcExtract export not found in DLL\n");
      FreeLibrary(hDll);
      return 4;
    }
    rc = invoke_legacy_args(fn_legacy, rem_argc, rem_argv);
    if (rc != UNARC_OK && !g_silent) {
      const char *last = fn_last_err ? fn_last_err() : "";
      const char *desc = fn_err_str ? fn_err_str(rc) : "";
      if (last && last[0]) fprintf(stderr, "DLL error (%d): %s\n", rc, last);
      else fprintf(stderr, "DLL error (%d): %s\n", rc, desc);
    }
    if (fn_unload) fn_unload();
  }

  if (!g_silent) {
    printf("unarc_dll_bench: api=%s dll=%s rc=%d (%s)\n",
           use_modern ? "modern" : "legacy",
           dll_path ? dll_path : "adjacent",
           rc,
           (rc == UNARC_OK) ? "OK" : "ERROR");
  }

  FreeLibrary(hDll);
  for (int i = 0; i < wargc; i++) free(utf8_args[i]);
  free(utf8_args);
  return (rc == UNARC_OK) ? 0 : (rc < 0 ? -rc : rc);
}

