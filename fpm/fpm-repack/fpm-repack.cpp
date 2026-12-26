/*
 * fpm-repack - FreeArc Plugin Module (FPM) for game-directory repack inventory
 *
 * Pre-flight analyzer (FPM_STAGE_PRE_ADD) tailored to game releases:
 *   - Classifies assets into repack-relevant families using extension + magic:
 *     exe/dll, DDS, KTX2, Wwise (BKHD/AKPK), WAV/AIFF/RF64, video, lossy audio,
 *     Unreal (.pak/.utoc/.ucas), Unity (.assets/UnityFS), Bethesda (.bsa/.ba2),
 *     Valve (.vpk), nested archives (.zip/.7z/.zst/.cpk/...), text/config, other.
 *   - Detects optional selective language packs and redistributables with exact
 *     byte totals per bucket.
 *   - Reports conservative heuristic packed-size ranges (explicitly labeled as
 *     estimates) and maps each family to matching FreeArc-c CLS plugins.
 *   - Optionally exports a JSON report (out=<path>) and a ready-to-edit
 *     FreeArc arc.groups file (emit_groups=<path>, one token per line).
 *
 * Options (passed via --fpm=repack:<opt1>,<opt2>...):
 *   dry_run=1|0          Analyze and stop cleanly (rc=0) before archiving (default: 0)
 *   out=<path>           Write structured JSON inventory report
 *   emit_groups=<path>   Write arc.groups skeleton matching detected families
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

#include "../fpm.h"

namespace {

enum GameFamily {
  FAM_EXE = 0,
  FAM_DDS,
  FAM_KTX2,
  FAM_WWISE,
  FAM_WAV,
  FAM_VIDEO,
  FAM_AUDIO_LOSSY,
  FAM_UNREAL,
  FAM_UNITY,
  FAM_BETHESDA,
  FAM_VPK,
  FAM_NESTED,
  FAM_TEXT,
  FAM_OTHER,
  FAM_COUNT
};

struct FamilySpec {
  const char *key;
  const char *group_name;
  const char *method_hint;
  double min_ratio; /* conservative heuristic lower bound */
  double max_ratio; /* conservative heuristic upper bound */
};

static const FamilySpec kFamilies[FAM_COUNT] = {
    {"exe_dll", "$exe", "exe+srep+lzma:max", 0.45, 0.72},
    {"dds", "$dds", "dds+srep+lzma:max", 0.30, 0.65},
    {"ktx2", "$ktx2", "ktx2+lzma:max", 0.40, 0.75},
    {"wwise", "$wwise", "wwise+lzma:max", 0.45, 0.88},
    {"wav_aiff", "$wav_lossless", "tta (or wavpack for float32/AIFF)", 0.45, 0.72},
    {"video", "$video", "storing (-m0 / -ms)", 0.98, 1.00},
    {"audio_lossy", "$audio_lossy", "storing (-m0 / -ms)", 0.95, 1.00},
    {"unreal", "$unreal", "xtool/srep+lzma (container)", 0.50, 0.92},
    {"unity", "$unity", "srep+lzma / reflate (container)", 0.50, 0.88},
    {"bethesda", "$bethesda", "xtool/srep+lzma (container)", 0.55, 0.92},
    {"valve_vpk", "$vpk", "srep+lzma", 0.55, 0.88},
    {"nested", "$nested", "nest+lzma / reflate+lzma", 0.60, 0.96},
    {"text_config", "$text", "ppmd / lzma:max", 0.15, 0.42},
    {"other", "$default", "srep+lzma", 0.60, 0.95}};

struct BucketStat {
  uint64_t files;
  uint64_t bytes;
  BucketStat() : files(0), bytes(0) {}
};

struct RepackState {
  bool dry_run;
  std::string out_path;
  std::string groups_path;
  uint64_t expected_entries;
  uint64_t seen_entries;
  uint64_t files;
  uint64_t dirs;
  uint64_t total_bytes;
  BucketStat fam[FAM_COUNT];
  std::map<std::string, BucketStat> langs;
  std::map<std::string, BucketStat> redists;

