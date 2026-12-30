/*
 * fpm-metrics - FreeArc Plugin Module (FPM) for command-level metrics export
 *
 * Emits summary metrics on FPM_ARCHIVE_END (including error exits guaranteed by
 * the host) in JSON, JSONL (append history), and/or Prometheus textfile (.prom)
 * format. Does not record per-file details.
 *
 * Uses atomic same-directory temp-file + fsync + rename (MoveFileExW on Win32)
 * for json and prom outputs so scrapers like node_exporter never observe a
 * partial file. Defaults to soft=1 (FPM_ERROR_SOFT) so a metrics write failure
 * never breaks a completed archive operation.
 *
 * Options (passed via --fpm=metrics:<opt1>,<opt2>...):
 *   fmt=json|prom|jsonl  Output format (auto-detected from .prom/.jsonl suffix
 *                        on out= when omitted; default: json)
 *   out=<path>           Destination file (default: <archive>.metrics.<ext>,
 *                        honoring --checksum-stem)
 *   job=<name>           Optional low-cardinality job label/field
 *   label_archive=0|1    Include archive path as Prometheus label (default: 0)
 *   soft=1|0             Warn instead of failing host command on I/O error
 *                        (default: 1)
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "../fpm.h"

namespace {

struct MetricsState {
  std::string fmt; /* "json", "prom", "jsonl" */
  bool fmt_explicit;
  std::string out_path;
  std::string job;
  bool label_archive;
  bool soft;

  /* Captured from FPM_ARCHIVE_BEGIN (may stay empty on early errors) */
  uint32_t begin_flags;
  std::string begin_method;

  MetricsState()
      : fmt("json"), fmt_explicit(false), label_archive(false), soft(true),
        begin_flags(0) {}

  void reset_run() {
    begin_flags = 0;
    begin_method.clear();
  }
};

/* Keyed by host instance pointer so repeated --fpm=metrics:... flags stay
 * isolated even when the OS returns the same shared-library mapping.
 * Heap-allocated on demand (no static C++ destructor) because the host may
 * invoke FPM_ARCHIVE_END from atexit() after dlopen'd __cxa_atexit handlers
 * have already run in LIFO order. */
static std::map<void *, MetricsState> *g_states = NULL;

static std::map<void *, MetricsState> &states() {
  if (!g_states)
    g_states = new std::map<void *, MetricsState>();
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
  while (!s.empty() && (unsigned char)s[0] <= ' ')
    s.erase(0, 1);
  while (!s.empty() && (unsigned char)s[s.size() - 1] <= ' ')
    s.erase(s.size() - 1, 1);
}

static std::string lower_ascii(const std::string &s) {
  std::string out = s;
  for (size_t i = 0; i < out.size(); i++)
    out[i] = (char)tolower((unsigned char)out[i]);
  return out;
}

static bool ends_with_ci(const std::string &s, const char *suffix) {
  size_t slen = strlen(suffix);
  if (s.size() < slen)
    return false;
  std::string tail = lower_ascii(s.substr(s.size() - slen));
  return tail == suffix;
}

static bool parse_strict_bool(const std::string &v, bool &out) {
  std::string lv = lower_ascii(v);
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

static bool parse_params(const char *params, MetricsState &st) {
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
    if (eq == std::string::npos)
      return false;
    std::string k = lower_ascii(tok.substr(0, eq));
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    if (k == "fmt" || k == "format") {
      std::string lv = lower_ascii(v);
      if (lv == "prometheus" || lv == "textfile")
        lv = "prom";
      if (lv != "json" && lv != "prom" && lv != "jsonl")
        return false;
      st.fmt = lv;
      st.fmt_explicit = true;
    } else if (k == "out") {
      if (v.empty())
        return false;
      st.out_path = v;
    } else if (k == "job") {
      st.job = v;
    } else if (k == "label_archive" || k == "label-archive") {
      if (!parse_strict_bool(v, st.label_archive))
        return false;
    } else if (k == "soft") {
      if (!parse_strict_bool(v, st.soft))
        return false;
    } else {
      return false;
    }
  }
  if (!st.fmt_explicit && !st.out_path.empty()) {
    if (ends_with_ci(st.out_path, ".prom"))
      st.fmt = "prom";
    else if (ends_with_ci(st.out_path, ".jsonl"))
      st.fmt = "jsonl";
  }
  return true;
}

