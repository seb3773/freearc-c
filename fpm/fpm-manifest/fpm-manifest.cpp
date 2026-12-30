/*
 * fpm-manifest - FreeArc Plugin Module (FPM) for JSONL/CSV archive manifests
 *
 * Emits a sidecar inventory file (<archive>.manifest.jsonl or .csv) during
 * archive creation/update (arc) or listing/testing/extraction (unarc).
 *
 * Options (passed via --fpm=manifest:<opt1>,<opt2>...):
 *   fmt=jsonl|csv    Output format (default: jsonl)
 *   out=<path>       Explicit output file path (default: <archive>.manifest.<ext>)
 *   stem=1|0         Strip .arc extension before appending .manifest.<ext> (default: 0)
 *   summary=1|0      Include summary record in JSONL mode (default: 1)
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <string>

#include "../fpm.h"

namespace {

enum ManifestFmt { FMT_JSONL = 0, FMT_CSV = 1 };

struct ManifestState {
  ManifestFmt fmt;
  std::string out_path;
  bool stem_naming;
  bool emit_summary;
  FILE *fp;
  bool header_written;
  bool failed;

  ManifestState()
      : fmt(FMT_JSONL), stem_naming(false), emit_summary(true), fp(NULL),
        header_written(false), failed(false) {}

  void close() {
    if (fp) {
      fclose(fp);
      fp = NULL;
    }
  }
};

/* Per-instance heap-allocated state (no static C++ destructor): safe when the
 * host invokes FPM_ARCHIVE_END from atexit() after dlopen'd __cxa_atexit
 * handlers have run, and isolates repeated --fpm=manifest:... flags. */
static std::map<void *, ManifestState> *g_states = NULL;

static std::map<void *, ManifestState> &states() {
  if (!g_states)
    g_states = new std::map<void *, ManifestState>();
  return *g_states;
}

static void erase_state(void *instance) {
  if (!g_states)
    return;
  std::map<void *, ManifestState>::iterator it = g_states->find(instance);
  if (it != g_states->end()) {
    it->second.close();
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

static void parse_params(const char *params, ManifestState &st) {
  if (!params || !*params)
    return;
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
      if (tok == "csv")
        st.fmt = FMT_CSV;
      else if (tok == "jsonl" || tok == "json")
        st.fmt = FMT_JSONL;
      else if (tok == "stem")
        st.stem_naming = true;
      continue;
    }
    std::string k = tok.substr(0, eq);
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    if (k == "fmt" || k == "format") {
      if (v == "csv")
        st.fmt = FMT_CSV;
      else if (v == "jsonl" || v == "json")
        st.fmt = FMT_JSONL;
    } else if (k == "out" || k == "file") {
      st.out_path = v;
    } else if (k == "stem") {
      st.stem_naming = parse_bool(v, st.stem_naming);
    } else if (k == "summary") {
      st.emit_summary = parse_bool(v, st.emit_summary);
    }
  }
}

static std::string default_output_path(const char *archive_path,
                                       bool stem_naming, ManifestFmt fmt) {
  std::string base = (archive_path && *archive_path) ? archive_path : "archive";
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
  return base + (fmt == FMT_CSV ? ".manifest.csv" : ".manifest.jsonl");
}

static void write_json_str(FILE *fp, const char *s) {
  fputc('"', fp);
  if (s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
      unsigned char c = *p;
      if (c == '"')
        fputs("\\\"", fp);
      else if (c == '\\')
        fputs("\\\\", fp);
      else if (c == '\b')
        fputs("\\b", fp);
      else if (c == '\f')
        fputs("\\f", fp);
      else if (c == '\n')
        fputs("\\n", fp);
      else if (c == '\r')
        fputs("\\r", fp);
      else if (c == '\t')
        fputs("\\t", fp);
      else if (c < 0x20)
        fprintf(fp, "\\u%04x", c);
      else
        fputc((int)c, fp);
    }
  }
  fputc('"', fp);
}

static void write_csv_str(FILE *fp, const char *s) {
  if (!s)
    return;
  bool need_quote = false;
  for (const char *p = s; *p; p++) {
    if (*p == ',' || *p == '"' || *p == '\n' || *p == '\r') {
      need_quote = true;
      break;
    }
  }
  if (!need_quote) {
    fputs(s, fp);
    return;
  }
  fputc('"', fp);
  for (const char *p = s; *p; p++) {
    if (*p == '"')
      fputs("\"\"", fp);
    else
      fputc(*p, fp);
  }
  fputc('"', fp);
}

static const char *stage_name(int32_t stage) {
  switch (stage) {
  case FPM_STAGE_ADD:
    return "add";
  case FPM_STAGE_LIST:
    return "list";
  case FPM_STAGE_TEST:
    return "test";
  case FPM_STAGE_EXTRACT:
    return "extract";
  default:
    return "unknown";
  }
}

