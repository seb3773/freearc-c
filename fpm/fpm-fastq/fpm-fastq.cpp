/*
 * fpm-fastq - FreeArc Plugin Module (FPM) for FASTQ / FASTQ.GZ QC statistics
 *
 * Constant-memory streaming parser using the shared fpm/common/gzip_stream.h
 * helper (statically linked vendored zlib inflate, supporting concatenated
 * gzip / BGZF members seamlessly).
 *
 * Measures per file (NEVER stores or emits DNA sequences):
 *   reads, bases, len_min, len_max, len_avg, GC%, N%, alphabet,
 *   Phred encoding (phred33 / phred64 / ambiguous / conflict / unknown),
 *   qual_min/max ASCII, malformed_records, truncated.
 *
 * BAM/CRAM are intentionally out of scope for v1.
 * On LIST (l/v/lt/lb), emits only path and size.
 *
 * Options (passed via --fpm=fastq:<opt1>,<opt2>...):
 *   out=<path>|none|-   Output JSONL path (default: <archive>.fastq.jsonl,
 *                       honoring --checksum-stem)
 *   max_reads=<N>       Optional read cap for fast sampling (default: 0 = full)
 *   dry_run=0|1         Analyze before archiving and stop cleanly (rc=0)
 */
#include <ctype.h>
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
#endif

#include "../common/gzip_stream.h"
#include "../fpm.h"

namespace {

static const size_t kMaxFastqLineLen = 1024u * 1024u;

struct FastqRec {
  std::string path;
  uint64_t size;
  bool is_list_entry;
  bool gzip;
  uint64_t gzip_members;
  uint64_t reads;
  uint64_t bases;
  uint64_t len_min;
  uint64_t len_max;
  uint64_t gc_bases;
  uint64_t n_bases;
  uint64_t malformed_records;
  int qual_min;
  int qual_max;
  std::string phred;
  std::string alphabet;
  bool truncated;
  bool sampled;
  bool parse_ok;
  std::string hint;

  FastqRec()
      : size(0), is_list_entry(false), gzip(false), gzip_members(0), reads(0),
        bases(0), len_min(0), len_max(0), gc_bases(0), n_bases(0),
        malformed_records(0), qual_min(255), qual_max(0), phred("unknown"),
        truncated(false), sampled(false), parse_ok(true) {}
};

struct FastqState {
  std::string out_path;
  bool out_disabled;
  uint64_t max_reads;
  bool dry_run;
  bool pre_add_seen;
  bool is_list_mode;
  uint64_t expected_entries;
  uint64_t seen_entries;
  uint64_t non_fastq_skipped;
  uint64_t total_reads;
  uint64_t total_bases;
  std::vector<FastqRec> records;

  FastqState()
      : out_disabled(false), max_reads(0), dry_run(false), pre_add_seen(false),
        is_list_mode(false), expected_entries(0), seen_entries(0),
        non_fastq_skipped(0), total_reads(0), total_bases(0) {}