static FILE *open_utf8(const char *path, const char *mode) {
  if (!path || !*path)
    return NULL;
#ifdef _WIN32
  int wlen = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
  int mlen = MultiByteToWideChar(CP_UTF8, 0, mode, -1, NULL, 0);
  if (wlen > 0 && mlen > 0) {
    std::vector<wchar_t> wp(wlen), wm(mlen);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, &wp[0], wlen);
    MultiByteToWideChar(CP_UTF8, 0, mode, -1, &wm[0], mlen);
    return _wfopen(&wp[0], &wm[0]);
  }
#endif
  return fopen(path, mode);
}

static void remove_utf8(const char *path) {
  if (!path || !*path)
    return;
#ifdef _WIN32
  int wlen = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
  if (wlen > 0) {
    std::vector<wchar_t> wp(wlen);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, &wp[0], wlen);
    DeleteFileW(&wp[0]);
    return;
  }
  DeleteFileA(path);
#else
  unlink(path);
#endif
}

static bool atomic_replace_utf8(const char *tmp_path, const char *dst_path) {
#ifdef _WIN32
  int wt = MultiByteToWideChar(CP_UTF8, 0, tmp_path, -1, NULL, 0);
  int wd = MultiByteToWideChar(CP_UTF8, 0, dst_path, -1, NULL, 0);
  if (wt > 0 && wd > 0) {
    std::vector<wchar_t> wtmp(wt), wdst(wd);
    MultiByteToWideChar(CP_UTF8, 0, tmp_path, -1, &wtmp[0], wt);
    MultiByteToWideChar(CP_UTF8, 0, dst_path, -1, &wdst[0], wd);
    return MoveFileExW(&wtmp[0], &wdst[0],
                       MOVEFILE_REPLACE_EXISTING |
                           MOVEFILE_WRITE_THROUGH) != 0;
  }
  return MoveFileExA(tmp_path, dst_path,
                     MOVEFILE_REPLACE_EXISTING |
                         MOVEFILE_WRITE_THROUGH) != 0;
#else
  return rename(tmp_path, dst_path) == 0;
#endif
}

static bool write_all_atomic(const std::string &dst, const std::string &data) {
  char pid_buf[32];
#ifdef _WIN32
  snprintf(pid_buf, sizeof(pid_buf), ".tmp.%lu",
           (unsigned long)GetCurrentProcessId());
#else
  snprintf(pid_buf, sizeof(pid_buf), ".tmp.%lu", (unsigned long)getpid());
#endif
  /* Temp file stays in the destination directory to avoid EXDEV on rename(). */
  std::string tmp = dst + pid_buf;
  FILE *fp = open_utf8(tmp.c_str(), "wb");
  if (!fp)
    return false;

  bool ok = (data.empty() ||
             fwrite(data.data(), 1, data.size(), fp) == data.size());
  if (ok && fflush(fp) != 0)
    ok = false;
  if (ok) {
#ifdef _WIN32
    if (_commit(_fileno(fp)) != 0)
      ok = false;
#else
    if (fsync(fileno(fp)) != 0)
      ok = false;
#endif
  }
  if (fclose(fp) != 0)
    ok = false;

  if (!ok || !atomic_replace_utf8(tmp.c_str(), dst.c_str())) {
    remove_utf8(tmp.c_str());
    return false;
  }
  return true;
}

static bool append_all(const std::string &dst, const std::string &data) {
  FILE *fp = open_utf8(dst.c_str(), "ab");
  if (!fp)
    return false;
  bool ok = (data.empty() ||
             fwrite(data.data(), 1, data.size(), fp) == data.size());
  if (ok && fflush(fp) != 0)
    ok = false;
  if (fclose(fp) != 0)
    ok = false;
  return ok;
}

static void append_json_str(std::string &out, const char *s) {
  out.push_back('"');
  for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
    switch (*p) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\b':
      out += "\\b";
      break;
    case '\f':
      out += "\\f";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (*p < 0x20) {
        char ub[8];
        snprintf(ub, sizeof(ub), "\\u%04x", (unsigned)*p);
        out += ub;
      } else {
        out.push_back((char)*p);
      }
      break;
    }
  }
  out.push_back('"');
}

static void append_prom_label_val(std::string &out, const char *s) {
  out.push_back('"');
  for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
    if (*p == '\\')
      out += "\\\\";
    else if (*p == '"')
      out += "\\\"";
    else if (*p == '\n')
      out += "\\n";
    else
      out.push_back((char)*p);
  }
  out.push_back('"');
}

