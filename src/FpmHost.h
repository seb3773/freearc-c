#ifndef FREEARC_FPM_HOST_H
#define FREEARC_FPM_HOST_H

#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)

#include <stdint.h>
#include "../fpm/fpm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Configure FPM search and plugin specs from CLI options.
 * Short plugin names are NEVER searched in CWD (only explicit --fpm-dir
 * or <exe_dir>/fpm and <exe_dir>). */
void fpm_host_set_exe_path(const char *argv0);
void fpm_host_set_dir(const char *dir);
int  fpm_host_add_spec(const char *spec); /* "<name|path>[:<params>]" */
void fpm_host_clear(void);
int  fpm_host_has_plugins(void);
void fpm_host_set_quiet(int quiet);
void fpm_host_set_stem_naming(int stem);

/* Returns monotonic wall clock in milliseconds. */
uint64_t fpm_host_now_ms(void);

/* Load requested plugins lazily (no-op if none specified).
 * Returns 0 on success, negative on hard failure. */
int  fpm_host_load_all(void);
void fpm_host_unload_all(void);

/* Lifecycle dispatch (all no-ops returning 0 when no plugins are loaded). */
int  fpm_host_archive_begin(const FpmArchiveInfo *info);
int  fpm_host_entry(const FpmEntryInfo *entry);
int  fpm_host_archive_end(const FpmArchiveSummary *summary);
void fpm_host_notify_error_exit(int cmd, const char *archive_path,
                                uint64_t start_ms, int exit_code);

#ifdef __cplusplus
}
#endif

#else /* FPM disabled (SFX, libunarc, or built without FREEARC_ENABLE_FPM) */

#define fpm_host_set_exe_path(a)   ((void)0)
#define fpm_host_set_dir(d)        ((void)0)
#define fpm_host_add_spec(s)       (0)
#define fpm_host_clear()           ((void)0)
#define fpm_host_has_plugins()     (0)
#define fpm_host_set_quiet(q)      ((void)0)
#define fpm_host_set_stem_naming(s) ((void)0)
#define fpm_host_now_ms()          (0ULL)
#define fpm_host_load_all()        (0)
#define fpm_host_unload_all()      ((void)0)
#define fpm_host_archive_begin(i)  (0)
#define fpm_host_entry(e)          (0)
#define fpm_host_archive_end(s)    (0)
#define fpm_host_notify_error_exit(c, a, t, rc) ((void)0)

#endif

#endif /* FREEARC_FPM_HOST_H */