  RepackState()
      : dry_run(false), expected_entries(0), seen_entries(0), files(0),
        dirs(0), total_bytes(0) {}

  void reset_run() {
    expected_entries = 0;
    seen_entries = 0;
    files = 0;
    dirs = 0;
    total_bytes = 0;
    for (int i = 0; i < FAM_COUNT; i++)
      fam[i] = BucketStat();
    langs.clear();
    redists.clear();
  }
};

/* Per-instance heap-allocated state (no static C++ destructor): safe when the
 * host invokes FPM_ARCHIVE_END from atexit() after dlopen'd __cxa_atexit
 * handlers have run, and isolates repeated --fpm=repack:... flags. */
static std::map<void *, RepackState> *g_states = NULL;

static std::map<void *, RepackState> &states() {
  if (!g_states)
    g_states = new std::map<void *, RepackState>();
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

static bool parse_params(const char *params, RepackState &st) {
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
    if (k == "dry_run" || k == "dry-run" || k == "dry")
      st.dry_run = parse_bool(v, st.dry_run);
    else if (k == "out" || k == "file")
      st.out_path = v;
    else if (k == "emit_groups" || k == "groups")
      st.groups_path = v;
  }
  return true;
}

static std::string lower_ascii(const char *s) {
  std::string out;
  if (!s)
    return out;
  out.reserve(strlen(s));
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    unsigned char c = *p;
    out.push_back((char)((c >= 'A' && c <= 'Z') ? (c + 32) : c));
  }
  return out;
}

static std::string basename_lower(const std::string &rel) {
  size_t sl = rel.find_last_of("/\\");
  return (sl == std::string::npos) ? rel : rel.substr(sl + 1);
}

static std::string ext_of(const std::string &base) {
  size_t dot = base.find_last_of('.');
  if (dot == std::string::npos || dot + 1 >= base.size())
    return "";
  return base.substr(dot + 1);
}

static size_t read_magic(const char *disk_path, unsigned char hdr[32]) {
  if (!disk_path || !*disk_path)
    return 0;
#ifdef _WIN32
  int wn = MultiByteToWideChar(CP_UTF8, 0, disk_path, -1, NULL, 0);
  if (wn <= 1)
    return 0;
  std::wstring wp((size_t)wn - 1, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, disk_path, -1, &wp[0], wn);
  FILE *fp = _wfopen(wp.c_str(), L"rb");
#else
  FILE *fp = fopen(disk_path, "rb");
#endif
  if (!fp)
    return 0;
  size_t n = fread(hdr, 1, 32, fp);
  fclose(fp);
  return n;
}