static const char *status_name(int32_t status) {
  switch (status) {
  case FPM_STATUS_OK:
    return "ok";
  case FPM_STATUS_SKIPPED:
    return "skipped";
  case FPM_STATUS_ERROR:
    return "error";
  case FPM_STATUS_OVERWRITTEN:
    return "overwritten";
  default:
    return "unknown";
  }
}

static const char *entry_type(uint32_t flags) {
  if (flags & FPM_ENTRY_IS_SYMLINK)
    return "symlink";
  if (flags & FPM_ENTRY_IS_DIR)
    return "dir";
  return "file";
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    ManifestState &g_state = states()[instance];
    g_state.close();
    g_state = ManifestState();
    callback(instance, FPM_CB_SET_ID, (void *)"manifest", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Write JSONL or CSV archive manifest sidecar", 0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=manifest[:opt1,opt2,...]\n  fmt=jsonl|csv       Output format (aliases: jsonl, json, csv)\n  out=<path>          Explicit sidecar path (alias: file)\n  summary=0|1         Include archive summary record\n  stem=0|1            Override --checksum-stem", 0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK);
    char params[1024];
    params[0] = '\0';
    int n = callback(instance, FPM_CB_GET_PARAMSTR, params,
                     (int64_t)sizeof(params));
    if (n > 0)
      parse_params(params, g_state);
    return FPM_OK;
  }

  case FPM_DONE:
    erase_state(instance);
    return FPM_OK;

  case FPM_ARCHIVE_BEGIN: {
    ManifestState &g_state = states()[instance];
    const FpmArchiveInfo *info = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &info, 0);
    if (sz < (int)sizeof(FpmArchiveInfo) || !info)
      return FPM_ERROR_INVALID_PARAM;

    g_state.close();
    g_state.header_written = false;
    g_state.failed = false;

    std::string path = g_state.out_path.empty()
                           ? default_output_path(
                                 info->archive_path,
                                 g_state.stem_naming ||
                                     ((info->flags & FPM_ARC_FLAG_STEM_NAME) != 0),
                                 g_state.fmt)
                           : g_state.out_path;
    g_state.fp = fopen(path.c_str(), "wb");
    if (!g_state.fp) {
      g_state.failed = true;
      std::string msg = "cannot open output manifest: " + path;
      callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_ERROR);
      return FPM_ERROR_IO;
    }

    if (g_state.fmt == FMT_JSONL) {
      fputs("{\"record\":\"archive\",\"cmd\":", g_state.fp);
      char cmd_s[2] = {(char)(info->cmd ? info->cmd : '?'), '\0'};
      write_json_str(g_state.fp, cmd_s);
      fputs(",\"archive\":", g_state.fp);
      write_json_str(g_state.fp, info->archive_path ? info->archive_path : "");
      fputs(",\"method\":", g_state.fp);
      write_json_str(g_state.fp, info->method ? info->method : "");
      fprintf(g_state.fp,
              ",\"solid\":%s,\"multivol\":%s,\"encrypted\":%s,\"sfx\":%s"
              ",\"volumes\":%u,\"entries\":%llu,\"archive_bytes\":%llu}\n",
              (info->flags & FPM_ARC_FLAG_SOLID) ? "true" : "false",
              (info->flags & FPM_ARC_FLAG_MULTIVOL) ? "true" : "false",
              (info->flags & FPM_ARC_FLAG_ENCRYPTED) ? "true" : "false",
              (info->flags & FPM_ARC_FLAG_SFX) ? "true" : "false",
              (unsigned)info->volume_count,
              (unsigned long long)info->entry_count,
              (unsigned long long)info->archive_size);
    } else {
      fputs("stage,type,status,path,size,mtime,crc32,mode,block,compressor,symlink_target,block_compsize,uid,gid,first_volume\n",
            g_state.fp);
    }
    g_state.header_written = true;
    return FPM_OK;
  }

  case FPM_ENTRY: {
    ManifestState &g_state = states()[instance];
    if (!g_state.fp || g_state.failed)
      return FPM_OK;
    const FpmEntryInfo *e = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz < (int)sizeof(FpmEntryInfo) || !e)
      return FPM_ERROR_INVALID_PARAM;

    if (g_state.fmt == FMT_JSONL) {
      fputs("{\"record\":\"entry\",\"stage\":", g_state.fp);
      write_json_str(g_state.fp, stage_name(e->stage));
      fputs(",\"type\":", g_state.fp);
      write_json_str(g_state.fp, entry_type(e->flags));
      fputs(",\"status\":", g_state.fp);
      write_json_str(g_state.fp, status_name(e->status));
      fputs(",\"path\":", g_state.fp);
      write_json_str(g_state.fp, e->rel_path ? e->rel_path : "");
      fprintf(g_state.fp, ",\"size\":%llu,\"mtime\":%lld",
              (unsigned long long)e->size, (long long)e->mtime);
      if (e->flags & FPM_ENTRY_HAS_CRC)
        fprintf(g_state.fp, ",\"crc32\":\"%08x\"", (unsigned)e->crc32);
      if (e->flags & FPM_ENTRY_HAS_MODE)
        fprintf(g_state.fp, ",\"mode\":\"%04o\"", (unsigned)(e->mode & 07777u));
      if (e->flags & FPM_ENTRY_HAS_COMPSIZE)
        fprintf(g_state.fp, ",\"block_compsize\":%llu",
                (unsigned long long)e->compsize);
      if (e->flags & FPM_ENTRY_HAS_UID_GID)
        fprintf(g_state.fp, ",\"uid\":%u,\"gid\":%u",
                (unsigned)e->uid, (unsigned)e->gid);
      if (e->flags & FPM_ENTRY_HAS_VOL_INDEX)
        fprintf(g_state.fp, ",\"first_volume\":%u",
                (unsigned)e->first_volume_index);
      if (e->block_index >= 0)
        fprintf(g_state.fp, ",\"block\":%d", (int)e->block_index);
      if (e->compressor && e->compressor[0]) {
        fputs(",\"compressor\":", g_state.fp);
        write_json_str(g_state.fp, e->compressor);
      }
      if (e->symlink_target && e->symlink_target[0]) {
        fputs(",\"symlink_target\":", g_state.fp);
        write_json_str(g_state.fp, e->symlink_target);
      }
      fputs("}\n", g_state.fp);
    } else {
      fprintf(g_state.fp, "%s,%s,%s,", stage_name(e->stage),
              entry_type(e->flags), status_name(e->status));
      write_csv_str(g_state.fp, e->rel_path ? e->rel_path : "");
      fprintf(g_state.fp, ",%llu,%lld,", (unsigned long long)e->size,
              (long long)e->mtime);
      if (e->flags & FPM_ENTRY_HAS_CRC)
        fprintf(g_state.fp, "%08x", (unsigned)e->crc32);
      fputc(',', g_state.fp);
      if (e->flags & FPM_ENTRY_HAS_MODE)
        fprintf(g_state.fp, "%04o", (unsigned)(e->mode & 07777u));
      fputc(',', g_state.fp);
      if (e->block_index >= 0)
        fprintf(g_state.fp, "%d", (int)e->block_index);
      fputc(',', g_state.fp);
      write_csv_str(g_state.fp, e->compressor ? e->compressor : "");
      fputc(',', g_state.fp);
      write_csv_str(g_state.fp, e->symlink_target ? e->symlink_target : "");
      fputc(',', g_state.fp);
      if (e->flags & FPM_ENTRY_HAS_COMPSIZE)
        fprintf(g_state.fp, "%llu", (unsigned long long)e->compsize);
      fputc(',', g_state.fp);
      if (e->flags & FPM_ENTRY_HAS_UID_GID)
        fprintf(g_state.fp, "%u,%u", (unsigned)e->uid, (unsigned)e->gid);
      else
        fputc(',', g_state.fp);
      fputc(',', g_state.fp);
      if (e->flags & FPM_ENTRY_HAS_VOL_INDEX)
        fprintf(g_state.fp, "%u", (unsigned)e->first_volume_index);
      fputc('\n', g_state.fp);
    }
    return FPM_OK;
  }

  case FPM_ARCHIVE_END: {
    ManifestState &g_state = states()[instance];
    if (!g_state.fp)
      return FPM_OK;
    const FpmArchiveSummary *s = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &s, 0);
    if (sz >= (int)sizeof(FpmArchiveSummary) && s &&
        g_state.fmt == FMT_JSONL && g_state.emit_summary) {
      fputs("{\"record\":\"summary\",\"cmd\":", g_state.fp);
      char cmd_s[2] = {(char)(s->cmd ? s->cmd : '?'), '\0'};
      write_json_str(g_state.fp, cmd_s);
      fprintf(g_state.fp,
              ",\"exit_code\":%d,\"elapsed_ms\":%llu,\"entries\":%llu"
              ",\"files\":%llu,\"dirs\":%llu,\"skipped\":%llu,\"errors\":%llu"
              ",\"orig_bytes\":%llu,\"packed_bytes\":%llu,\"volumes\":%u}\n",
              (int)s->exit_code, (unsigned long long)s->elapsed_ms,
              (unsigned long long)s->entry_count,
              (unsigned long long)s->file_count,
              (unsigned long long)s->dir_count,
              (unsigned long long)s->skipped_count,
              (unsigned long long)s->error_count,
              (unsigned long long)s->total_orig_bytes,
              (unsigned long long)s->total_packed_bytes,
              (unsigned)s->volume_count);
    }
    int io_err = ferror(g_state.fp);
    g_state.close();
    if (io_err || g_state.failed)
      return FPM_ERROR_IO;
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}
