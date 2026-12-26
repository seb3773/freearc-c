/*
 * fpm-probe - FreeArc Plugin Module (FPM) pre-flight corpus analyzer
 *
 * Samples input files during FPM_STAGE_PRE_ADD (head + middle + tail windows,
 * never reading entire multi-GB files) to report:
 *   - Size-weighted Shannon entropy (bits/byte)
 *   - Breakdown by category (text/code, binary/exe, media, compressed, other)
 *   - Already-compressed / high-entropy file share
 *   - Probable duplicates (exact size + sampled XXH3-64 fingerprint)
 *   - Actionable FreeArc-c recommendations (-m, -nobitexact, -ms, --auto-cls,
 *     and relevant CLS plugins)
 *
 * Options (passed via --fpm=probe:<opt1>,<opt2>...):
 *   dry_run=1|0    Analyze and stop cleanly (rc=0) before writing archive (default: 0)
 *   sample_kb=N    Window size per region (head/mid/tail) in KiB (default: 64, max: 1024)
 *   out=<path>     Write full JSON report to file in addition to stdout summary
 */
#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <string>
#include <vector>

#define XXH_INLINE_ALL
#include "../../cls/third_party/xtool/xxhash/xxhash.h"
#include "../fpm.h"

namespace {

enum FileCat {
  CAT_TEXT = 0,
  CAT_EXEC = 1,
  CAT_AUDIO = 2,
  CAT_IMAGE_RAW = 3,
  CAT_COMPRESSED = 4,
  CAT_REFLATE = 5,
  CAT_OTHER = 6,
  CAT_COUNT = 7
};

static const char *kCatNames[CAT_COUNT] = {
    "text/code", "executable/bin", "audio/pcm", "image/texture",
    "already_compressed", "zip/png/deflate", "data/other"};

struct DupKey {
  uint64_t size;
  uint64_t hash;
  bool operator<(const DupKey &o) const {
    return (size != o.size) ? (size < o.size) : (hash < o.hash);
  }
};

struct ProbeState {
  bool dry_run;
  size_t sample_bytes;
  std::string out_path;
  uint64_t expected_entries;
  uint64_t seen_entries;
  uint64_t files;
  uint64_t dirs;
  uint64_t total_bytes;
  uint64_t sampled_bytes;
  double entropy_weighted_sum;
  uint64_t high_ent_bytes;
  uint64_t cat_bytes[CAT_COUNT];
  uint64_t cat_files[CAT_COUNT];
  uint64_t dup_files;
  uint64_t dup_bytes;
  std::map<DupKey, uint64_t> dup_map;
  std::vector<unsigned char> buf;
  bool has_dds;
  bool has_wav;
  bool has_reflate;

  ProbeState()
      : dry_run(false), sample_bytes(64 * 1024), expected_entries(0),
        seen_entries(0), files(0), dirs(0), total_bytes(0), sampled_bytes(0),
        entropy_weighted_sum(0.0), high_ent_bytes(0), dup_files(0),
        dup_bytes(0), has_dds(false), has_wav(false), has_reflate(false) {
    memset(cat_bytes, 0, sizeof(cat_bytes));
    memset(cat_files, 0, sizeof(cat_files));
  }

