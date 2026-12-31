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

#include "../common/fpm_util.h"
#include "../fpm.h"

namespace {

enum ManifestFmt { FMT_JSONL = 0, FMT_CSV = 1 };

struct ManifestState {
  ManifestFmt fmt;
  std::string out_path;
  int stem_override; /* -1 = follow host --checksum-stem, 0 = off, 1 = on */
  bool emit_summary;
  fpm_util::AtomicFile *af;
  bool header_written;
  bool failed;

  ManifestState()
      : fmt(FMT_JSONL), stem_override(-1), emit_summary(true), af(NULL),
        header_written(false), failed(false) {}

  void close(bool commit_ok = false) {
    if (af) {
      if (commit_ok) {
        if (!af->commit())
          failed = true;
      } else {
        af->abort();
      }
      delete af;
      af = NULL;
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

static bool parse_params(const char *params, ManifestState &st) {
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
      if (tok == "csv")
        st.fmt = FMT_CSV;
      else if (tok == "jsonl" || tok == "json")
        st.fmt = FMT_JSONL;
      else if (tok == "stem")
        st.stem_override = 1;
      else
        return false;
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
      else
        return false;
    } else if (k == "out" || k == "file") {
      st.out_path = v;
    } else if (k == "stem") {
      bool b = false;
      if (!fpm_util::parse_strict_bool(v, b))
        return false;
      st.stem_override = b ? 1 : 0;
    } else if (k == "summary") {
      if (!fpm_util::parse_strict_bool(v, st.emit_summary))
        return false;
    } else {
      return false;
    }
  }
  return true;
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
  fpm_util::write_json_str(fp, s);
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
    std::string param_str, perr;
    if (!fpm_util::get_param_str(callback, instance, 4096, param_str, perr) ||
        (!param_str.empty() && !parse_params(param_str.c_str(), g_state))) {
      callback(instance, FPM_CB_LOG,
               (void *)(!perr.empty()
                            ? perr.c_str()
                            : "invalid option (expected fmt=jsonl|csv, out=<path>, summary=0|1, stem=0|1)"),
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
    ManifestState &g_state = states()[instance];
    const FpmArchiveInfo *info = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &info, 0);
    if (sz < (int)sizeof(FpmArchiveInfo) || !info)
      return FPM_ERROR_INVALID_PARAM;

    g_state.close();
    g_state.header_written = false;
    g_state.failed = false;

    bool use_stem = (g_state.stem_override == 1) ||
                    (g_state.stem_override < 0 &&
                     ((info->flags & FPM_ARC_FLAG_STEM_NAME) != 0));
    std::string path = g_state.out_path.empty()
                           ? default_output_path(info->archive_path, use_stem,
                                                 g_state.fmt)
                           : g_state.out_path;
    g_state.af = new fpm_util::AtomicFile();
    if (!g_state.af->open_temp(path, false)) {
      delete g_state.af;
      g_state.af = NULL;
      g_state.failed = true;
      std::string msg = "cannot open output manifest: " + path;
      callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_ERROR);
      return FPM_ERROR_IO;
    }
    FILE *out_fp = g_state.af->fp();

    if (g_state.fmt == FMT_JSONL) {
      fputs("{\"record\":\"archive\",\"cmd\":", out_fp);
      char cmd_s[2] = {(char)(info->cmd ? info->cmd : '?'), '\0'};
      write_json_str(out_fp, cmd_s);
      fputs(",\"archive\":", out_fp);
      write_json_str(out_fp, info->archive_path ? info->archive_path : "");
      fputs(",\"method\":", out_fp);
      write_json_str(out_fp, info->method ? info->method : "");
      fprintf(out_fp,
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
            out_fp);
    }
    g_state.header_written = true;
    return FPM_OK;
  }

  case FPM_ENTRY: {
    ManifestState &g_state = states()[instance];
    FILE *out_fp = g_state.af ? g_state.af->fp() : NULL;
    if (!out_fp || g_state.failed)
      return FPM_OK;
    const FpmEntryInfo *e = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz < (int)sizeof(FpmEntryInfo) || !e)
      return FPM_ERROR_INVALID_PARAM;