static GameFamily classify_asset(const std::string &rel_l,
                                 const unsigned char *hdr, size_t hlen) {
  std::string base = basename_lower(rel_l);
  std::string ext = ext_of(base);

  if (ext == "dds" || (hlen >= 4 && memcmp(hdr, "DDS ", 4) == 0))
    return FAM_DDS;
  if (ext == "ktx2" ||
      (hlen >= 12 && memcmp(hdr, "\xABKTX 20\xBB\r\n\x1A\n", 12) == 0))
    return FAM_KTX2;
  if (ext == "bnk" || ext == "pck" ||
      (hlen >= 4 && (memcmp(hdr, "BKHD", 4) == 0 ||
                     memcmp(hdr, "AKPK", 4) == 0)))
    return FAM_WWISE;
  if (ext == "wav" || ext == "aif" || ext == "aiff" || ext == "rf64" ||
      ext == "bw64")
    return FAM_WAV;
  if (ext == "bik" || ext == "bk2" || ext == "mp4" || ext == "mkv" ||
      ext == "avi" || ext == "mov" || ext == "webm" || ext == "usm" ||
      ext == "ogv" || ext == "wmv")
    return FAM_VIDEO;
  if (ext == "ogg" || ext == "opus" || ext == "mp3" || ext == "aac" ||
      ext == "m4a" || ext == "wma" || ext == "flac" || ext == "fsb")
    return FAM_AUDIO_LOSSY;
  if (ext == "pak" || ext == "utoc" || ext == "ucas" || ext == "upk" ||
      ext == "uasset" || ext == "umap")
    return FAM_UNREAL;
  if (ext == "assets" || ext == "asset" || ext == "unity3d" || ext == "bundle" ||
      base == "globalgamemanagers" ||
      (hlen >= 7 && memcmp(hdr, "UnityFS", 7) == 0))
    return FAM_UNITY;
  if (ext == "bsa" || ext == "ba2" ||
      (hlen >= 4 && (memcmp(hdr, "BSA\0", 4) == 0 ||
                     memcmp(hdr, "BTDX", 4) == 0)))
    return FAM_BETHESDA;
  if (ext == "vpk")
    return FAM_VPK;
  if (ext == "zip" || ext == "7z" || ext == "rar" || ext == "gz" ||
      ext == "bz2" || ext == "xz" || ext == "zst" || ext == "tar" ||
      ext == "cpk" || ext == "arc" ||
      (hlen >= 4 && ((hdr[0] == 'P' && hdr[1] == 'K' && hdr[2] == 3 &&
                      hdr[3] == 4) ||
                     memcmp(hdr, "7z\xBC\xAF", 4) == 0 ||
                     memcmp(hdr, "\x28\xB5\x2F\xFD", 4) == 0)))
    return FAM_NESTED;
  if (ext == "exe" || ext == "dll" || ext == "so" || ext == "dylib" ||
      ext == "asi" || ext == "ocx" || ext == "sys" ||
      (hlen >= 4 && memcmp(hdr, "\x7F" "ELF", 4) == 0) ||
      (hlen >= 2 && hdr[0] == 'M' && hdr[1] == 'Z'))
    return FAM_EXE;
  if (ext == "ini" || ext == "cfg" || ext == "xml" || ext == "json" ||
      ext == "txt" || ext == "lua" || ext == "csv" || ext == "locres" ||
      ext == "po" || ext == "md" || ext == "html" || ext == "js" ||
      ext == "css" || ext == "sql" || ext == "log")
    return FAM_TEXT;
  return FAM_OTHER;
}

static void tokenize_path(const std::string &rel_l,
                          std::vector<std::string> &tokens) {
  tokens.clear();
  std::string cur;
  for (size_t i = 0; i < rel_l.size(); i++) {
    char c = rel_l[i];
    if (c == '/' || c == '\\' || c == '_' || c == '-' || c == '.' || c == ' ' ||
        c == '(' || c == ')') {
      if (!cur.empty()) {
        tokens.push_back(cur);
        cur.clear();
      }
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty())
    tokens.push_back(cur);
}

static std::string detect_redist(const std::vector<std::string> &tokens) {
  for (size_t i = 0; i < tokens.size(); i++) {
    const std::string &t = tokens[i];
    if (t == "commonredist" || t == "redist" || t == "directx" ||
        t == "vcredist" || t == "dotnet" || t == "physx" || t == "openal" ||
        t == "xnafx" || t == "dxsetup" || t == "vc") {
      if (t == "vc" && (i + 1 >= tokens.size() || tokens[i + 1] != "redist"))
        continue;
      return (t == "commonredist" || t == "redist") ? "redist" : t;
    }
  }
  return "";
}

static std::string detect_lang(const std::vector<std::string> &tokens) {
  /* Require language-pack context for 2-letter codes to avoid false positives. */
  bool lang_ctx = false;
  for (size_t i = 0; i < tokens.size(); i++) {
    const std::string &t = tokens[i];
    if (t == "voice" || t == "voices" || t == "vo" || t == "lang" ||
        t == "langs" || t == "locale" || t == "locales" ||
        t == "localization" || t == "localisation" || t == "audio" ||
        t == "speech" || t == "sub" || t == "subs" || t == "subtitle" ||
        t == "subtitles" || t == "loc" || t == "selective") {
      lang_ctx = true;
      break;
    }
  }
  for (size_t i = 0; i < tokens.size(); i++) {
    const std::string &t = tokens[i];
    if (t == "english" || t == "eng")
      return "en";
    if (t == "french" || t == "francais" || t == "fra" || t == "fre")
      return "fr";
    if (t == "german" || t == "deutsch" || t == "deu" || t == "ger")
      return "de";
    if (t == "spanish" || t == "espanol" || t == "esp" || t == "spa")
      return "es";
    if (t == "italian" || t == "italiano" || t == "ita")
      return "it";
    if (t == "russian" || t == "rus")
      return "ru";
    if (t == "japanese" || t == "jpn")
      return "jp";
    if (t == "chinese" || t == "chs" || t == "cht" || t == "zho")
      return "zh";
    if (t == "korean" || t == "kor")
      return "ko";
    if (t == "polish" || t == "pol")
      return "pl";
    if (t == "portuguese" || t == "brazilian" || t == "por" || t == "ptbr")
      return "pt";
    if (lang_ctx) {
      if (t == "en" || t == "fr" || t == "de" || t == "es" || t == "it" ||
          t == "ru" || t == "jp" || t == "ja" || t == "zh" || t == "cn" ||
          t == "ko" || t == "pl" || t == "pt") {
        return (t == "ja") ? "jp" : (t == "cn" ? "zh" : t);
      }
    }
  }
  return "";
}

static void write_json_str(FILE *fp, const char *s) {
  fputc('"', fp);
  if (s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
      if (*p == '"')
        fputs("\\\"", fp);
      else if (*p == '\\')
        fputs("\\\\", fp);
      else if (*p < 0x20)
        fprintf(fp, "\\u%04x", *p);
      else
        fputc((int)*p, fp);
    }
  }
  fputc('"', fp);
}

