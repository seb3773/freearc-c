/*
 * fpm-filehash - FreeArc Plugin Module (FPM) for per-file BLAKE3 / SHA-256 lists
 *
 * Writes GNU/b3sum-compatible sidecar checksum files listing every archived file:
 *   <archive>.files.b3       (BLAKE3, 256-bit)
 *   <archive>.files.sha256   (SHA-256, 256-bit)
 * Honoring --checksum-stem yields <stem>.files.b3 / <stem>.files.sha256.
 *
 * On extraction (unarc x/e), verifies extracted files (skipping FPM_STATUS_SKIPPED
 * such as -n and FPM_STATUS_ERROR) against the sidecar in constant time.
 *
 * Options (passed via --fpm=filehash:<opt1>,<opt2>...):
 *   alg=blake3|sha256|both     Hash algorithm(s) (default: blake3)
 *   out=<path>                 Explicit sidecar path (single algorithm)
 *   stem=1|0                   Override --checksum-stem for default sidecar name
 *   on_mismatch=error|warn|abort  Action on verification mismatch (default: error)
 *   optional=1|0               Missing sidecar on extract logs info only (default: 0)
 *   strict=1|0                 Treat extracted file missing from sidecar as mismatch (default: 0)
 */
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "../common/b3.h"
#include "../common/sha256.h"
#include "../fpm.h"

namespace {

enum OnMismatch { MM_ERROR = 0, MM_WARN = 1, MM_ABORT = 2 };

struct FileHashState {
  bool do_blake3;
  bool do_sha256;
  std::string out_path;
  int stem_override; /* -1 = follow host --checksum-stem, 0 = off, 1 = on */
  OnMismatch on_mismatch;
  bool optional_sidecar;
  bool strict;
  bool write_mode;
  bool verify_mode;
  bool failed;
  bool b3_loaded;
  bool sha_loaded;
  std::string b3_path;
  std::string sha_path;
  FILE *fp_b3;
  FILE *fp_sha;
  std::map<std::string, std::string> expect_b3;
  std::map<std::string, std::string> expect_sha;
  std::vector<uint8_t> io_buf;
  uint64_t hashed_files;
  uint64_t ok_files;
  uint64_t mismatch_files;
  uint64_t missing_files;
  uint64_t skipped_files;
  uint64_t unreadable_files;

  FileHashState()
      : do_blake3(true), do_sha256(false), stem_override(-1),
        on_mismatch(MM_ERROR), optional_sidecar(false), strict(false),
        write_mode(false), verify_mode(false), failed(false), b3_loaded(false),
        sha_loaded(false), fp_b3(NULL), fp_sha(NULL), hashed_files(0),
        ok_files(0), mismatch_files(0), missing_files(0), skipped_files(0),
        unreadable_files(0) {}

  void close_files() {
    if (fp_b3) {
      fclose(fp_b3);
      fp_b3 = NULL;
    }
    if (fp_sha) {
      fclose(fp_sha);
      fp_sha = NULL;
    }
  }

  void reset_run() {
    close_files();
    write_mode = false;
    verify_mode = false;
    failed = false;
    b3_loaded = false;
    sha_loaded = false;
    b3_path.clear();
    sha_path.clear();
    expect_b3.clear();
    expect_sha.clear();
    hashed_files = 0;
    ok_files = 0;
    mismatch_files = 0;
    missing_files = 0;
    skipped_files = 0;
    unreadable_files = 0;
  }
};

/* Per-instance heap-allocated state (no static C++ destructor): safe when the
 * host invokes FPM_ARCHIVE_END from atexit() after dlopen'd __cxa_atexit
 * handlers have run, and isolates repeated --fpm=filehash:... flags. */
static std::map<void *, FileHashState> *g_states = NULL;

static std::map<void *, FileHashState> &states() {
  if (!g_states)
    g_states = new std::map<void *, FileHashState>();
  return *g_states;
}

static void erase_state(void *instance) {
  if (!g_states)
    return;
  std::map<void *, FileHashState>::iterator it = g_states->find(instance);
  if (it != g_states->end()) {
    it->second.reset_run();
    g_states->erase(it);
  }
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

static bool parse_bool(const std::string &v, bool fallback) {
  if (v == "1" || v == "true" || v == "yes" || v == "on")
    return true;
  if (v == "0" || v == "false" || v == "no" || v == "off")
    return false;
  return fallback;
}

static bool parse_params(const char *params, FileHashState &st) {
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
      if (tok == "blake3" || tok == "b3") {
        st.do_blake3 = true;
        st.do_sha256 = false;
      } else if (tok == "sha256" || tok == "sha") {
        st.do_blake3 = false;
        st.do_sha256 = true;
      } else if (tok == "both") {
        st.do_blake3 = true;
        st.do_sha256 = true;
      } else if (tok == "stem") {
        st.stem_override = 1;
      } else if (tok == "optional") {
        st.optional_sidecar = true;
      } else if (tok == "strict") {
        st.strict = true;
      }
      continue;
    }
    std::string k = tok.substr(0, eq);
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    if (k == "alg" || k == "algo") {
      if (v == "blake3" || v == "b3") {
        st.do_blake3 = true;
        st.do_sha256 = false;
      } else if (v == "sha256" || v == "sha") {
        st.do_blake3 = false;
        st.do_sha256 = true;
      } else if (v == "both") {
        st.do_blake3 = true;
        st.do_sha256 = true;
      } else {
        return false;
      }
    } else if (k == "out" || k == "file") {
      st.out_path = v;
    } else if (k == "stem") {
      st.stem_override = parse_bool(v, false) ? 1 : 0;
    } else if (k == "on_mismatch") {
      if (v == "error" || v == "fail")
        st.on_mismatch = MM_ERROR;
      else if (v == "warn")
        st.on_mismatch = MM_WARN;
      else if (v == "abort")
        st.on_mismatch = MM_ABORT;
      else
        return false;
    } else if (k == "optional") {
      st.optional_sidecar = parse_bool(v, st.optional_sidecar);
    } else if (k == "strict") {
      st.strict = parse_bool(v, st.strict);
    }
  }
  return true;
}