    if (g_state.fmt == FMT_JSONL) {
      fputs("{\"record\":\"entry\",\"stage\":", out_fp);
      write_json_str(out_fp, stage_name(e->stage));
      fputs(",\"type\":", out_fp);
      write_json_str(out_fp, entry_type(e->flags));
      fputs(",\"status\":", out_fp);
      write_json_str(out_fp, status_name(e->status));
      fputs(",\"path\":", out_fp);
      write_json_str(out_fp, e->rel_path ? e->rel_path : "");
      fprintf(out_fp, ",\"size\":%llu,\"mtime\":%lld",
              (unsigned long long)e->size, (long long)e->mtime);
      if (e->flags & FPM_ENTRY_HAS_CRC)
        fprintf(out_fp, ",\"crc32\":\"%08x\"", (unsigned)e->crc32);
      if (e->flags & FPM_ENTRY_HAS_MODE)
        fprintf(out_fp, ",\"mode\":\"%04o\"", (unsigned)(e->mode & 07777u));
      if (e->flags & FPM_ENTRY_HAS_COMPSIZE)
        fprintf(out_fp, ",\"block_compsize\":%llu",
                (unsigned long long)e->compsize);
      if (e->flags & FPM_ENTRY_HAS_UID_GID)
        fprintf(out_fp, ",\"uid\":%u,\"gid\":%u",
                (unsigned)e->uid, (unsigned)e->gid);
      if (e->flags & FPM_ENTRY_HAS_VOL_INDEX)
        fprintf(out_fp, ",\"first_volume\":%u",
                (unsigned)e->first_volume_index);
      if (e->block_index >= 0)
        fprintf(out_fp, ",\"block\":%d", (int)e->block_index);
      if (e->compressor && e->compressor[0]) {
        fputs(",\"compressor\":", out_fp);
        write_json_str(out_fp, e->compressor);
      }
      if (e->symlink_target && e->symlink_target[0]) {
        fputs(",\"symlink_target\":", out_fp);
        write_json_str(out_fp, e->symlink_target);
      }
      fputs("}\n", out_fp);
    } else {
      fprintf(out_fp, "%s,%s,%s,", stage_name(e->stage),
              entry_type(e->flags), status_name(e->status));
      write_csv_str(out_fp, e->rel_path ? e->rel_path : "");
      fprintf(out_fp, ",%llu,%lld,", (unsigned long long)e->size,
              (long long)e->mtime);
      if (e->flags & FPM_ENTRY_HAS_CRC)
        fprintf(out_fp, "%08x", (unsigned)e->crc32);
      fputc(',', out_fp);
      if (e->flags & FPM_ENTRY_HAS_MODE)
        fprintf(out_fp, "%04o", (unsigned)(e->mode & 07777u));
      fputc(',', out_fp);
      if (e->block_index >= 0)
        fprintf(out_fp, "%d", (int)e->block_index);
      fputc(',', out_fp);
      write_csv_str(out_fp, e->compressor ? e->compressor : "");
      fputc(',', out_fp);
      write_csv_str(out_fp, e->symlink_target ? e->symlink_target : "");
      fputc(',', out_fp);
      if (e->flags & FPM_ENTRY_HAS_COMPSIZE)
        fprintf(out_fp, "%llu", (unsigned long long)e->compsize);
      fputc(',', out_fp);
      if (e->flags & FPM_ENTRY_HAS_UID_GID)
        fprintf(out_fp, "%u,%u", (unsigned)e->uid, (unsigned)e->gid);
      else
        fputc(',', out_fp);
      fputc(',', out_fp);
      if (e->flags & FPM_ENTRY_HAS_VOL_INDEX)
        fprintf(out_fp, "%u", (unsigned)e->first_volume_index);
      fputc('\n', out_fp);
    }
    return FPM_OK;
  }

  case FPM_ARCHIVE_END: {
    ManifestState &g_state = states()[instance];
    if (!g_state.af)
      return FPM_OK;
    FILE *out_fp = g_state.af->fp();
    const FpmArchiveSummary *s = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &s, 0);
    int exit_code =
        (sz >= (int)sizeof(FpmArchiveSummary) && s) ? s->exit_code : 0;
    if (out_fp && sz >= (int)sizeof(FpmArchiveSummary) && s &&
        g_state.fmt == FMT_JSONL && g_state.emit_summary) {
      fputs("{\"record\":\"summary\",\"cmd\":", out_fp);
      char cmd_s[2] = {(char)(s->cmd ? s->cmd : '?'), '\0'};
      write_json_str(out_fp, cmd_s);
      fprintf(out_fp,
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
    int io_err = out_fp ? ferror(out_fp) : 1;
    bool commit_ok = (exit_code == 0 && io_err == 0 && !g_state.failed);
    g_state.close(commit_ok);
    if (io_err || g_state.failed)
      return FPM_ERROR_IO;
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}