static void append_fmt_u64(std::string &out, const char *prefix, uint64_t val,
                           const std::string &labels) {
  char buf[64];
  out += prefix;
  out += labels;
  snprintf(buf, sizeof(buf), " %llu\n", (unsigned long long)val);
  out += buf;
}

static void append_fmt_i32(std::string &out, const char *prefix, int32_t val,
                           const std::string &labels) {
  char buf[64];
  out += prefix;
  out += labels;
  snprintf(buf, sizeof(buf), " %d\n", (int)val);
  out += buf;
}

static void append_fmt_f64(std::string &out, const char *prefix, double val,
                           const char *fmt, const std::string &labels) {
  char buf[64];
  out += prefix;
  out += labels;
  out.push_back(' ');
  snprintf(buf, sizeof(buf), fmt, val);
  out += buf;
  out.push_back('\n');
}

static std::string cmd_to_str(int32_t cmd) {
  if (cmd >= 32 && cmd < 127)
    return std::string(1, (char)cmd);
  return "";
}

static std::string build_json(const MetricsState &st,
                              const FpmArchiveSummary &sum, int64_t ts,
                              bool pretty) {
  std::string sep = pretty ? ",\n  " : ",";
  std::string out = pretty ? "{\n  " : "{";
  std::string cmd = cmd_to_str(sum.cmd);
  const char *status = (sum.exit_code == 0) ? "ok" : "error";
  bool has_ratio = (sum.total_orig_bytes > 0);
  double ratio = has_ratio ? ((double)sum.total_packed_bytes /
                              (double)sum.total_orig_bytes)
                           : 0.0;
  double dur_sec = (double)sum.elapsed_ms / 1000.0;
  char num[64];

  out += "\"timestamp_unix\":";
  snprintf(num, sizeof(num), "%lld", (long long)ts);
  out += num;

  out += sep + "\"cmd\":";
  append_json_str(out, cmd.c_str());

  out += sep + "\"status\":";
  append_json_str(out, status);

  out += sep + "\"exit_code\":";
  snprintf(num, sizeof(num), "%d", (int)sum.exit_code);
  out += num;

  if (!st.job.empty()) {
    out += sep + "\"job\":";
    append_json_str(out, st.job.c_str());
  }

  out += sep + "\"elapsed_ms\":";
  snprintf(num, sizeof(num), "%llu", (unsigned long long)sum.elapsed_ms);
  out += num;

  out += sep + "\"duration_seconds\":";
  snprintf(num, sizeof(num), "%.3f", dur_sec);
  out += num;

  out += sep + "\"volume_count\":";
  snprintf(num, sizeof(num), "%u", (unsigned)sum.volume_count);
  out += num;

  out += sep + "\"entry_count\":";
  snprintf(num, sizeof(num), "%llu", (unsigned long long)sum.entry_count);
  out += num;

  out += sep + "\"file_count\":";
  snprintf(num, sizeof(num), "%llu", (unsigned long long)sum.file_count);
  out += num;

  out += sep + "\"dir_count\":";
  snprintf(num, sizeof(num), "%llu", (unsigned long long)sum.dir_count);
  out += num;

  out += sep + "\"skipped_count\":";
  snprintf(num, sizeof(num), "%llu", (unsigned long long)sum.skipped_count);
  out += num;

  out += sep + "\"error_count\":";
  snprintf(num, sizeof(num), "%llu", (unsigned long long)sum.error_count);
  out += num;

  out += sep + "\"orig_bytes\":";
  snprintf(num, sizeof(num), "%llu",
           (unsigned long long)sum.total_orig_bytes);
  out += num;

  out += sep + "\"packed_bytes\":";
  snprintf(num, sizeof(num), "%llu",
           (unsigned long long)sum.total_packed_bytes);
  out += num;

  out += sep + "\"ratio\":";
  if (has_ratio) {
    snprintf(num, sizeof(num), "%.6f", ratio);
    out += num;
  } else {
    out += "null";
  }

  out += sep + "\"method\":";
  append_json_str(out, st.begin_method.c_str());

  out += sep + "\"solid\":";
  out += (st.begin_flags & FPM_ARC_FLAG_SOLID) ? "true" : "false";
  out += sep + "\"multivol\":";
  out += (st.begin_flags & FPM_ARC_FLAG_MULTIVOL) ? "true" : "false";
  out += sep + "\"encrypted\":";
  out += (st.begin_flags & FPM_ARC_FLAG_ENCRYPTED) ? "true" : "false";
  out += sep + "\"sfx\":";
  out += (st.begin_flags & FPM_ARC_FLAG_SFX) ? "true" : "false";

  out += sep + "\"archive_path\":";
  append_json_str(out, sum.archive_path ? sum.archive_path : "");

  out += sep + "\"first_volume_path\":";
  append_json_str(out, sum.first_volume_path ? sum.first_volume_path : "");

  out += pretty ? "\n}\n" : "}\n";
  return out;
}