static void emit_groups_file(const RepackState &st, FPM_CALLBACK cb,
                             void *inst) {
  if (st.groups_path.empty())
    return;
  FILE *fp = fopen(st.groups_path.c_str(), "wb");
  if (!fp) {
    std::string msg = "cannot write arc.groups file: " + st.groups_path;
    cb(inst, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_WARN);
    return;
  }
  fputs("; Generated by fpm-repack (one token per line; review before use)\n",
        fp);
  if (st.fam[FAM_DDS].files > 0)
    fputs("\n$dds\n*.dds\n", fp);
  if (st.fam[FAM_KTX2].files > 0)
    fputs("\n$ktx2\n*.ktx2\n", fp);
  if (st.fam[FAM_WWISE].files > 0)
    fputs("\n$wwise\n*.bnk\n*.pck\n", fp);
  if (st.fam[FAM_WAV].files > 0)
    fputs("\n$wav_lossless\n*.wav\n*.aif\n*.aiff\n*.rf64\n*.bw64\n", fp);
  if (st.fam[FAM_NESTED].files > 0)
    fputs("\n$nested\n*.zip\n*.7z\n*.gz\n*.bz2\n*.xz\n*.zst\n*.cpk\n", fp);
  if (st.fam[FAM_VIDEO].files > 0)
    fputs("\n$video\n*.bik\n*.bk2\n*.mp4\n*.mkv\n*.avi\n*.mov\n*.webm\n*.usm\n",
          fp);
  if (st.fam[FAM_AUDIO_LOSSY].files > 0)
    fputs("\n$audio_lossy\n*.ogg\n*.opus\n*.mp3\n*.aac\n*.m4a\n*.wma\n*.flac\n",
          fp);
  if (st.fam[FAM_EXE].files > 0)
    fputs("\n$exe\n*.exe\n*.dll\n*.so\n*.asi\n", fp);
  if (st.fam[FAM_TEXT].files > 0)
    fputs("\n$text\n*.ini\n*.cfg\n*.xml\n*.json\n*.txt\n*.lua\n*.csv\n*.locres\n",
          fp);
  fclose(fp);
  std::string msg = "wrote arc.groups skeleton: " + st.groups_path;
  cb(inst, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_INFO);
}