  void reset_run() {
    expected_entries = 0;
    seen_entries = 0;
    files = 0;
    dirs = 0;
    total_bytes = 0;
    sampled_bytes = 0;
    entropy_weighted_sum = 0.0;
    high_ent_bytes = 0;
    memset(cat_bytes, 0, sizeof(cat_bytes));
    memset(cat_files, 0, sizeof(cat_files));
    dup_files = 0;
    dup_bytes = 0;
    dup_map.clear();
    has_dds = false;
    has_wav = false;
    has_reflate = false;
  }
};

/* Per-instance heap-allocated state (no static C++ destructor): safe when the
 * host invokes FPM_ARCHIVE_END from atexit() after dlopen'd __cxa_atexit
 * handlers have run, and isolates repeated --fpm=probe:... flags. */
static std::map<void *, ProbeState> *g_states = NULL;

static std::map<void *, ProbeState> &states() {
  if (!g_states)
    g_states = new std::map<void *, ProbeState>();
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

static bool parse_bool(const std::string &v, bool fallback) {
  if (v == "1" || v == "true" || v == "yes" || v == "on")
    return true;
  if (v == "0" || v == "false" || v == "no" || v == "off")
    return false;
  return fallback;
}

static bool parse_params(const char *params, ProbeState &st) {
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
      if (tok == "dry_run" || tok == "dry-run" || tok == "dry")
        st.dry_run = true;
      continue;
    }
    std::string k = tok.substr(0, eq);
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    if (k == "dry_run" || k == "dry-run" || k == "dry") {
      st.dry_run = parse_bool(v, st.dry_run);
    } else if (k == "sample_kb") {
      unsigned long kb = strtoul(v.c_str(), NULL, 10);
      if (kb == 0)
        return false;
      if (kb > 1024)
        kb = 1024;
      st.sample_bytes = (size_t)kb * 1024;
    } else if (k == "out" || k == "file") {
      st.out_path = v;
    }
  }
  return true;
}

static std::string ext_lower(const char *path) {
  if (!path)
    return "";
  std::string p(path);
  size_t sl = p.find_last_of("/\\");
  size_t dot = p.find_last_of('.');
  if (dot == std::string::npos || (sl != std::string::npos && dot < sl))
    return "";
  std::string e = p.substr(dot + 1);
  for (size_t i = 0; i < e.size(); i++)
    e[i] = (char)tolower((unsigned char)e[i]);
  return e;
}