static std::string build_prom(const MetricsState &st,
                              const FpmArchiveSummary &sum, int64_t ts) {
  std::string cmd = cmd_to_str(sum.cmd);
  const char *status = (sum.exit_code == 0) ? "ok" : "error";
  std::string labels = "{cmd=";
  append_prom_label_val(labels, cmd.c_str());
  labels += ",status=";
  append_prom_label_val(labels, status);
  if (!st.job.empty()) {
    labels += ",job=";
    append_prom_label_val(labels, st.job.c_str());
  }
  if (st.label_archive && sum.archive_path && sum.archive_path[0] != '\0') {
    labels += ",archive=";
    append_prom_label_val(labels, sum.archive_path);
  }
  labels.push_back('}');

  std::string out;
  out.reserve(1536);

  out += "# HELP freearc_last_run_timestamp_seconds Unix timestamp of the last FreeArc-c run.\n";
  out += "# TYPE freearc_last_run_timestamp_seconds gauge\n";
  append_fmt_u64(out, "freearc_last_run_timestamp_seconds",
                 ts > 0 ? (uint64_t)ts : 0, labels);

  out += "# HELP freearc_last_run_duration_seconds Wall duration of the last FreeArc-c command in seconds.\n";
  out += "# TYPE freearc_last_run_duration_seconds gauge\n";
  append_fmt_f64(out, "freearc_last_run_duration_seconds",
                 (double)sum.elapsed_ms / 1000.0, "%.3f", labels);

  out += "# HELP freearc_last_run_success Whether the last FreeArc-c command succeeded (1=ok, 0=error).\n";
  out += "# TYPE freearc_last_run_success gauge\n";
  append_fmt_u64(out, "freearc_last_run_success",
                 (sum.exit_code == 0) ? 1 : 0, labels);

  out += "# HELP freearc_last_run_exit_code Exit code of the last FreeArc-c command.\n";
  out += "# TYPE freearc_last_run_exit_code gauge\n";
  append_fmt_i32(out, "freearc_last_run_exit_code", sum.exit_code, labels);

  out += "# HELP freearc_last_run_orig_bytes Uncompressed bytes processed in the last FreeArc-c command.\n";
  out += "# TYPE freearc_last_run_orig_bytes gauge\n";
  append_fmt_u64(out, "freearc_last_run_orig_bytes", sum.total_orig_bytes,
                 labels);

  out += "# HELP freearc_last_run_packed_bytes Archive bytes written or read in the last FreeArc-c command.\n";
  out += "# TYPE freearc_last_run_packed_bytes gauge\n";
  append_fmt_u64(out, "freearc_last_run_packed_bytes", sum.total_packed_bytes,
                 labels);

  if (sum.total_orig_bytes > 0) {
    out += "# HELP freearc_last_run_ratio Packed-to-original byte ratio of the last FreeArc-c command.\n";
    out += "# TYPE freearc_last_run_ratio gauge\n";
    append_fmt_f64(out, "freearc_last_run_ratio",
                   (double)sum.total_packed_bytes /
                       (double)sum.total_orig_bytes,
                   "%.6f", labels);
  }

  out += "# HELP freearc_last_run_entries Total entries emitted in the last FreeArc-c command.\n";
  out += "# TYPE freearc_last_run_entries gauge\n";
  append_fmt_u64(out, "freearc_last_run_entries", sum.entry_count, labels);

  out += "# HELP freearc_last_run_files Non-directory entries in the last FreeArc-c command.\n";
  out += "# TYPE freearc_last_run_files gauge\n";
  append_fmt_u64(out, "freearc_last_run_files", sum.file_count, labels);

  out += "# HELP freearc_last_run_dirs Directory entries in the last FreeArc-c command.\n";
  out += "# TYPE freearc_last_run_dirs gauge\n";
  append_fmt_u64(out, "freearc_last_run_dirs", sum.dir_count, labels);

  out += "# HELP freearc_last_run_skipped Skipped entries in the last FreeArc-c command.\n";
  out += "# TYPE freearc_last_run_skipped gauge\n";
  append_fmt_u64(out, "freearc_last_run_skipped", sum.skipped_count, labels);

  out += "# HELP freearc_last_run_errors Errors recorded in the last FreeArc-c command.\n";
  out += "# TYPE freearc_last_run_errors gauge\n";
  append_fmt_u64(out, "freearc_last_run_errors", sum.error_count, labels);

  out += "# HELP freearc_last_run_volumes Volume count reported for the last FreeArc-c command.\n";
  out += "# TYPE freearc_last_run_volumes gauge\n";
  append_fmt_u64(out, "freearc_last_run_volumes", (uint64_t)sum.volume_count,
                 labels);

  return out;
}

