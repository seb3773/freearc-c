/*
 * fpm-notify - FreeArc Plugin Module (FPM) for completion & error notifications
 *
 * Fires on FPM_ARCHIVE_END (including error exits with rc != 0). Failures
 * return FPM_ERROR_SOFT by default so an unreachable webhook or missing
 * notify-send binary never fails an archive operation that already succeeded.
 *
 * Options (passed via --fpm=notify:<opt1>,<opt2>...):
 *   on=always|ok|error   When to notify (default: always)
 *   cmd=<command>        Run shell command with FPM_* environment variables
 *                        (no shell interpolation of untrusted archive names)
 *   url=<http(s)://...>  POST JSON summary via curl (http:// or https:// only)
 *   desktop=1|0          Send desktop notification via notify-send (POSIX)
 *   syslog=1|0           Log summary via POSIX syslog (default: 0)
 *   tag=<label>          Optional label prefix in notification message/JSON
 *   soft=1|0             Return FPM_ERROR_SOFT on delivery error (default: 1)
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <string>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <syslog.h>
#include <unistd.h>
#endif

#include "../common/fpm_util.h"
#include "../fpm.h"

namespace {

enum NotifyWhen { WHEN_ALWAYS = 0, WHEN_OK = 1, WHEN_ERROR = 2, WHEN_NEVER = 3 };

struct NotifyState {
  NotifyWhen when;
  std::string cmd;
  std::string url;
  std::string tag;
  bool use_desktop;
  bool use_syslog;
  bool soft;

  NotifyState()
      : when(WHEN_ALWAYS), use_desktop(false), use_syslog(false), soft(true) {}
};

/* Per-instance heap-allocated state (no static C++ destructor): safe when the
 * host invokes FPM_ARCHIVE_END from atexit() after dlopen'd __cxa_atexit
 * handlers have run, and isolates repeated --fpm=notify:... flags. */
static std::map<void *, NotifyState> *g_states = NULL;

static std::map<void *, NotifyState> &states() {
  if (!g_states)
    g_states = new std::map<void *, NotifyState>();
  return *g_states;
}

static void erase_state(void *instance) {
  if (!g_states)
    return;
  g_states->erase(instance);
  if (g_states->empty()) {
    delete g_states;
    g_states = NULL;
  }
}

static void trim_inplace(std::string &s) {
  while (!s.empty() && isspace((unsigned char)s[0]))
    s.erase(0, 1);
  while (!s.empty() && isspace((unsigned char)s[s.size() - 1]))
    s.erase(s.size() - 1, 1);
}

static bool parse_params(const char *params, NotifyState &st) {
  if (!params || !*params)
    return true;
  std::string s(params);
  size_t pos = 0;
  while (pos < s.size()) {
    size_t sep = s.find_first_of(",;", pos);
    std::string tok = (sep == std::string::npos) ? s.substr(pos)
                                                 : s.substr(pos, sep - pos);
    pos = (sep == std::string::npos) ? s.size() : sep + 1;
    trim_inplace(tok);
    if (tok.empty())
      continue;
    size_t eq = tok.find('=');
    if (eq == std::string::npos) {
      if (tok == "desktop")
        st.use_desktop = true;
      else if (tok == "syslog")
        st.use_syslog = true;
      else
        return false;
      continue;
    }
    std::string k = tok.substr(0, eq);
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    if (k == "on" || k == "when") {
      if (v == "ok" || v == "success")
        st.when = WHEN_OK;
      else if (v == "error" || v == "fail" || v == "err")
        st.when = WHEN_ERROR;
      else if (v == "always" || v == "all")
        st.when = WHEN_ALWAYS;
      else if (v == "never" || v == "none" || v == "off")
        st.when = WHEN_NEVER;
      else
        return false;
    } else if (k == "cmd") {
      st.cmd = v;
    } else if (k == "url" || k == "webhook") {
      if (v.compare(0, 7, "http://") != 0 &&
          v.compare(0, 8, "https://") != 0)
        return false;
      st.url = v;
    } else if (k == "tag") {
      st.tag = v;
    } else if (k == "desktop") {
      if (!fpm_util::parse_strict_bool(v, st.use_desktop))
        return false;
    } else if (k == "syslog") {
      if (!fpm_util::parse_strict_bool(v, st.use_syslog))
        return false;
    } else if (k == "soft") {
      if (!fpm_util::parse_strict_bool(v, st.soft))
        return false;
    } else {
      return false;
    }
  }
  return true;
}