static FILE *open_utf8(const std::string &path, const char *mode) {
#ifdef _WIN32
  int wn = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, NULL, 0);
  if (wn <= 1)
    return NULL;
  std::wstring wp((size_t)wn - 1, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wp[0], wn);
  std::wstring wm;
  for (const char *p = mode; *p; p++)
    wm.push_back((wchar_t)*p);
  return _wfopen(wp.c_str(), wm.c_str());
#else
  return fopen(path.c_str(), mode);
#endif
}

static void remove_utf8(const std::string &path) {
  if (path.empty())
    return;
#ifdef _WIN32
  int wn = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, NULL, 0);
  if (wn > 1) {
    std::wstring wp((size_t)wn - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wp[0], wn);
    DeleteFileW(wp.c_str());
  }
#else
  unlink(path.c_str());
#endif
}

static std::string sidecar_path_for(FPM_CALLBACK cb, void *inst,
                                    const FpmArchiveInfo *info,
                                    const char *suffix,
                                    const FileHashState &st, bool allow_out) {
  if (allow_out && !st.out_path.empty())
    return st.out_path;
  if (st.stem_override < 0) {
    char buf[4096];
    strncpy(buf, suffix, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    int n = cb(inst, FPM_CB_GET_SIDECAR_PATH, buf, (int64_t)sizeof(buf));
    if (n > 0)
      return std::string(buf);
  }
  std::string base = (info && info->archive_path && info->archive_path[0])
                         ? info->archive_path
                         : "archive";
  bool use_stem = (st.stem_override == 1) ||
                  (st.stem_override < 0 && info &&
                   (info->flags & FPM_ARC_FLAG_STEM_NAME) != 0);
  if (use_stem) {
    size_t sl = base.find_last_of("/\\");
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos && (sl == std::string::npos || dot > sl)) {
      std::string ext = base.substr(dot);
      if (ext.size() == 4 &&
          (ext[1] == 'a' || ext[1] == 'A') &&
          (ext[2] == 'r' || ext[2] == 'R') &&
          (ext[3] == 'c' || ext[3] == 'C')) {
        base.resize(dot);
      }
    }
  }
  return base + suffix;
}

static std::string normalize_rel(const char *p) {
  if (!p)
    return "";
  std::string s(p);
  for (size_t i = 0; i < s.size(); i++)
    if (s[i] == '\\')
      s[i] = '/';
  while (s.size() >= 2 && s[0] == '.' && s[1] == '/')
    s.erase(0, 2);
  return s;
}

static bool needs_gnu_escape(const std::string &s) {
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '\\' || s[i] == '\n' || s[i] == '\r')
      return true;
  }
  return false;
}

static std::string gnu_escape(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 4);
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '\\')
      out += "\\\\";
    else if (s[i] == '\n')
      out += "\\n";
    else if (s[i] == '\r')
      out += "\\r";
    else
      out.push_back(s[i]);
  }
  return out;
}

static std::string gnu_unescape(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '\\' && i + 1 < s.size()) {
      char nx = s[++i];
      if (nx == 'n')
        out.push_back('\n');
      else if (nx == 'r')
        out.push_back('\r');
      else
        out.push_back(nx);
    } else {
      out.push_back(s[i]);
    }
  }
  return out;
}