  void reset_run() {
    pre_add_seen = false;
    is_list_mode = false;
    expected_entries = 0;
    seen_entries = 0;
    non_fastq_skipped = 0;
    total_reads = 0;
    total_bases = 0;
    records.clear();
  }
};

/* Heap-allocated per-instance state (no __cxa_atexit destructor). */
static std::map<void *, FastqState> *g_states = NULL;

static std::map<void *, FastqState> &states() {
  if (!g_states)
    g_states = new std::map<void *, FastqState>();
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

static bool ends_with(const std::string &s, const char *suf) {
  size_t slen = strlen(suf);
  return s.size() >= slen &&
         memcmp(s.data() + s.size() - slen, suf, slen) == 0;
}

static bool is_fastq_ext(const char *path) {
  if (!path)
    return false;
  std::string lp = lower_ascii(path);
  return ends_with(lp, ".fastq") || ends_with(lp, ".fq") ||
         ends_with(lp, ".fastq.gz") || ends_with(lp, ".fq.gz");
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

static bool parse_params(const char *params, FastqState &st) {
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
      std::string lt = lower_ascii(tok);
      if (lt == "dry_run" || lt == "dry-run" || lt == "dry")
        st.dry_run = true;
      else
        return false;
      continue;
    }
    std::string k = lower_ascii(tok.substr(0, eq));
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    if (k == "out") {
      if (v == "-" || lower_ascii(v) == "none") {
        st.out_disabled = true;
        st.out_path.clear();
      } else {
        st.out_disabled = false;
        st.out_path = v;
      }
    } else if (k == "max_reads" || k == "max-reads") {
      char *end = NULL;
      unsigned long long mr = strtoull(v.c_str(), &end, 10);
      if (!end || *end != '\0')
        return false;
      st.max_reads = (uint64_t)mr;
    } else if (k == "dry_run" || k == "dry-run" || k == "dry") {
      if (!parse_strict_bool(v, st.dry_run))
        return false;
    } else {
      return false;
    }
  }
  return true;
}

static const char *detect_phred(int qmin, int qmax, uint64_t reads) {
  if (reads == 0 || qmin > qmax)
    return "unknown";
  bool has_low = (qmin < 59);   /* below ';' -> definitely +33 */
  bool has_high = (qmax > 74);  /* above 'J' -> definitely +64 */
  if (has_low && has_high)
    return "conflict";
  if (has_low)
    return "phred33";
  if (has_high)
    return "phred64";
  return "ambiguous"; /* strictly inside overlapping 59..74 range */
}

static bool inspect_fastq(const char *disk_path, const char *rel_path,
                          uint64_t size, uint64_t max_reads, FastqRec &rec) {
  if (!is_fastq_ext(rel_path))
    return false;
  fpm_gz::GzStream gs;
  if (!gs.open(disk_path))
    return false;

  rec = FastqRec();
  rec.path = rel_path ? rel_path : "";
  rec.size = size;
  rec.gzip = gs.is_gzip();

  bool seen_alpha[256];
  memset(seen_alpha, 0, sizeof(seen_alpha));

  std::string hdr, seq, plus, qual;
  bool tr1 = false, tr2 = false, tr3 = false, tr4 = false;

  while (gs.read_line(hdr, kMaxFastqLineLen, &tr1)) {
    if (hdr.empty())
      continue;
    if (hdr[0] != '@') {
      rec.malformed_records++;
      rec.parse_ok = false;
      break;
    }
    if (!gs.read_line(seq, kMaxFastqLineLen, &tr2) ||
        !gs.read_line(plus, kMaxFastqLineLen, &tr3) ||
        !gs.read_line(qual, kMaxFastqLineLen, &tr4)) {
      rec.malformed_records++;
      rec.truncated = true;
      rec.parse_ok = false;
      break;
    }
    if (plus.empty() || plus[0] != '+') {
      rec.malformed_records++;
      rec.parse_ok = false;
      break;
    }
    if (seq.size() != qual.size() || tr2 || tr4) {
      rec.malformed_records++;
      rec.parse_ok = false;
    }

    uint64_t rlen = (uint64_t)seq.size();
    if (rec.reads == 0) {
      rec.len_min = rlen;
      rec.len_max = rlen;
    } else {
      if (rlen < rec.len_min)
        rec.len_min = rlen;
      if (rlen > rec.len_max)
        rec.len_max = rlen;
    }
    rec.reads++;
    rec.bases += rlen;

    for (size_t i = 0; i < seq.size(); i++) {
      unsigned char ch = (unsigned char)seq[i];
      unsigned char up = (ch >= 'a' && ch <= 'z') ? (unsigned char)(ch - 32) : ch;
      seen_alpha[up] = true;
      if (up == 'G' || up == 'C')
        rec.gc_bases++;
      else if (up == 'N')
        rec.n_bases++;
    }
    for (size_t i = 0; i < qual.size(); i++) {
      int q = (int)(unsigned char)qual[i];
      if (q < rec.qual_min)
        rec.qual_min = q;
      if (q > rec.qual_max)
        rec.qual_max = q;
    }

    if (max_reads > 0 && rec.reads >= max_reads) {
      rec.sampled = true;
      break;
    }
  }
  (void)tr1;
  (void)tr3;

  if (gs.had_error()) {
    rec.truncated = true;
    rec.parse_ok = false;
  }
  rec.gzip_members = gs.gzip_members();
  rec.phred = detect_phred(rec.qual_min, rec.qual_max, rec.reads);
  for (int c = 33; c < 127; c++) {
    if (seen_alpha[c])
      rec.alphabet.push_back((char)c);
  }
  rec.hint = rec.gzip ? "storing / nest (already gzipped)"
                      : "$dna (-nobitexact)";
  return true;
}

static FILE *open_utf8(const char *path, const char *mode) {
  if (!path || !*path)
    return NULL;
#ifdef _WIN32
  int wn = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
  int mn = MultiByteToWideChar(CP_UTF8, 0, mode, -1, NULL, 0);
  if (wn <= 1 || mn <= 1)
    return NULL;
  std::vector<wchar_t> wp((size_t)wn), wm((size_t)mn);
  MultiByteToWideChar(CP_UTF8, 0, path, -1, &wp[0], wn);
  MultiByteToWideChar(CP_UTF8, 0, mode, -1, &wm[0], mn);
  return _wfopen(&wp[0], &wm[0]);
#else
  return fopen(path, mode);
#endif
}

static void write_json_str(FILE *fp, const char *s) {
  fputc('"', fp);
  for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
    switch (*p) {
    case '"':
      fputs("\\\"", fp);
      break;
    case '\\':
      fputs("\\\\", fp);
      break;
    case '\b':
      fputs("\\b", fp);
      break;
    case '\f':
      fputs("\\f", fp);
      break;
    case '\n':
      fputs("\\n", fp);
      break;
    case '\r':
      fputs("\\r", fp);
      break;
    case '\t':
      fputs("\\t", fp);
      break;
    default:
      if (*p < 0x20)
        fprintf(fp, "\\u%04x", (unsigned)*p);
      else
        fputc(*p, fp);
      break;
    }
  }
  fputc('"', fp);
}