static void set_env_kv(const char *k, const char *v) {
#ifdef _WIN32
  std::wstring wk = fpm_util::utf8_to_wide(k ? k : "");
  std::wstring wv = fpm_util::utf8_to_wide(v ? v : "");
  if (!wk.empty())
    SetEnvironmentVariableW(wk.c_str(), v ? wv.c_str() : L"");
#else
  setenv(k, v ? v : "", 1);
#endif
}

static void set_summary_env(const FpmArchiveSummary *s, double ratio,
                            const char *message) {
  char buf[64];
  char cmd_s[2] = {(char)(s->cmd ? s->cmd : '?'), '\0'};
  set_env_kv("FPM_CMD", cmd_s);
  set_env_kv("FPM_ARCHIVE", s->archive_path ? s->archive_path : "");
  set_env_kv("FPM_FIRST_VOLUME",
             s->first_volume_path ? s->first_volume_path : "");
  set_env_kv("FPM_STATUS", s->exit_code == 0 ? "ok" : "error");
  set_env_kv("FPM_MESSAGE", message ? message : "");
  snprintf(buf, sizeof(buf), "%d", (int)s->exit_code);
  set_env_kv("FPM_EXIT_CODE", buf);
  snprintf(buf, sizeof(buf), "%llu", (unsigned long long)s->elapsed_ms);
  set_env_kv("FPM_ELAPSED_MS", buf);
  snprintf(buf, sizeof(buf), "%llu", (unsigned long long)s->entry_count);
  set_env_kv("FPM_ENTRIES", buf);
  snprintf(buf, sizeof(buf), "%llu", (unsigned long long)s->file_count);
  set_env_kv("FPM_FILES", buf);
  snprintf(buf, sizeof(buf), "%llu", (unsigned long long)s->dir_count);
  set_env_kv("FPM_DIRS", buf);
  snprintf(buf, sizeof(buf), "%llu", (unsigned long long)s->skipped_count);
  set_env_kv("FPM_SKIPPED", buf);
  snprintf(buf, sizeof(buf), "%llu", (unsigned long long)s->error_count);
  set_env_kv("FPM_ERRORS", buf);
  snprintf(buf, sizeof(buf), "%llu", (unsigned long long)s->total_orig_bytes);
  set_env_kv("FPM_ORIG_BYTES", buf);
  snprintf(buf, sizeof(buf), "%llu", (unsigned long long)s->total_packed_bytes);
  set_env_kv("FPM_PACKED_BYTES", buf);
  snprintf(buf, sizeof(buf), "%.2f", ratio);
  set_env_kv("FPM_RATIO", buf);
  snprintf(buf, sizeof(buf), "%u", (unsigned)s->volume_count);
  set_env_kv("FPM_VOLUMES", buf);
}

static bool run_cmd_env(const std::string &cmd) {
  return system(cmd.c_str()) == 0;
}