static void write_hash_line(FILE *fp, const char *hex, const std::string &rel) {
  if (needs_gnu_escape(rel)) {
    std::string esc = gnu_escape(rel);
    fprintf(fp, "\\%s  %s\n", hex, esc.c_str());
  } else {
    fprintf(fp, "%s  %s\n", hex, rel.c_str());
  }
}

static bool is_hex64(const std::string &s) {
  if (s.size() != 64)
    return false;
  for (size_t i = 0; i < 64; i++) {
    if (!isxdigit((unsigned char)s[i]))
      return false;
  }
  return true;
}

static bool consttime_eq_hex(const std::string &a, const std::string &b) {
  if (a.size() != b.size())
    return false;
  unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); i++) {
    unsigned char ca = (unsigned char)tolower((unsigned char)a[i]);
    unsigned char cb = (unsigned char)tolower((unsigned char)b[i]);
    diff |= (unsigned char)(ca ^ cb);
  }
  return diff == 0;
}

static bool load_checksum_file(const std::string &path,
                               std::map<std::string, std::string> &out) {
  FILE *fp = open_utf8(path, "rb");
  if (!fp)
    return false;
  std::string line;
  char buf[4096];
  while (fgets(buf, sizeof(buf), fp)) {
    line += buf;
    if (!line.empty() && line[line.size() - 1] != '\n' && !feof(fp))
      continue;
    while (!line.empty() &&
           (line[line.size() - 1] == '\n' || line[line.size() - 1] == '\r'))
      line.resize(line.size() - 1);
    if (line.empty() || line[0] == '#') {
      line.clear();
      continue;
    }
    bool escaped = false;
    size_t pos = 0;
    if (line[0] == '\\') {
      escaped = true;
      pos = 1;
    }
    if (line.size() >= pos + 66 &&
        (line[pos + 64] == ' ' || line[pos + 64] == '\t') &&
        (line[pos + 65] == ' ' || line[pos + 65] == '*')) {
      std::string hex = line.substr(pos, 64);
      if (is_hex64(hex)) {
        std::string fn = line.substr(pos + 66);
        if (escaped)
          fn = gnu_unescape(fn);
        for (size_t i = 0; i < hex.size(); i++)
          hex[i] = (char)tolower((unsigned char)hex[i]);
        out[normalize_rel(fn.c_str())] = hex;
      }
    }
    line.clear();
  }
  fclose(fp);
  return true;
}