static FileCat classify_file(const char *rel, const unsigned char *hdr,
                             size_t hdr_len, double ent, ProbeState &st) {
  std::string ext = ext_lower(rel);
  if (ext == "zip" || ext == "gz" || ext == "png" || ext == "docx" ||
      ext == "xlsx" || ext == "pptx" || ext == "jar" || ext == "apk" ||
      ext == "epub" || ext == "odt" || ext == "ods") {
    st.has_reflate = true;
    return CAT_REFLATE;
  }
  if (ext == "wav" || ext == "aif" || ext == "aiff" || ext == "rf64" ||
      ext == "bw64") {
    st.has_wav = true;
    return CAT_AUDIO;
  }
  if (ext == "dds") {
    st.has_dds = true;
    return CAT_IMAGE_RAW;
  }
  if (ext == "bmp" || ext == "tga" || ext == "raw" || ext == "pnm" ||
      ext == "ppm" || ext == "pgm") {
    return CAT_IMAGE_RAW;
  }
  if (ext == "7z" || ext == "xz" || ext == "zst" || ext == "bz2" ||
      ext == "rar" || ext == "arc" || ext == "lz4" || ext == "jpg" ||
      ext == "jpeg" || ext == "webp" || ext == "avif" || ext == "mp4" ||
      ext == "mkv" || ext == "avi" || ext == "mov" || ext == "mp3" ||
      ext == "aac" || ext == "ogg" || ext == "opus" || ext == "flac" ||
      ext == "pdf") {
    return CAT_COMPRESSED;
  }
  if (ext == "c" || ext == "h" || ext == "cpp" || ext == "hpp" || ext == "cc" ||
      ext == "rs" || ext == "py" || ext == "js" || ext == "ts" || ext == "go" ||
      ext == "pas" || ext == "txt" || ext == "md" || ext == "json" ||
      ext == "xml" || ext == "html" || ext == "css" || ext == "csv" ||
      ext == "log" || ext == "sql" || ext == "yaml" || ext == "yml" ||
      ext == "ini" || ext == "sh" || ext == "bat" || ext == "toml") {
    return CAT_TEXT;
  }
  if (ext == "exe" || ext == "dll" || ext == "so" || ext == "dylib" ||
      ext == "o" || ext == "obj" || ext == "a" || ext == "lib" || ext == "elf") {
    return CAT_EXEC;
  }

  /* Magic fallback for extensionless files */
  if (hdr_len >= 4) {
    if ((hdr[0] == 0x7F && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F') ||
        (hdr[0] == 'M' && hdr[1] == 'Z'))
      return CAT_EXEC;
    if ((hdr[0] == 'P' && hdr[1] == 'K' && hdr[2] == 3 && hdr[3] == 4) ||
        (hdr[0] == 0x1F && hdr[1] == 0x8B) ||
        (hdr[0] == 0x89 && hdr[1] == 'P' && hdr[2] == 'N' && hdr[3] == 'G')) {
      st.has_reflate = true;
      return CAT_REFLATE;
    }
    if (hdr[0] == 'D' && hdr[1] == 'D' && hdr[2] == 'S' && hdr[3] == ' ') {
      st.has_dds = true;
      return CAT_IMAGE_RAW;
    }
    if (hdr[0] == 0x28 && hdr[1] == 0xB5 && hdr[2] == 0x2F && hdr[3] == 0xFD)
      return CAT_COMPRESSED; /* zstd */
    if (hdr[0] == '7' && hdr[1] == 'z' && hdr[2] == 0xBC && hdr[3] == 0xAF)
      return CAT_COMPRESSED; /* 7z */
  }
  if (hdr_len > 0 && ent >= 7.5)
    return CAT_COMPRESSED;
  return CAT_OTHER;
}

static double calc_entropy(const uint64_t hist[256], uint64_t total) {
  if (total == 0)
    return 0.0;
  double inv = 1.0 / (double)total;
  double h = 0.0;
  for (int i = 0; i < 256; i++) {
    if (hist[i] == 0)
      continue;
    double p = (double)hist[i] * inv;
    h -= p * log2(p);
  }
  return h;
}

static void probe_file(const FpmEntryInfo *e, ProbeState &st) {
  uint64_t sz = e->size;
  st.files++;
  st.total_bytes += sz;
  uint64_t hist[256];
  memset(hist, 0, sizeof(hist));
  uint64_t sbytes = 0;
  size_t hdr_len = 0;
  unsigned char hdr[16];
  memset(hdr, 0, sizeof(hdr));
  XXH3_state_t xxh;
  XXH3_64bits_reset(&xxh);

  if (e->disk_path && e->disk_path[0] && sz > 0 &&
      !(e->flags & FPM_ENTRY_IS_SYMLINK)) {
    FILE *fp = fopen(e->disk_path, "rb");
    if (fp) {
      size_t win = st.sample_bytes;
      if (st.buf.size() < win)
        st.buf.resize(win);
      uint64_t offsets[3];
      int nwin = 0;
      if (sz <= (uint64_t)win * 3ULL) {
        for (uint64_t off = 0; off < sz && nwin < 3; off += win)
          offsets[nwin++] = off;
      } else {
        offsets[0] = 0;
        offsets[1] = (sz / 2) - (win / 2);
        offsets[2] = sz - win;
        nwin = 3;
      }
      for (int w = 0; w < nwin; w++) {
        size_t want = win;
        if (offsets[w] + want > sz)
          want = (size_t)(sz - offsets[w]);
#ifdef _WIN32
        if (_fseeki64(fp, (__int64)offsets[w], SEEK_SET) != 0)
          continue;
#else
        if (fseeko(fp, (off_t)offsets[w], SEEK_SET) != 0)
          continue;
#endif
        size_t nr = fread(&st.buf[0], 1, want, fp);
        if (nr == 0)
          continue;
        if (w == 0) {
          hdr_len = nr < sizeof(hdr) ? nr : sizeof(hdr);
          memcpy(hdr, &st.buf[0], hdr_len);
        }
        XXH3_64bits_update(&xxh, &st.buf[0], nr);
        for (size_t i = 0; i < nr; i++)
          hist[st.buf[i]]++;
        sbytes += nr;
      }
      fclose(fp);
    }
  }

  double ent = calc_entropy(hist, sbytes);
  st.sampled_bytes += sbytes;
  st.entropy_weighted_sum += ent * (double)sz;
  if (sbytes > 0 && ent >= 7.5)
    st.high_ent_bytes += sz;

  FileCat cat = classify_file(e->rel_path, hdr, hdr_len, ent, st);
  st.cat_files[cat]++;
  st.cat_bytes[cat] += sz;

  if (sz > 0 && sbytes > 0 && !(e->flags & FPM_ENTRY_IS_SYMLINK)) {
    DupKey dk;
    dk.size = sz;
    dk.hash = XXH3_64bits_digest(&xxh);
    std::map<DupKey, uint64_t>::iterator it = st.dup_map.find(dk);
    if (it != st.dup_map.end()) {
      it->second++;
      st.dup_files++;
      st.dup_bytes += sz;
    } else {
      st.dup_map[dk] = 1;
    }
  }
}

static void emit_report(ProbeState &st, FPM_CALLBACK cb, void *inst) {
  double avg_ent = (st.total_bytes > 0)
                       ? (st.entropy_weighted_sum / (double)st.total_bytes)
                       : 0.0;
  double comp_pct = (st.total_bytes > 0)
                        ? (100.0 * (double)st.cat_bytes[CAT_COMPRESSED] /
                           (double)st.total_bytes)
                        : 0.0;
  double text_pct = (st.total_bytes > 0)
                        ? (100.0 * (double)st.cat_bytes[CAT_TEXT] /
                           (double)st.total_bytes)
                        : 0.0;
  double refl_pct = (st.total_bytes > 0)
                        ? (100.0 * (double)st.cat_bytes[CAT_REFLATE] /
                           (double)st.total_bytes)
                        : 0.0;
  double dup_pct = (st.total_bytes > 0)
                       ? (100.0 * (double)st.dup_bytes / (double)st.total_bytes)
                       : 0.0;

  std::string rec;
  if (comp_pct >= 80.0 && refl_pct < 5.0 && !st.has_wav && !st.has_dds) {
    rec = "-m0 or -ms (mostly already compressed / high entropy)";
  } else if (text_pct >= 50.0) {
    rec = "-nobitexact -m5 (or -m9 for max ratio; text-heavy corpus)";
  } else if (dup_pct >= 10.0) {
    rec = "-nobitexact -msrep+lzma (significant duplicate bytes detected)";
  } else {
    rec = "-nobitexact -m5 (balanced speed/ratio, legacy-unarc compatible)";
  }
  if (st.has_reflate || st.has_wav || st.has_dds) {
    rec += " + --auto-cls (";
    bool first = true;
    if (st.has_reflate) {
      rec += "cls-reflate";
      first = false;
    }
    if (st.has_wav) {
      if (!first)
        rec += ", ";
      rec += "cls-wavpack";
      first = false;
    }
    if (st.has_dds) {
      if (!first)
        rec += ", ";
      rec += "cls-dds";
    }
    rec += ")";
  }

  char line[512];
  snprintf(line, sizeof(line),
           "files=%llu dirs=%llu bytes=%llu sampled=%llu entropy=%.2f/8.00 "
           "compressed=%.1f%% text=%.1f%% dups=%llu (%llu bytes, %.1f%%)",
           (unsigned long long)st.files, (unsigned long long)st.dirs,
           (unsigned long long)st.total_bytes,
           (unsigned long long)st.sampled_bytes, avg_ent, comp_pct, text_pct,
           (unsigned long long)st.dup_files, (unsigned long long)st.dup_bytes,
           dup_pct);
  cb(inst, FPM_CB_LOG, line, FPM_LOG_INFO);
  std::string rmsg = "recommendation: " + rec;
  cb(inst, FPM_CB_LOG, (void *)rmsg.c_str(), FPM_LOG_INFO);

  if (!st.out_path.empty()) {
    FILE *fp = fopen(st.out_path.c_str(), "wb");
    if (fp) {
      fprintf(fp,
              "{\n"
              "  \"files\": %llu,\n"
              "  \"dirs\": %llu,\n"
              "  \"total_bytes\": %llu,\n"
              "  \"sampled_bytes\": %llu,\n"
              "  \"avg_entropy\": %.4f,\n"
              "  \"high_entropy_bytes\": %llu,\n"
              "  \"duplicate_files\": %llu,\n"
              "  \"duplicate_bytes\": %llu,\n"
              "  \"categories\": {\n",
              (unsigned long long)st.files, (unsigned long long)st.dirs,
              (unsigned long long)st.total_bytes,
              (unsigned long long)st.sampled_bytes, avg_ent,
              (unsigned long long)st.high_ent_bytes,
              (unsigned long long)st.dup_files,
              (unsigned long long)st.dup_bytes);
      for (int c = 0; c < CAT_COUNT; c++) {
        fprintf(fp, "    \"%s\": {\"files\": %llu, \"bytes\": %llu}%s\n",
                kCatNames[c], (unsigned long long)st.cat_files[c],
                (unsigned long long)st.cat_bytes[c],
                (c + 1 < CAT_COUNT) ? "," : "");
      }
      fprintf(fp, "  },\n  \"recommendation\": \"");
      for (size_t i = 0; i < rec.size(); i++) {
        if (rec[i] == '"' || rec[i] == '\\')
          fputc('\\', fp);
        fputc(rec[i], fp);
      }
      fprintf(fp, "\"\n}\n");
      fclose(fp);
    } else {
      std::string err = "cannot write probe JSON report: " + st.out_path;
      cb(inst, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_WARN);
    }
  }
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    ProbeState &g_st = states()[instance];
    g_st = ProbeState();
    callback(instance, FPM_CB_SET_ID, (void *)"probe", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Pre-flight corpus entropy, duplicate & CLS recommender",
             0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK | FPM_CAP_PRE_ADD);
    char params[1024];
    params[0] = '\0';
    int n = callback(instance, FPM_CB_GET_PARAMSTR, params,
                     (int64_t)sizeof(params));
    if (n > 0 && !parse_params(params, g_st)) {
      callback(instance, FPM_CB_LOG,
               (void *)"invalid option (expected dry_run=0|1, sample_kb=N, out=<path>)",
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
    ProbeState &g_st = states()[instance];
    g_st.reset_run();
    const FpmArchiveInfo *info = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &info, 0);
    if (sz >= (int)sizeof(FpmArchiveInfo) && info)
      g_st.expected_entries = info->entry_count;
    return FPM_OK;
  }

  case FPM_ENTRY: {
    ProbeState &g_st = states()[instance];
    const FpmEntryInfo *e = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz < (int)sizeof(FpmEntryInfo) || !e)
      return FPM_ERROR_INVALID_PARAM;
    if (e->stage != FPM_STAGE_PRE_ADD)
      return FPM_OK;

    g_st.seen_entries++;
    if (e->flags & FPM_ENTRY_IS_DIR)
      g_st.dirs++;
    else
      probe_file(e, g_st);

    if (g_st.dry_run && g_st.expected_entries > 0 &&
        g_st.seen_entries >= g_st.expected_entries) {
      return FPM_ACTION_STOP;
    }
    return FPM_ACTION_ALLOW;
  }

  case FPM_ARCHIVE_END: {
    ProbeState &g_st = states()[instance];
    if (g_st.seen_entries > 0)
      emit_report(g_st, callback, instance);
    g_st.reset_run();
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}