#ifndef _WIN32
static bool run_exec_argv(char *const argv[], const std::string *stdin_data) {
  int pipefd[2] = {-1, -1};
  if (stdin_data && pipe(pipefd) != 0)
    return false;
  pid_t pid = fork();
  if (pid < 0) {
    if (stdin_data) {
      close(pipefd[0]);
      close(pipefd[1]);
    }
    return false;
  }
  if (pid == 0) {
    if (stdin_data) {
      close(pipefd[1]);
      dup2(pipefd[0], STDIN_FILENO);
      close(pipefd[0]);
    }
    execvp(argv[0], argv);
    _exit(127);
  }
  if (stdin_data) {
    close(pipefd[0]);
    sigset_t blockset, oldset;
    sigemptyset(&blockset);
    sigaddset(&blockset, SIGPIPE);
    bool masked = (sigprocmask(SIG_BLOCK, &blockset, &oldset) == 0);
    const char *p = stdin_data->data();
    size_t rem = stdin_data->size();
    while (rem > 0) {
      ssize_t w = write(pipefd[1], p, rem);
      if (w < 0) {
        if (errno == EINTR)
          continue;
        break;
      }
      if (w == 0)
        break;
      p += w;
      rem -= (size_t)w;
    }
    close(pipefd[1]);
    if (masked)
      (void)sigprocmask(SIG_SETMASK, &oldset, NULL);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR)
      return false;
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
#endif

static bool send_webhook(const std::string &url, const std::string &payload) {
#ifdef _WIN32
  /* Webhooks are POSIX-only via curl; README documents Windows skip (soft error). */
  (void)payload;
  (void)url;
  return false;
#else
  char *argv[] = {(char *)"curl",       (char *)"-fsS",
                  (char *)"-m",         (char *)"5",
                  (char *)"-X",         (char *)"POST",
                  (char *)"-H",         (char *)"Content-Type: application/json",
                  (char *)"--data-binary", (char *)"@-",
                  (char *)url.c_str(),  NULL};
  return run_exec_argv(argv, &payload);
#endif
}

static bool send_desktop(const char *title, const char *body, bool is_err) {
#ifdef _WIN32
  (void)title;
  (void)body;
  (void)is_err;
  return false;
#else
  /* Try libnotify.so.4 dynamically first (zero hard dependency, works even
   * without libnotify-bin / notify-send installed). */
  void *ln = dlopen("libnotify.so.4", RTLD_LAZY | RTLD_LOCAL);
  if (ln) {
    typedef int (*p_notify_init)(const char *);
    typedef void (*p_notify_uninit)(void);
    typedef void *(*p_notify_new)(const char *, const char *, const char *);
    typedef void (*p_notify_set_urgency)(void *, int);
    typedef int (*p_notify_show)(void *, void **);
    typedef void (*p_g_object_unref)(void *);

    p_notify_init fn_init = (p_notify_init)dlsym(ln, "notify_init");
    p_notify_uninit fn_uninit = (p_notify_uninit)dlsym(ln, "notify_uninit");
    p_notify_new fn_new = (p_notify_new)dlsym(ln, "notify_notification_new");
    p_notify_set_urgency fn_urg =
        (p_notify_set_urgency)dlsym(ln, "notify_notification_set_urgency");
    p_notify_show fn_show = (p_notify_show)dlsym(ln, "notify_notification_show");
    p_g_object_unref fn_unref = (p_g_object_unref)dlsym(ln, "g_object_unref");

    if (fn_init && fn_uninit && fn_new && fn_show && fn_init("FreeArc-c")) {
      void *notif =
          fn_new(title, body, is_err ? "dialog-error" : "dialog-information");
      bool ok = false;
      if (notif) {
        if (fn_urg)
          fn_urg(notif, is_err ? 2 : 1); /* NOTIFY_URGENCY_CRITICAL / NORMAL */
        ok = (fn_show(notif, NULL) != 0);
        if (fn_unref)
          fn_unref(notif);
      }
      fn_uninit();
      /* Intentionally keep libnotify/GObject mapped until process exit. */
      if (ok)
        return true;
    } else {
      dlclose(ln);
    }
  }

  /* Fallback to notify-send CLI when libnotify.so.4 is unavailable. */
  char *argv[] = {(char *)"notify-send",
                  (char *)"-u",
                  (char *)(is_err ? "critical" : "normal"),
                  (char *)"--",
                  (char *)title,
                  (char *)body,
                  NULL};
  return run_exec_argv(argv, NULL);
#endif
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    NotifyState &g_st = states()[instance];
    g_st = NotifyState();
    callback(instance, FPM_CB_SET_ID, (void *)"notify", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Send completion/error notifications (cmd/webhook/desktop/syslog)",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=notify[:opt1,opt2,...]\n  on=always|ok|error  Trigger condition (alias: when)\n  cmd=<command>       Run shell command with FPM_* env vars\n  url=<url>           POST JSON webhook via curl (alias: webhook)\n  desktop=0|1         libnotify.so.4 / notify-send notification\n  syslog=0|1          Log summary to syslog; tag=<name>; soft=0|1", 0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK);
    std::string param_str, perr;
    if (!fpm_util::get_param_str(callback, instance, 4096, param_str, perr) ||
        (!param_str.empty() && !parse_params(param_str.c_str(), g_st))) {
      callback(instance, FPM_CB_LOG,
               (void *)(!perr.empty()
                            ? perr.c_str()
                            : "invalid option (expected on=always|ok|error, cmd=..., url=http(s)://..., desktop=0|1, syslog=0|1, soft=0|1)"),
               FPM_LOG_ERROR);
      erase_state(instance);
      return FPM_ERROR_INVALID_PARAM;
    }
    callback(instance, FPM_CB_SET_SOFT_FAIL, NULL, g_st.soft ? 1 : 0);
    return FPM_OK;
  }

  case FPM_DONE:
    erase_state(instance);
    return FPM_OK;

  case FPM_ARCHIVE_BEGIN:
  case FPM_ENTRY:
    return FPM_OK;

  case FPM_ARCHIVE_END: {
    NotifyState &g_st = states()[instance];
    const FpmArchiveSummary *s = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &s, 0);
    if (sz < (int)sizeof(FpmArchiveSummary) || !s)
      return FPM_ERROR_INVALID_PARAM;

    bool is_err = (s->exit_code != 0);
    if (g_st.when == WHEN_NEVER)
      return FPM_OK;
    if (g_st.when == WHEN_OK && is_err)
      return FPM_OK;
    if (g_st.when == WHEN_ERROR && !is_err)
      return FPM_OK;

    double ratio = (s->total_orig_bytes > 0)
                       ? (100.0 * (double)s->total_packed_bytes /
                          (double)s->total_orig_bytes)
                       : 0.0;
    const char *arc = (s->archive_path && s->archive_path[0]) ? s->archive_path
                                                              : "(unknown)";
    char title[128];
    snprintf(title, sizeof(title), "%sFreeArc %s (%s)",
             g_st.tag.empty() ? "" : (g_st.tag + " ").c_str(),
             is_err ? "ERROR" : "OK",
             s->cmd ? std::string(1, (char)s->cmd).c_str() : "?");
    char msg[1024];
    snprintf(msg, sizeof(msg),
             "%s rc=%d elapsed=%llums files=%llu dirs=%llu skipped=%llu errors=%llu in=%llu out=%llu ratio=%.2f%%",
             arc, (int)s->exit_code, (unsigned long long)s->elapsed_ms,
             (unsigned long long)s->file_count,
             (unsigned long long)s->dir_count,
             (unsigned long long)s->skipped_count,
             (unsigned long long)s->error_count,
             (unsigned long long)s->total_orig_bytes,
             (unsigned long long)s->total_packed_bytes, ratio);

    bool any_failed = false;
    bool any_sink = !g_st.cmd.empty() || !g_st.url.empty() ||
                    g_st.use_desktop || g_st.use_syslog;

    if (!any_sink) {
      callback(instance, FPM_CB_LOG, msg,
               is_err ? FPM_LOG_ERROR : FPM_LOG_INFO);
      return FPM_OK;
    }

#ifndef _WIN32
    if (g_st.use_syslog) {
      openlog("freearc-c", LOG_PID, LOG_USER);
      syslog(is_err ? LOG_ERR : LOG_INFO, "%s: %s", title, msg);
      closelog();
    }
#endif
    if (g_st.use_desktop) {
      if (!send_desktop(title, msg, is_err)) {
        callback(instance, FPM_CB_LOG,
                 (void *)"desktop notification failed (notify-send unavailable?)",
                 FPM_LOG_WARN);
        any_failed = true;
      }
    }
    if (!g_st.url.empty()) {
      std::string json;
      json.reserve(512);
      char tail[512];
      json += "{\"tag\":";
      fpm_util::append_json_str(json, g_st.tag.c_str());
      snprintf(tail, sizeof(tail),
               ",\"cmd\":\"%c\",\"status\":\"%s\",\"exit_code\":%d,"
               "\"elapsed_ms\":%llu,\"archive\":",
               (char)(s->cmd ? s->cmd : '?'), is_err ? "error" : "ok",
               (int)s->exit_code, (unsigned long long)s->elapsed_ms);
      json += tail;
      fpm_util::append_json_str(json, arc);
      snprintf(tail, sizeof(tail),
               ",\"entries\":%llu,\"files\":%llu,\"dirs\":%llu,"
               "\"skipped\":%llu,\"errors\":%llu,\"orig_bytes\":%llu,"
               "\"packed_bytes\":%llu,\"ratio\":%.2f,\"volumes\":%u,\"text\":",
               (unsigned long long)s->entry_count,
               (unsigned long long)s->file_count,
               (unsigned long long)s->dir_count,
               (unsigned long long)s->skipped_count,
               (unsigned long long)s->error_count,
               (unsigned long long)s->total_orig_bytes,
               (unsigned long long)s->total_packed_bytes, ratio,
               (unsigned)s->volume_count);
      json += tail;
      fpm_util::append_json_str(json, msg);
      json += "}";
      if (!send_webhook(g_st.url, json)) {
        callback(instance, FPM_CB_LOG,
                 (void *)"webhook delivery failed", FPM_LOG_WARN);
        any_failed = true;
      }
    }
    if (!g_st.cmd.empty()) {
      set_summary_env(s, ratio, msg);
      if (!run_cmd_env(g_st.cmd)) {
        callback(instance, FPM_CB_LOG,
                 (void *)"notification command exited non-zero", FPM_LOG_WARN);
        any_failed = true;
      }
    }

    if (any_failed)
      return g_st.soft ? FPM_ERROR_SOFT : FPM_ERROR_GENERAL;
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}