static bool hash_file(const char *disk_path, bool want_b3, bool want_sha,
                      std::vector<uint8_t> &io_buf, char b3_hex[65],
                      char sha_hex[65]) {
  FILE *fp = open_utf8(disk_path, "rb");
  if (!fp)
    return false;
  if (io_buf.size() < 256 * 1024)
    io_buf.resize(256 * 1024);

  fpm_b3::B3Hasher b3;
  fpm_sha256::Sha256Hasher sha;
  if (want_b3)
    b3.reset();
  if (want_sha)
    sha.reset();

  size_t nr;
  while ((nr = fread(&io_buf[0], 1, io_buf.size(), fp)) > 0) {
    if (want_b3)
      b3.update(&io_buf[0], nr);
    if (want_sha)
      sha.update(&io_buf[0], nr);
  }
  int err = ferror(fp);
  fclose(fp);
  if (err)
    return false;

  if (want_b3) {
    uint8_t d[32];
    b3.finalize(d);
    fpm_b3::to_hex(d, 32, b3_hex);
  }
  if (want_sha) {
    uint8_t d[32];
    sha.finalize(d);
    fpm_b3::to_hex(d, 32, sha_hex);
  }
  return true;
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    FileHashState &g_st = states()[instance];
    g_st.reset_run();
    g_st = FileHashState();
    callback(instance, FPM_CB_SET_ID, (void *)"filehash", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Per-file BLAKE3 / SHA-256 sidecar writer and verifier",
             0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK);
    char params[1024];
    params[0] = '\0';
    int n = callback(instance, FPM_CB_GET_PARAMSTR, params,
                     (int64_t)sizeof(params));
    if (n > 0 && !parse_params(params, g_st)) {
      callback(instance, FPM_CB_LOG,
               (void *)"invalid option (expected alg=blake3|sha256|both, on_mismatch=error|warn|abort)",
               FPM_LOG_ERROR);
      erase_state(instance);
      return FPM_ERROR_INVALID_PARAM;
    }
    return FPM_OK;
  }

  case FPM_DONE:
    erase_state(instance);
    return FPM_OK;

  case FPM_ARCHIVE_BEGIN: {
    FileHashState &g_st = states()[instance];
    const FpmArchiveInfo *info = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &info, 0);
    if (sz < (int)sizeof(FpmArchiveInfo) || !info)
      return FPM_ERROR_INVALID_PARAM;

    g_st.reset_run();
    bool single_alg = !(g_st.do_blake3 && g_st.do_sha256);
    g_st.b3_path = sidecar_path_for(callback, instance, info, ".files.b3", g_st,
                                    single_alg);
    g_st.sha_path = sidecar_path_for(callback, instance, info, ".files.sha256",
                                     g_st, single_alg);
    g_st.write_mode = (info->cmd == 'a' || info->cmd == 'm' ||
                       info->cmd == 'M' || info->cmd == 'u' ||
                       info->cmd == 'f');
    g_st.verify_mode = (info->cmd == 'x' || info->cmd == 'e');

    if (g_st.write_mode) {
      if (g_st.do_blake3) {
        g_st.fp_b3 = open_utf8(g_st.b3_path, "wb");
        if (!g_st.fp_b3) {
          g_st.failed = true;
          std::string msg = "cannot open output file: " + g_st.b3_path;
          callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_ERROR);
          return FPM_ERROR_IO;
        }
      }
      if (g_st.do_sha256) {
        g_st.fp_sha = open_utf8(g_st.sha_path, "wb");
        if (!g_st.fp_sha) {
          g_st.failed = true;
          g_st.close_files();
          if (g_st.do_blake3)
            remove_utf8(g_st.b3_path);
          std::string msg = "cannot open output file: " + g_st.sha_path;
          callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_ERROR);
          return FPM_ERROR_IO;
        }
      }
    } else if (g_st.verify_mode) {
      bool any_loaded = false;
      if (g_st.do_blake3) {
        g_st.b3_loaded = load_checksum_file(g_st.b3_path, g_st.expect_b3);
        if (g_st.b3_loaded)
          any_loaded = true;
      }
      if (g_st.do_sha256) {
        g_st.sha_loaded = load_checksum_file(g_st.sha_path, g_st.expect_sha);
        if (g_st.sha_loaded)
          any_loaded = true;
      }
      if (!any_loaded) {
        std::string msg = "per-file checksum sidecar not found: " +
                          (g_st.do_blake3 ? g_st.b3_path : g_st.sha_path);
        callback(instance, FPM_CB_LOG, (void *)msg.c_str(),
                 g_st.optional_sidecar ? FPM_LOG_INFO : FPM_LOG_WARN);
        return g_st.optional_sidecar ? FPM_OK : FPM_ERROR_SOFT;
      }
    }
    return FPM_OK;
  }

  case FPM_ENTRY: {
    FileHashState &g_st = states()[instance];
    const FpmEntryInfo *e = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz < (int)sizeof(FpmEntryInfo) || !e)
      return FPM_ERROR_INVALID_PARAM;
    if ((e->flags & FPM_ENTRY_IS_DIR) || (e->flags & FPM_ENTRY_IS_SYMLINK))
      return FPM_OK;

    if (g_st.write_mode && !g_st.failed) {
      if (!e->disk_path || !e->disk_path[0]) {
        g_st.skipped_files++;
        return FPM_OK;
      }
      char b3_hex[65] = {0}, sha_hex[65] = {0};
      if (!hash_file(e->disk_path, g_st.do_blake3, g_st.do_sha256, g_st.io_buf,
                     b3_hex, sha_hex)) {
        g_st.unreadable_files++;
        std::string msg =
            std::string("cannot read file for hashing: ") + e->disk_path;
        callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_WARN);
        return FPM_OK;
      }
      std::string rel = normalize_rel(e->rel_path);
      if (g_st.fp_b3)
        write_hash_line(g_st.fp_b3, b3_hex, rel);
      if (g_st.fp_sha)
        write_hash_line(g_st.fp_sha, sha_hex, rel);
      g_st.hashed_files++;
    } else if (g_st.verify_mode && (g_st.b3_loaded || g_st.sha_loaded)) {
      if (e->status == FPM_STATUS_SKIPPED || e->status == FPM_STATUS_ERROR) {
        g_st.skipped_files++;
        return FPM_OK;
      }
      if (!e->disk_path || !e->disk_path[0])
        return FPM_OK;

      std::string rel = normalize_rel(e->rel_path);
      std::map<std::string, std::string>::const_iterator ib =
          g_st.expect_b3.find(rel);
      std::map<std::string, std::string>::const_iterator is =
          g_st.expect_sha.find(rel);
      bool check_b3 = g_st.b3_loaded && (ib != g_st.expect_b3.end());
      bool check_sha = g_st.sha_loaded && (is != g_st.expect_sha.end());
      if (!check_b3 && !check_sha) {
        g_st.missing_files++;
        if (g_st.strict) {
          g_st.mismatch_files++;
          std::string msg = "missing from checksum sidecar: " + rel;
          callback(instance, FPM_CB_LOG, (void *)msg.c_str(),
                   g_st.on_mismatch == MM_WARN ? FPM_LOG_WARN : FPM_LOG_ERROR);
          if (g_st.on_mismatch == MM_ABORT)
            return FPM_ACTION_ABORT;
        }
        return FPM_OK;
      }

      char b3_hex[65] = {0}, sha_hex[65] = {0};
      if (!hash_file(e->disk_path, check_b3, check_sha, g_st.io_buf, b3_hex,
                     sha_hex)) {
        g_st.mismatch_files++;
        std::string msg =
            std::string("cannot read extracted file: ") + e->disk_path;
        callback(instance, FPM_CB_LOG, (void *)msg.c_str(),
                 g_st.on_mismatch == MM_WARN ? FPM_LOG_WARN : FPM_LOG_ERROR);
        if (g_st.on_mismatch == MM_ABORT)
          return FPM_ACTION_ABORT;
        return FPM_OK;
      }
      bool ok = true;
      if (check_b3 && !consttime_eq_hex(ib->second, b3_hex)) {
        ok = false;
        std::string msg = "BLAKE3 mismatch: " + rel;
        callback(instance, FPM_CB_LOG, (void *)msg.c_str(),
                 g_st.on_mismatch == MM_WARN ? FPM_LOG_WARN : FPM_LOG_ERROR);
      }
      if (check_sha && !consttime_eq_hex(is->second, sha_hex)) {
        ok = false;
        std::string msg = "SHA-256 mismatch: " + rel;
        callback(instance, FPM_CB_LOG, (void *)msg.c_str(),
                 g_st.on_mismatch == MM_WARN ? FPM_LOG_WARN : FPM_LOG_ERROR);
      }
      if (ok) {
        g_st.ok_files++;
      } else {
        g_st.mismatch_files++;
        if (g_st.on_mismatch == MM_ABORT)
          return FPM_ACTION_ABORT;
      }
    }
    return FPM_OK;
  }

  case FPM_ARCHIVE_END: {
    FileHashState &g_st = states()[instance];
    const FpmArchiveSummary *s = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &s, 0);
    int exit_code = (sz >= (int)sizeof(FpmArchiveSummary) && s) ? s->exit_code : 0;

    int io_err = (g_st.fp_b3 && ferror(g_st.fp_b3)) ||
                 (g_st.fp_sha && ferror(g_st.fp_sha));
    bool was_write = g_st.write_mode;
    bool was_verify = g_st.verify_mode && (g_st.b3_loaded || g_st.sha_loaded);
    g_st.close_files();

    if (was_write) {
      if (exit_code != 0 || io_err || g_st.failed) {
        if (g_st.do_blake3)
          remove_utf8(g_st.b3_path);
        if (g_st.do_sha256)
          remove_utf8(g_st.sha_path);
        g_st.reset_run();
        return (io_err || g_st.failed) ? FPM_ERROR_IO : FPM_OK;
      }
      char msg[256];
      snprintf(msg, sizeof(msg),
               "hashed %llu file(s) (%llu skipped, %llu unreadable)",
               (unsigned long long)g_st.hashed_files,
               (unsigned long long)g_st.skipped_files,
               (unsigned long long)g_st.unreadable_files);
      callback(instance, FPM_CB_LOG, msg, FPM_LOG_INFO);
      g_st.reset_run();
      return FPM_OK;
    }

    if (was_verify) {
      uint64_t mismatches = g_st.mismatch_files;
      char msg[256];
      snprintf(msg, sizeof(msg),
               "verified %llu OK, %llu mismatch(es), %llu skipped, %llu unlisted",
               (unsigned long long)g_st.ok_files,
               (unsigned long long)mismatches,
               (unsigned long long)g_st.skipped_files,
               (unsigned long long)g_st.missing_files);
      callback(instance, FPM_CB_LOG, msg,
               mismatches > 0 ? FPM_LOG_ERROR : FPM_LOG_INFO);
      OnMismatch act = g_st.on_mismatch;
      g_st.reset_run();
      if (mismatches > 0 && act != MM_WARN)
        return FPM_ERROR_GENERAL;
      return FPM_OK;
    }

    g_st.reset_run();
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}