static std::string resolve_out_path(const FastqState &st, FPM_CALLBACK cb,
                                    void *inst) {
  if (st.out_disabled)
    return "";
  if (!st.out_path.empty())
    return st.out_path;
  char buf[4096];
  strncpy(buf, ".fastq.jsonl", sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';
  int n = cb(inst, FPM_CB_GET_SIDECAR_PATH, buf, (int64_t)sizeof(buf));
  if (n > 0 && buf[0] != '\0')
    return std::string(buf);
  return "";
}

static void emit_report(const FastqState &st, FPM_CALLBACK cb, void *inst) {
  char msg[256];
  snprintf(msg, sizeof(msg),
           "fastq: %llu FASTQ file(s), %llu reads, %llu bases, %llu non-FASTQ skipped",
           (unsigned long long)st.records.size(),
           (unsigned long long)st.total_reads,
           (unsigned long long)st.total_bases,
           (unsigned long long)st.non_fastq_skipped);
  cb(inst, FPM_CB_LOG, msg, FPM_LOG_INFO);

  std::string out = resolve_out_path(st, cb, inst);
  if (out.empty())
    return;
  FILE *fp = open_utf8(out.c_str(), "wb");
  if (!fp) {
    char err[512];
    snprintf(err, sizeof(err), "fastq: cannot write sidecar '%s'", out.c_str());
    cb(inst, FPM_CB_LOG, err, FPM_LOG_ERROR);
    return;
  }

  for (size_t i = 0; i < st.records.size(); i++) {
    const FastqRec &r = st.records[i];
    if (r.is_list_entry) {
      fputs("{\"record\":\"fastq\",\"path\":", fp);
      write_json_str(fp, r.path.c_str());
      fprintf(fp, ",\"size\":%llu}\n", (unsigned long long)r.size);
      continue;
    }
    double len_avg = (r.reads > 0) ? ((double)r.bases / (double)r.reads) : 0.0;
    double gc_pct =
        (r.bases > 0) ? (100.0 * (double)r.gc_bases / (double)r.bases) : 0.0;
    double n_pct =
        (r.bases > 0) ? (100.0 * (double)r.n_bases / (double)r.bases) : 0.0;

    fputs("{\"record\":\"fastq\",\"path\":", fp);
    write_json_str(fp, r.path.c_str());
    fprintf(fp,
            ",\"size\":%llu,\"gzip\":%s,\"gzip_members\":%llu,"
            "\"reads\":%llu,\"bases\":%llu,\"len_min\":%llu,\"len_max\":%llu,"
            "\"len_avg\":%.2f,\"gc_pct\":%.2f,\"n_pct\":%.2f,\"alphabet\":",
            (unsigned long long)r.size, r.gzip ? "true" : "false",
            (unsigned long long)r.gzip_members, (unsigned long long)r.reads,
            (unsigned long long)r.bases, (unsigned long long)r.len_min,
            (unsigned long long)r.len_max, len_avg, gc_pct, n_pct);
    write_json_str(fp, r.alphabet.c_str());
    fputs(",\"phred\":", fp);
    write_json_str(fp, r.phred.c_str());
    if (r.reads > 0 && r.qual_min <= r.qual_max)
      fprintf(fp, ",\"qual_min_ascii\":%d,\"qual_max_ascii\":%d", r.qual_min,
              r.qual_max);
    else
      fputs(",\"qual_min_ascii\":null,\"qual_max_ascii\":null", fp);
    fprintf(fp,
            ",\"malformed_records\":%llu,\"truncated\":%s,\"sampled\":%s,"
            "\"parse_ok\":%s,\"hint\":",
            (unsigned long long)r.malformed_records,
            r.truncated ? "true" : "false", r.sampled ? "true" : "false",
            r.parse_ok ? "true" : "false");
    write_json_str(fp, r.hint.c_str());
    fputs("}\n", fp);
  }
  fprintf(fp,
          "{\"record\":\"summary\",\"fastq_files\":%llu,\"total_reads\":%llu,"
          "\"total_bases\":%llu,\"non_fastq_skipped\":%llu,\"list_mode\":%s}\n",
          (unsigned long long)st.records.size(),
          (unsigned long long)st.total_reads,
          (unsigned long long)st.total_bases,
          (unsigned long long)st.non_fastq_skipped,
          st.is_list_mode ? "true" : "false");
  fclose(fp);
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    FastqState &st = states()[instance];
    st = FastqState();
    callback(instance, FPM_CB_SET_ID, (void *)"fastq", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Streaming FASTQ/FASTQ.GZ QC stats (constant memory, no sequences stored)",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=fastq[:opt1,opt2,...]\n  out=<path>          JSONL QC report path\n  max_reads=<n>       Stop scanning after N reads per file (0=all)\n  dry_run=0|1         Stop cleanly before writing archive (alias: dry)", 0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK | FPM_CAP_PRE_ADD);
    char params[1024];
    params[0] = '\0';
    int n = callback(instance, FPM_CB_GET_PARAMSTR, params,
                     (int64_t)sizeof(params));
    if (n > 0 && !parse_params(params, st)) {
      callback(instance, FPM_CB_LOG,
               (void *)"invalid option (expected out=<path|none>, max_reads=N, dry_run=0|1)",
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
    FastqState &st = states()[instance];
    if (!st.pre_add_seen) {
      st.reset_run();
      const FpmArchiveInfo *info = NULL;
      int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &info, 0);
      if (sz >= (int)sizeof(FpmArchiveInfo) && info)
        st.expected_entries = info->entry_count;
    }
    return FPM_OK;
  }

  case FPM_ENTRY: {
    FastqState &st = states()[instance];
    const FpmEntryInfo *e = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz < (int)sizeof(FpmEntryInfo) || !e)
      return FPM_ERROR_INVALID_PARAM;

    bool is_list = (e->stage == FPM_STAGE_LIST);
    if (e->stage == FPM_STAGE_PRE_ADD) {
      st.pre_add_seen = true;
      st.seen_entries++;
    } else if (e->stage == FPM_STAGE_EXTRACT) {
      if (e->status == FPM_STATUS_SKIPPED || e->status == FPM_STATUS_ERROR)
        return FPM_OK;
      st.seen_entries++;
    } else if (is_list) {
      st.is_list_mode = true;
      st.seen_entries++;
    } else {
      return FPM_OK;
    }

    if (!(e->flags & (FPM_ENTRY_IS_DIR | FPM_ENTRY_IS_SYMLINK))) {
      if (is_list) {
        if (is_fastq_ext(e->rel_path)) {
          FastqRec rec;
          rec.path = e->rel_path ? e->rel_path : "";
          rec.size = e->size;
          rec.is_list_entry = true;
          st.records.push_back(rec);
        } else {
          st.non_fastq_skipped++;
        }
      } else if (e->disk_path && e->disk_path[0] != '\0' && e->size > 0) {
        FastqRec rec;
        if (inspect_fastq(e->disk_path, e->rel_path, e->size, st.max_reads,
                          rec)) {
          st.total_reads += rec.reads;
          st.total_bases += rec.bases;
          st.records.push_back(rec);
        } else {
          st.non_fastq_skipped++;
        }
      } else {
        st.non_fastq_skipped++;
      }
    }

    if (e->stage == FPM_STAGE_PRE_ADD && st.dry_run &&
        st.expected_entries > 0 && st.seen_entries >= st.expected_entries) {
      return FPM_ACTION_STOP;
    }
    return FPM_ACTION_ALLOW;
  }

  case FPM_ARCHIVE_END: {
    FastqState &st = states()[instance];
    if (st.seen_entries > 0)
      emit_report(st, callback, instance);
    st.reset_run();
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}