static void emit_report(const RepackState &st, FPM_CALLBACK cb, void *inst) {
  uint64_t est_min = 0, est_max = 0;
  for (int i = 0; i < FAM_COUNT; i++) {
    est_min += (uint64_t)((double)st.fam[i].bytes * kFamilies[i].min_ratio);
    est_max += (uint64_t)((double)st.fam[i].bytes * kFamilies[i].max_ratio);
  }
  double min_pct = st.total_bytes > 0 ? (100.0 * (double)est_min / (double)st.total_bytes) : 0.0;
  double max_pct = st.total_bytes > 0 ? (100.0 * (double)est_max / (double)st.total_bytes) : 0.0;

  char head[256];
  snprintf(head, sizeof(head),
           "files=%llu dirs=%llu bytes=%llu heuristic_packed=%llu..%llu (%.0f%%..%.0f%%)",
           (unsigned long long)st.files, (unsigned long long)st.dirs,
           (unsigned long long)st.total_bytes,
           (unsigned long long)est_min, (unsigned long long)est_max,
           min_pct, max_pct);
  cb(inst, FPM_CB_LOG, head, FPM_LOG_INFO);

  for (int i = 0; i < FAM_COUNT; i++) {
    if (st.fam[i].files == 0)
      continue;
    double share = st.total_bytes > 0
                       ? (100.0 * (double)st.fam[i].bytes / (double)st.total_bytes)
                       : 0.0;
    char line[256];
    snprintf(line, sizeof(line), "  %-12s %5llu files %12llu B (%5.1f%%) -> %s",
             kFamilies[i].key, (unsigned long long)st.fam[i].files,
             (unsigned long long)st.fam[i].bytes, share,
             kFamilies[i].method_hint);
    cb(inst, FPM_CB_LOG, line, FPM_LOG_INFO);
  }
  if (!st.langs.empty()) {
    std::string lmsg = "selective languages:";
    for (std::map<std::string, BucketStat>::const_iterator it = st.langs.begin();
         it != st.langs.end(); ++it) {
      char buf[64];
      snprintf(buf, sizeof(buf), " %s(%lluB/%llu)", it->first.c_str(),
               (unsigned long long)it->second.bytes,
               (unsigned long long)it->second.files);
      lmsg += buf;
    }
    cb(inst, FPM_CB_LOG, (void *)lmsg.c_str(), FPM_LOG_INFO);
  }
  if (!st.redists.empty()) {
    std::string rmsg = "redistributables:";
    for (std::map<std::string, BucketStat>::const_iterator it = st.redists.begin();
         it != st.redists.end(); ++it) {
      char buf[64];
      snprintf(buf, sizeof(buf), " %s(%lluB/%llu)", it->first.c_str(),
               (unsigned long long)it->second.bytes,
               (unsigned long long)it->second.files);
      rmsg += buf;
    }
    cb(inst, FPM_CB_LOG, (void *)rmsg.c_str(), FPM_LOG_INFO);
  }

  emit_groups_file(st, cb, inst);

  if (!st.out_path.empty()) {
    FILE *fp = fopen(st.out_path.c_str(), "wb");
    if (!fp) {
      std::string err = "cannot write repack JSON report: " + st.out_path;
      cb(inst, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_WARN);
      return;
    }
    fprintf(fp,
            "{\n"
            "  \"files\": %llu,\n"
            "  \"dirs\": %llu,\n"
            "  \"total_bytes\": %llu,\n"
            "  \"heuristic_note\": \"indicative ranges only; actual ratio depends on data & CLS plugins\",\n"
            "  \"estimated_min_bytes\": %llu,\n"
            "  \"estimated_max_bytes\": %llu,\n"
            "  \"families\": {\n",
            (unsigned long long)st.files, (unsigned long long)st.dirs,
            (unsigned long long)st.total_bytes, (unsigned long long)est_min,
            (unsigned long long)est_max);
    bool first = true;
    for (int i = 0; i < FAM_COUNT; i++) {
      if (st.fam[i].files == 0)
        continue;
      if (!first)
        fputs(",\n", fp);
      first = false;
      fprintf(fp, "    \"%s\": {\"files\": %llu, \"bytes\": %llu, \"group\": ",
              kFamilies[i].key, (unsigned long long)st.fam[i].files,
              (unsigned long long)st.fam[i].bytes);
      write_json_str(fp, kFamilies[i].group_name);
      fputs(", \"hint\": ", fp);
      write_json_str(fp, kFamilies[i].method_hint);
      fprintf(fp, ", \"min_ratio\": %.2f, \"max_ratio\": %.2f}",
              kFamilies[i].min_ratio, kFamilies[i].max_ratio);
    }
    fputs("\n  },\n  \"languages\": {", fp);
    first = true;
    for (std::map<std::string, BucketStat>::const_iterator it = st.langs.begin();
         it != st.langs.end(); ++it) {
      if (!first)
        fputs(", ", fp);
      first = false;
      write_json_str(fp, it->first.c_str());
      fprintf(fp, ": {\"files\": %llu, \"bytes\": %llu}",
              (unsigned long long)it->second.files,
              (unsigned long long)it->second.bytes);
    }
    fputs("},\n  \"redistributables\": {", fp);
    first = true;
    for (std::map<std::string, BucketStat>::const_iterator it = st.redists.begin();
         it != st.redists.end(); ++it) {
      if (!first)
        fputs(", ", fp);
      first = false;
      write_json_str(fp, it->first.c_str());
      fprintf(fp, ": {\"files\": %llu, \"bytes\": %llu}",
              (unsigned long long)it->second.files,
              (unsigned long long)it->second.bytes);
    }
    fputs("}\n}\n", fp);
    fclose(fp);
  }
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    RepackState &g_st = states()[instance];
    g_st = RepackState();
    callback(instance, FPM_CB_SET_ID, (void *)"repack", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Game-directory repack inventory & arc.groups generator",
             0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK | FPM_CAP_PRE_ADD);
    char params[1024];
    params[0] = '\0';
    int n = callback(instance, FPM_CB_GET_PARAMSTR, params,
                     (int64_t)sizeof(params));
    if (n > 0 && !parse_params(params, g_st)) {
      callback(instance, FPM_CB_LOG,
               (void *)"invalid option (expected dry_run=0|1, out=<path>, emit_groups=<path>)",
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
    RepackState &g_st = states()[instance];
    g_st.reset_run();
    const FpmArchiveInfo *info = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &info, 0);
    if (sz >= (int)sizeof(FpmArchiveInfo) && info)
      g_st.expected_entries = info->entry_count;
    return FPM_OK;
  }

  case FPM_ENTRY: {
    RepackState &g_st = states()[instance];
    const FpmEntryInfo *e = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz < (int)sizeof(FpmEntryInfo) || !e)
      return FPM_ERROR_INVALID_PARAM;
    if (e->stage != FPM_STAGE_PRE_ADD)
      return FPM_OK;

    g_st.seen_entries++;
    if (e->flags & FPM_ENTRY_IS_DIR) {
      g_st.dirs++;
    } else {
      g_st.files++;
      g_st.total_bytes += e->size;
      std::string rel_l = lower_ascii(e->rel_path ? e->rel_path : "");
      unsigned char hdr[32];
      size_t hlen = (!(e->flags & FPM_ENTRY_IS_SYMLINK) && e->size > 0)
                        ? read_magic(e->disk_path, hdr)
                        : 0;
      GameFamily f = classify_asset(rel_l, hdr, hlen);
      g_st.fam[f].files++;
      g_st.fam[f].bytes += e->size;

      std::vector<std::string> tokens;
      tokenize_path(rel_l, tokens);
      std::string redist = detect_redist(tokens);
      if (!redist.empty()) {
        g_st.redists[redist].files++;
        g_st.redists[redist].bytes += e->size;
      }
      std::string lang = detect_lang(tokens);
      if (!lang.empty()) {
        g_st.langs[lang].files++;
        g_st.langs[lang].bytes += e->size;
      }
    }

    if (g_st.dry_run && g_st.expected_entries > 0 &&
        g_st.seen_entries >= g_st.expected_entries) {
      return FPM_ACTION_STOP;
    }
    return FPM_ACTION_ALLOW;
  }

  case FPM_ARCHIVE_END: {
    RepackState &g_st = states()[instance];
    if (g_st.seen_entries > 0)
      emit_report(g_st, callback, instance);
    g_st.reset_run();
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}