static std::string resolve_out_path(const MetricsState &st, FPM_CALLBACK cb,
                                    void *inst) {
  if (!st.out_path.empty())
    return st.out_path;
  const char *suffix = ".metrics.json";
  if (st.fmt == "prom")
    suffix = ".metrics.prom";
  else if (st.fmt == "jsonl")
    suffix = ".metrics.jsonl";
  char buf[4096];
  strncpy(buf, suffix, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';
  int n = cb(inst, FPM_CB_GET_SIDECAR_PATH, buf, (int64_t)sizeof(buf));
  if (n > 0 && buf[0] != '\0')
    return std::string(buf);
  return "";
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    MetricsState &st = states()[instance];
    st = MetricsState();
    callback(instance, FPM_CB_SET_ID, (void *)"metrics", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Command-level JSON/JSONL/Prometheus textfile metrics exporter",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=metrics[:opt1,opt2,...]\n  fmt=json|jsonl|prom Output format (alias: format)\n  out=<path>          Metrics file path\n  job=<name>          Prometheus job label\n  label_archive=0|1   Include archive label\n  soft=0|1            Treat write errors as warnings (default: 1)", 0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK);
    char params[1024];
    params[0] = '\0';
    int n = callback(instance, FPM_CB_GET_PARAMSTR, params,
                     (int64_t)sizeof(params));
    if (n > 0 && !parse_params(params, st)) {
      callback(instance, FPM_CB_LOG,
               (void *)"invalid option (expected fmt=json|prom|jsonl, "
                       "out=<path>, job=<name>, label_archive=0|1, soft=0|1)",
               FPM_LOG_ERROR);
      erase_state(instance);
      return FPM_ERROR_INVALID_PARAM;
    }
    callback(instance, FPM_CB_SET_SOFT_FAIL, NULL, st.soft ? 1 : 0);
    return FPM_OK;
  }

  case FPM_DONE:
    erase_state(instance);
    return FPM_OK;

  case FPM_ARCHIVE_BEGIN: {
    MetricsState &st = states()[instance];
    st.reset_run();
    const FpmArchiveInfo *info = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &info, 0);
    if (sz >= (int)sizeof(FpmArchiveInfo) && info) {
      st.begin_flags = info->flags;
      if (info->method)
        st.begin_method = info->method;
    }
    return FPM_OK;
  }

  case FPM_ENTRY:
    return FPM_OK;

  case FPM_ARCHIVE_END: {
    MetricsState &st = states()[instance];
    const FpmArchiveSummary *sum = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &sum, 0);
    if (sz < (int)sizeof(FpmArchiveSummary) || !sum)
      return FPM_ERROR_INVALID_PARAM;

    std::string out = resolve_out_path(st, callback, instance);
    if (out.empty()) {
      callback(instance, FPM_CB_LOG,
               (void *)"metrics: cannot resolve output path", FPM_LOG_ERROR);
      st.reset_run();
      return st.soft ? FPM_ERROR_SOFT : FPM_ERROR_IO;
    }

    int64_t ts = (int64_t)time(NULL);
    std::string payload;
    bool ok = false;
    if (st.fmt == "prom") {
      payload = build_prom(st, *sum, ts);
      ok = write_all_atomic(out, payload);
    } else if (st.fmt == "jsonl") {
      payload = build_json(st, *sum, ts, false);
      ok = append_all(out, payload);
    } else {
      payload = build_json(st, *sum, ts, true);
      ok = write_all_atomic(out, payload);
    }

    st.reset_run();
    if (!ok) {
      char err[512];
      snprintf(err, sizeof(err), "metrics: failed to write '%s'", out.c_str());
      callback(instance, FPM_CB_LOG, err, FPM_LOG_ERROR);
      return st.soft ? FPM_ERROR_SOFT : FPM_ERROR_IO;
    }
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}
