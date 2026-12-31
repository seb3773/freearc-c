/*
 * fpm-repack - FreeArc Plugin Module (FPM) for game-directory repack inventory
 *              and nested-container inspection
 *
 * Pre-flight analyzer (FPM_STAGE_PRE_ADD) and LIST-mode estimator
 * (FPM_STAGE_LIST, extension + size only, magic_ok=null):
 *   - Classifies assets into repack-relevant families using extension + magic:
 *     exe/dll, DDS, KTX2, Wwise (BKHD/AKPK), WAV/AIFF/RF64, video, lossy audio,
 *     Unreal (.pak/.utoc/.ucas), Unity (.assets/UnityFS), Bethesda (.bsa/.ba2),
 *     Valve (.vpk), nested archives (.zip/.7z/.zst/.cpk/...), text/config, other.
 *   - Deep nested-container inspection (nested=1 default, bounded reads):
 *       * ZIP family (.zip/.docx/.xlsx/.pptx/.jar/.apk/.epub): EOCD + ZIP64 +
 *         bounded Central Directory scan (depth=1) reporting stored/deflate/
 *         other methods, encryption, bit-3 data descriptors (skipped by
 *         cls-nest), ZIP64, and truncation.
 *       * Unreal .pak footer magic (0x5A6F12E1), version, and encrypted-index
 *         flag; Unity, Bethesda, CPK (CRILAYLA), CAB, VPK, GZIP, TAR (ustar at
 *         offset 257), Zstd, PDF/SWF/BZ2/GIF (cls-precomp).
 *       * Isolated JPEG/PNG/DDS leaf hints aligned with actual repo plugins.
 *   - Detects optional selective language packs and redistributables with exact
 *     byte totals per bucket, separating installers (VC++ 2005-2022, .NET,
 *     DirectX June 2010, XNA, OpenAL, PhysX, UE Prerequisites) from runtime DLLs
 *     (msvcp140.dll, vcruntime140.dll, d3dcompiler_*.dll, ...). Performs
 *     read-only bounded PE validation (MZ + PE\0\0 + .rsrc) and extracts
 *     VS_FIXEDFILEINFO VERSIONINFO versions to detect duplicate runtimes.
 *     Never executes any installer.
 *   - Reports conservative heuristic packed-size ranges (explicitly labeled as
 *     estimates) and maps each family to matching FreeArc-c CLS plugins.
 *   - Optionally exports a JSON inventory report (out=<path>), a per-file
 *     nested-container JSONL report (nested_out=<path>), redist reports/lists
 *     (redist_out=<path>, redist_lst=<path>, noredist_lst=<path>), and a
 *     ready-to-edit FreeArc arc.groups file (emit_groups=<path>, one token
 *     per line).
 *
 * Options (passed via --fpm=repack:<opt1>,<opt2>...):
 *   dry_run=1|0          Analyze and stop cleanly (rc=0) before archiving (default: 0)
 *   out=<path>           Write structured JSON inventory report
 *   emit_groups=<path>   Write arc.groups skeleton matching detected families
 *   nested=1|0           Enable nested-container inspection (default: 1)
 *   depth=1|0            1=ZIP EOCD/CD + UE footer scan, 0=header magic only (default: 1)
 *   maxcd=<bytes>        Max ZIP Central Directory bytes read (default: 1048576)
 *   nested_out=<path>    Write per-file nested-container JSONL report
 *   redist_out=<path>    Write per-file redist/runtime-dll JSONL report
 *   redist_lst=<path>    Write installer-only exclusion/split list (one path/line)
 *   noredist_lst=<path>  Write non-installer list (keeps runtime-dlls!)
 *   cls_dir=<dir>        Directory to scan for installed cls-*.so/.dll (default: host exe dir)
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#endif

#include "../common/cls_detect.h"
#include "../common/fpm_util.h"
#include "../common/lang_detect.h"
#include "../fpm.h"

namespace {

static const uint64_t kDefaultMaxCdBytes = 1048576ULL;
static const uint64_t kMaxCdEntriesScan = 200000ULL;
static const uint64_t kMaxZipEocdTail = 65557ULL; /* 65535 comment + 22 EOCD */
static const uint64_t kMaxUeFooterTail = 320ULL;

enum GameFamily {
  FAM_EXE = 0,
  FAM_DDS,
  FAM_KTX2,
  FAM_WWISE,
  FAM_WAV,
  FAM_FLAC,
  FAM_AUDIO_RECOMP,
  FAM_VIDEO,
  FAM_AUDIO_LOSSY,
  FAM_AI_WEIGHTS,
  FAM_MESH,
  FAM_IMAGE,
  FAM_DISC,
  FAM_SCIENTIFIC,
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
    {"flac", "$flac", "flac+tta (16-bit) / flac+wavpack (24-bit)", 0.55, 0.95},
    {"audio_recomp", "$audio_recomp", "balrogg / mp12 (fallback: storing)", 0.90, 0.99},
    {"video", "$video", "storing (-m0 / -ms)", 0.98, 1.00},
    {"audio_lossy", "$audio_lossy", "storing (-m0 / -ms)", 0.95, 1.00},
    {"ai_weights", "$ai_weights", "zipnn+zstd:3 / zipnn+lzma:16m", 0.50, 0.85},
    {"mesh_3d", "$mesh", "mesh+lzma:max", 0.40, 0.85},
    {"image_lossless", "$images", "pja / brunsli / ppa / paia / raw16 / webp", 0.55, 0.98},
    {"disc_image", "$disc", "cso / ecm + srep+lzma:max", 0.55, 0.92},
    {"scientific", "$scientific", "pco / bitshuffle / minecraftw / pcap / hatanaka", 0.35, 0.85},
    {"unreal", "$unreal", "xtool:ue4+srep+lzma (check key/oodle)", 0.50, 0.92},
    {"unity", "$unity", "xtool:unity+srep+lzma", 0.50, 0.88},
    {"bethesda", "$bethesda", "xtool:bsa+srep+lzma", 0.55, 0.92},
    {"valve_vpk", "$vpk", "srep+lzma (no native VPK parser)", 0.55, 0.88},
    {"nested", "$nested", "nest+srep+lzma / precomp / xtool", 0.60, 0.96},
    {"text_config", "$text", "ppmd / lzma:max", 0.15, 0.42},
    {"other", "$default", "srep+lzma", 0.60, 0.95}};

struct BucketStat {
  uint64_t files;
  uint64_t bytes;
  BucketStat() : files(0), bytes(0) {}
};

struct ZipInfo {
  bool parsed;
  bool zip64;
  bool truncated_cd;
  uint64_t total_entries;
  uint64_t scanned_entries;
  uint64_t stored;
  uint64_t deflate;
  uint64_t other_methods;
  uint64_t encrypted;
  uint64_t data_desc;
  ZipInfo()
      : parsed(false), zip64(false), truncated_cd(false), total_entries(0),
        scanned_entries(0), stored(0), deflate(0), other_methods(0),
        encrypted(0), data_desc(0) {}
};

struct UePakInfo {
  bool parsed;
  bool encrypted;
  uint32_t version;
  UePakInfo() : parsed(false), encrypted(false), version(0) {}
};

struct PeVersionInfo {
  int pe_ok; /* 1=valid PE, 0=not PE, -1=not checked (LIST/non-PE) */
  bool has_rsrc;
  std::string arch; /* x86, x64, arm64, unknown */
  std::string file_version;
  std::string product_version;
  PeVersionInfo() : pe_ok(-1), has_rsrc(false) {}
};

struct RedistEntry {
  std::string path;
  std::string role;   /* "installer" or "runtime-dll" */
  std::string family; /* vcredist_2005..2015_2022, dotnet, directx, xna, openal, physx, ue_prereq */
  std::string arch;
  bool in_redist_dir;
  uint64_t size;
  PeVersionInfo pe;
  std::string duplicate_of;
  RedistEntry() : in_redist_dir(false), size(0) {}
};

struct NestedEntry {
  std::string path;
  std::string kind;
  std::string hint_cls;
  uint64_t size;
  int magic_ok; /* 1=true, 0=false, -1=null (not read, e.g. LIST) */
  ZipInfo zip;
  UePakInfo ue_pak;
  NestedEntry() : size(0), magic_ok(-1) {}
};

struct RepackState {
  bool dry_run;
  bool nested_enabled;
  int nested_depth; /* 0 = header magic only, 1 = ZIP EOCD/CD + UE footer */
  uint64_t max_cd_bytes;
  std::string out_path;
  std::string groups_path;
  std::string nested_out_path;
  std::string redist_out_path;
  std::string redist_lst_path;
  std::string noredist_lst_path;
  std::string cls_dir;
  fpm_cls::ClsInventory cls_inv;
  uint64_t expected_entries;
  uint64_t seen_entries;
  uint64_t files;
  uint64_t dirs;
  uint64_t total_bytes;
  bool is_list_mode;
  BucketStat fam[FAM_COUNT];
  bool has_jpg;
  bool has_j2k_jls;
  bool has_png;
  bool has_gif;
  bool has_webp_anim;
  bool has_bmp_pnm;
  bool has_raw16;
  bool has_balrogg;
  bool has_mp12;
  bool has_cso;
  bool has_ecm;
  bool has_npy;
  bool has_mca;
  bool has_pcap;
  bool has_hatanaka;
  bool has_pdf_swf_bz2;
  std::map<std::string, BucketStat> langs;
  std::map<std::string, BucketStat> redists;
  std::map<std::string, BucketStat> nested_by_kind;
  std::vector<NestedEntry> nested_items;
  uint64_t nested_total_bytes;
  std::vector<RedistEntry> redist_items;
  std::map<std::string, std::string> redist_seen; /* key -> first path */
  std::vector<std::string> redist_lst_entries;
  std::vector<std::string> noredist_lst_entries;
  uint64_t redist_installers;
  uint64_t redist_installer_bytes;
  uint64_t redist_runtime_dlls;
  uint64_t redist_runtime_dll_bytes;
  uint64_t redist_dups;

  RepackState()
      : dry_run(false), nested_enabled(true), nested_depth(1),
        max_cd_bytes(kDefaultMaxCdBytes), expected_entries(0), seen_entries(0),
        files(0), dirs(0), total_bytes(0), is_list_mode(false),
        nested_total_bytes(0), redist_installers(0),
        redist_installer_bytes(0), redist_runtime_dlls(0),
        redist_runtime_dll_bytes(0), redist_dups(0) {
    reset_flags();
  }

  void reset_flags() {
    has_jpg = has_j2k_jls = has_png = has_gif = has_webp_anim = false;
    has_bmp_pnm = has_raw16 = has_balrogg = has_mp12 = has_cso = false;
    has_ecm = has_npy = has_mca = has_pcap = has_hatanaka = false;
    has_pdf_swf_bz2 = false;
  }

  void reset_run() {
    expected_entries = 0;
    seen_entries = 0;
    files = 0;
    dirs = 0;
    total_bytes = 0;
    is_list_mode = false;
    reset_flags();
    for (int i = 0; i < FAM_COUNT; i++)
      fam[i] = BucketStat();
    langs.clear();
    redists.clear();
    nested_by_kind.clear();
    nested_items.clear();
    nested_total_bytes = 0;
    redist_items.clear();
    redist_seen.clear();
    redist_lst_entries.clear();
    noredist_lst_entries.clear();
    redist_installers = 0;
    redist_installer_bytes = 0;
    redist_runtime_dlls = 0;
    redist_runtime_dll_bytes = 0;
    redist_dups = 0;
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

static bool parse_bool_strict(const std::string &v, bool &out) {
  std::string lv = lower_ascii(v.c_str());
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

static bool parse_size_bytes(const std::string &v, uint64_t &out) {
  if (v.empty())
    return false;
  char *end = NULL;
  unsigned long long val = strtoull(v.c_str(), &end, 10);
  if (!end || end == v.c_str())
    return false;
  uint64_t mult = 1;
  std::string suf = lower_ascii(end);
  if (suf == "k" || suf == "kb" || suf == "kib")
    mult = 1024ULL;
  else if (suf == "m" || suf == "mb" || suf == "mib")
    mult = 1024ULL * 1024ULL;
  else if (!suf.empty())
    return false;
  if (val > 0 && mult > UINT64_MAX / val)
    return false;
  uint64_t res = (uint64_t)val * mult;
  if (res == 0 || res > 64ULL * 1024ULL * 1024ULL)
    return false;
  out = res;
  return true;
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
      std::string lt = lower_ascii(tok.c_str());
      if (lt == "dry_run" || lt == "dry-run" || lt == "dry")
        st.dry_run = true;
      else
        return false;
      continue;
    }
    std::string k = lower_ascii(tok.substr(0, eq).c_str());
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    if (k == "dry_run" || k == "dry-run" || k == "dry") {
      if (!parse_bool_strict(v, st.dry_run))
        return false;
    } else if (k == "nested") {
      if (!parse_bool_strict(v, st.nested_enabled))
        return false;
    } else if (k == "depth") {
      if (v == "0")
        st.nested_depth = 0;
      else if (v == "1")
        st.nested_depth = 1;
      else
        return false;
    } else if (k == "maxcd") {
      if (!parse_size_bytes(v, st.max_cd_bytes))
        return false;
    } else if (k == "out" || k == "file") {
      st.out_path = v;
    } else if (k == "emit_groups" || k == "groups") {
      st.groups_path = v;
    } else if (k == "nested_out") {
      st.nested_out_path = v;
    } else if (k == "redist_out") {
      st.redist_out_path = v;
    } else if (k == "redist_lst") {
      st.redist_lst_path = v;
    } else if (k == "noredist_lst") {
      st.noredist_lst_path = v;
    } else if (k == "cls_dir") {
      st.cls_dir = v;
    } else {
      return false;
    }
  }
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

static bool seek64(FILE *fp, uint64_t off) {
#ifdef _WIN32
  return _fseeki64(fp, (__int64)off, SEEK_SET) == 0;
#else
  return fseeko(fp, (off_t)off, SEEK_SET) == 0;
#endif
}

static uint64_t file_size64(FILE *fp) {
#ifdef _WIN32
  if (_fseeki64(fp, 0, SEEK_END) != 0)
    return 0;
  __int64 pos = _ftelli64(fp);
  return pos > 0 ? (uint64_t)pos : 0;
#else
  if (fseeko(fp, 0, SEEK_END) != 0)
    return 0;
  off_t pos = ftello(fp);
  return pos > 0 ? (uint64_t)pos : 0;
#endif
}

static uint16_t rd_le16(const unsigned char *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_le32(const unsigned char *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const unsigned char *p) {
  return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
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

static bool is_zip_ext(const std::string &ext) {
  return ext == "zip" || ext == "docx" || ext == "xlsx" || ext == "pptx" ||
         ext == "jar" || ext == "apk" || ext == "epub" || ext == "odt" ||
         ext == "ods" || ext == "odp";
}

static bool is_cd_sync(const unsigned char *hdr, size_t hlen) {
  static const unsigned char kCdSync[12] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                            0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
  return hlen >= 16 && memcmp(hdr, kCdSync, 12) == 0;
}

static bool is_rinex_obs_ext(const std::string &ext) {
  if (ext == "rnx" || ext == "crx")
    return true;
  if (ext.size() == 3 && isdigit((unsigned char)ext[0]) &&
      isdigit((unsigned char)ext[1]) && ext[2] == 'o')
    return true;
  return false;
}

static GameFamily classify_asset(const std::string &rel_l,
                                 const unsigned char *hdr, size_t hlen,
                                 RepackState &st) {
  std::string base = basename_lower(rel_l);
  std::string ext = ext_of(base);

  if (ext == "dds" || (hlen >= 4 && memcmp(hdr, "DDS ", 4) == 0))
    return FAM_DDS;
  if (ext == "ktx2" ||
      (hlen >= 12 && memcmp(hdr, "\xABKTX 20\xBB\r\n\x1A\n", 12) == 0))
    return FAM_KTX2;
  if (ext == "wem" || ext == "bnk" || ext == "pck" || ext == "fsb" ||
      (hlen >= 4 && (memcmp(hdr, "BKHD", 4) == 0 ||
                     memcmp(hdr, "AKPK", 4) == 0 ||
                     memcmp(hdr, "FSB5", 4) == 0)))
    return FAM_WWISE;
  if (ext == "wav" || ext == "aif" || ext == "aiff" || ext == "rf64" ||
      ext == "bw64")
    return FAM_WAV;
  if (ext == "flac" || (hlen >= 4 && memcmp(hdr, "fLaC", 4) == 0))
    return FAM_FLAC;
  if (ext == "ogg" || ext == "opus" || ext == "mp3" || ext == "mod" ||
      ext == "it" || ext == "s3m" || ext == "xm") {
    st.has_balrogg = true;
    return FAM_AUDIO_RECOMP;
  }
  if (ext == "mp1" || ext == "mp2") {
    st.has_mp12 = true;
    return FAM_AUDIO_RECOMP;
  }
  if (ext == "safetensors" || ext == "gguf" ||
      (hlen >= 4 && memcmp(hdr, "GGUF", 4) == 0))
    return FAM_AI_WEIGHTS;
  if (ext == "glb" || ext == "gltf" ||
      (hlen >= 4 && memcmp(hdr, "glTF", 4) == 0))
    return FAM_MESH;
  if (ext == "jpg" || ext == "jpeg" ||
      (hlen >= 3 && hdr[0] == 0xFF && hdr[1] == 0xD8 && hdr[2] == 0xFF)) {
    st.has_jpg = true;
    return FAM_IMAGE;
  }
  if (ext == "j2k" || ext == "jp2" || ext == "jls" || ext == "jph") {
    st.has_j2k_jls = true;
    return FAM_IMAGE;
  }
  if (ext == "png" || ext == "apng" || ext == "mng" || ext == "jng" ||
      (hlen >= 4 && hdr[0] == 0x89 && hdr[1] == 'P' && hdr[2] == 'N' &&
       hdr[3] == 'G')) {
    st.has_png = true;
    return FAM_IMAGE;
  }
  if (ext == "gif" ||
      (hlen >= 6 && (memcmp(hdr, "GIF87a", 6) == 0 ||
                     memcmp(hdr, "GIF89a", 6) == 0))) {
    st.has_gif = true;
    return FAM_IMAGE;
  }
  if (ext == "webp" || ext == "fli" || ext == "flc" || ext == "ani" ||
      ext == "flif") {
    st.has_webp_anim = true;
    return FAM_IMAGE;
  }
  if (ext == "tif" || ext == "tiff" || ext == "fits" || ext == "fit") {
    st.has_raw16 = true;
    return FAM_IMAGE;
  }
  if (ext == "bmp" || ext == "tga" || ext == "pnm" || ext == "ppm" ||
      ext == "pgm" || ext == "pbm") {
    st.has_bmp_pnm = true;
    return FAM_IMAGE;
  }
  if (ext == "cso" || ext == "zso" ||
      (hlen >= 4 && (memcmp(hdr, "CISO", 4) == 0 ||
                     memcmp(hdr, "ZISO", 4) == 0))) {
    st.has_cso = true;
    return FAM_DISC;
  }
  if (is_cd_sync(hdr, hlen)) {
    st.has_ecm = true;
    return FAM_DISC;
  }
  if (ext == "npy" || (hlen >= 6 && memcmp(hdr, "\x93NUMPY", 6) == 0)) {
    st.has_npy = true;
    return FAM_SCIENTIFIC;
  }
  if (ext == "mca" || ext == "mcr") {
    st.has_mca = true;
    return FAM_SCIENTIFIC;
  }
  if (ext == "pcap" || ext == "pcapng" ||
      (hlen >= 4 && (memcmp(hdr, "\xA1\xB2\xC3\xD4", 4) == 0 ||
                     memcmp(hdr, "\xD4\xC3\xB2\xA1", 4) == 0 ||
                     memcmp(hdr, "\x0A\x0D\x0D\x0A", 4) == 0))) {
    st.has_pcap = true;
    return FAM_SCIENTIFIC;
  }
  if (is_rinex_obs_ext(ext)) {
    st.has_hatanaka = true;
    return FAM_SCIENTIFIC;
  }
  if (ext == "bik" || ext == "bk2" || ext == "mp4" || ext == "mkv" ||
      ext == "avi" || ext == "mov" || ext == "webm" || ext == "usm" ||
      ext == "ogv" || ext == "wmv")
    return FAM_VIDEO;
  if (ext == "aac" || ext == "m4a" || ext == "wma")
    return FAM_AUDIO_LOSSY;
  if (ext == "pak" || ext == "utoc" || ext == "ucas" || ext == "upk" ||
      ext == "uasset" || ext == "umap")
    return FAM_UNREAL;
  if (ext == "assets" || ext == "asset" || ext == "unity3d" || ext == "bundle" ||
      base == "globalgamemanagers" ||
      (hlen >= 7 && (memcmp(hdr, "UnityFS", 7) == 0 ||
                     memcmp(hdr, "UnityWe", 7) == 0 ||
                     memcmp(hdr, "UnityRa", 7) == 0)))
    return FAM_UNITY;
  if (ext == "bsa" || ext == "ba2" ||
      (hlen >= 4 && (memcmp(hdr, "BSA\0", 4) == 0 ||
                     memcmp(hdr, "BTDX", 4) == 0)))
    return FAM_BETHESDA;
  if (ext == "vpk" ||
      (hlen >= 4 && memcmp(hdr, "\x34\x12\xAA\x55", 4) == 0))
    return FAM_VPK;
  if (ext == "pdf" || ext == "swf" || ext == "bz2" ||
      (hlen >= 5 && memcmp(hdr, "%PDF-", 5) == 0) ||
      (hlen >= 3 && (memcmp(hdr, "FWS", 3) == 0 || memcmp(hdr, "CWS", 3) == 0 ||
                     memcmp(hdr, "ZWS", 3) == 0 || memcmp(hdr, "BZh", 3) == 0))) {
    st.has_pdf_swf_bz2 = true;
    return FAM_NESTED;
  }
  if (is_zip_ext(ext) || ext == "7z" || ext == "rar" || ext == "gz" ||
      ext == "tgz" || ext == "xz" || ext == "zst" ||
      ext == "tar" || ext == "cpk" || ext == "cab" || ext == "arc" ||
      (ext == "z" && hlen >= 2 && hdr[0] == 0x1F && hdr[1] == 0x9D) ||
      (hlen >= 4 && ((hdr[0] == 'P' && hdr[1] == 'K' && hdr[2] == 3 &&
                      hdr[3] == 4) ||
                     memcmp(hdr, "7z\xBC\xAF", 4) == 0 ||
                     memcmp(hdr, "\x28\xB5\x2F\xFD", 4) == 0 ||
                     memcmp(hdr, "CPK ", 4) == 0 ||
                     memcmp(hdr, "MSCF", 4) == 0)) ||
      (hlen >= 3 && hdr[0] == 0x1F && hdr[1] == 0x8B && hdr[2] == 0x08))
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

static bool parse_zip_structure(FILE *fp, uint64_t fsize, uint64_t max_cd,
                                ZipInfo &zi) {
  if (fsize < 22)
    return false;
  uint64_t tail_len = (fsize < kMaxZipEocdTail) ? fsize : kMaxZipEocdTail;
  uint64_t tail_off = fsize - tail_len;
  std::vector<unsigned char> tail((size_t)tail_len);
  if (!seek64(fp, tail_off) ||
      fread(&tail[0], 1, (size_t)tail_len, fp) != (size_t)tail_len)
    return false;

  int64_t eocd_pos = -1;
  for (int64_t i = (int64_t)tail_len - 22; i >= 0; i--) {
    if (tail[(size_t)i] == 0x50 && tail[(size_t)i + 1] == 0x4B &&
        tail[(size_t)i + 2] == 0x05 && tail[(size_t)i + 3] == 0x06) {
      uint16_t clen = rd_le16(&tail[(size_t)i + 20]);
      if ((uint64_t)i + 22 + (uint64_t)clen == tail_len) {
        eocd_pos = i;
        break;
      }
    }
  }
  if (eocd_pos < 0)
    return false;

  const unsigned char *eocd = &tail[(size_t)eocd_pos];
  uint64_t total_entries = rd_le16(eocd + 10);
  uint64_t cd_size = rd_le32(eocd + 12);
  uint64_t cd_offset = rd_le32(eocd + 16);

  /* Detect ZIP64 locator immediately preceding EOCD when sentinel fields hit. */
  if (total_entries == 0xFFFF || cd_size == 0xFFFFFFFFULL ||
      cd_offset == 0xFFFFFFFFULL) {
    zi.zip64 = true;
    if (eocd_pos >= 20) {
      const unsigned char *loc = &tail[(size_t)eocd_pos - 20];
      if (loc[0] == 0x50 && loc[1] == 0x4B && loc[2] == 0x06 &&
          loc[3] == 0x07) {
        uint64_t z64_off = rd_le64(loc + 8);
        unsigned char z64[56];
        if (z64_off <= fsize && sizeof(z64) <= fsize - z64_off &&
            seek64(fp, z64_off) &&
            fread(z64, 1, sizeof(z64), fp) == sizeof(z64) &&
            z64[0] == 0x50 && z64[1] == 0x4B && z64[2] == 0x06 &&
            z64[3] == 0x06) {
          total_entries = rd_le64(z64 + 32);
          cd_size = rd_le64(z64 + 40);
          cd_offset = rd_le64(z64 + 48);
        }
      }
    }
  }

  zi.parsed = true;
  zi.total_entries = total_entries;
  if (cd_offset >= fsize || cd_size == 0) {
    if (total_entries > 0)
      zi.truncated_cd = true;
    return true;
  }

  uint64_t avail = fsize - cd_offset;
  uint64_t read_len = (cd_size < avail) ? cd_size : avail;
  if (read_len > max_cd) {
    read_len = max_cd;
    zi.truncated_cd = true;
  }
  if (cd_size > avail)
    zi.truncated_cd = true;

  std::vector<unsigned char> cd((size_t)read_len);
  if (!seek64(fp, cd_offset) ||
      fread(&cd[0], 1, (size_t)read_len, fp) != (size_t)read_len) {
    zi.truncated_cd = true;
    return true;
  }

  size_t pos = 0;
  while (pos + 46 <= cd.size() && zi.scanned_entries < kMaxCdEntriesScan) {
    const unsigned char *h = &cd[pos];
    if (h[0] != 0x50 || h[1] != 0x4B || h[2] != 0x01 || h[3] != 0x02)
      break;
    uint16_t gpbf = rd_le16(h + 8);
    uint16_t method = rd_le16(h + 10);
    uint16_t fn_len = rd_le16(h + 28);
    uint16_t ex_len = rd_le16(h + 30);
    uint16_t cm_len = rd_le16(h + 32);
    size_t next = pos + 46 + (size_t)fn_len + (size_t)ex_len + (size_t)cm_len;
    if (next > cd.size()) {
      zi.truncated_cd = true;
      break;
    }
    zi.scanned_entries++;
    if (gpbf & 0x0001u)
      zi.encrypted++;
    if (gpbf & 0x0008u)
      zi.data_desc++;
    if (method == 0)
      zi.stored++;
    else if (method == 8)
      zi.deflate++;
    else
      zi.other_methods++;
    pos = next;
  }
  if (zi.scanned_entries < zi.total_entries)
    zi.truncated_cd = true;
  return true;
}

static bool parse_ue_pak_footer(FILE *fp, uint64_t fsize, UePakInfo &ui) {
  if (fsize < 44)
    return false;
  uint64_t tail_len = (fsize < kMaxUeFooterTail) ? fsize : kMaxUeFooterTail;
  std::vector<unsigned char> tail((size_t)tail_len);
  if (!seek64(fp, fsize - tail_len) ||
      fread(&tail[0], 1, (size_t)tail_len, fp) != (size_t)tail_len)
    return false;
  /* UE4/UE5 pak footer magic 0x5A6F12E1 LE followed by u32 version (1..12) */
  for (int64_t i = (int64_t)tail_len - 44; i >= 0; i--) {
    if (tail[(size_t)i] == 0xE1 && tail[(size_t)i + 1] == 0x12 &&
        tail[(size_t)i + 2] == 0x6F && tail[(size_t)i + 3] == 0x5A) {
      uint32_t ver = rd_le32(&tail[(size_t)i + 4]);
      if (ver >= 1 && ver <= 12) {
        ui.parsed = true;
        ui.version = ver;
        if (ver >= 4 && i >= 1 && tail[(size_t)i - 1] == 1)
          ui.encrypted = true;
        return true;
      }
    }
  }
  return false;
}

static std::string zip_hint_cls(const ZipInfo &zi) {
  if (!zi.parsed)
    return "nest (cls-nest)";
  if (zi.encrypted > 0)
    return "storing (encrypted ZIP)";
  if (zi.zip64)
    return "xtool:deflate / reflate (ZIP64; cls-nest skips ZIP64)";
  if (zi.data_desc > 0 && zi.deflate > 0)
    return "xtool:deflate / reflate (bit-3 data descriptor; cls-nest skips bit 3)";
  if (zi.deflate > 0 || zi.stored > 0)
    return zi.other_methods > 0 ? "nest (cls-nest, mixed methods)"
                                : "nest (cls-nest)";
  if (zi.other_methods > 0)
    return "storing / xtool (non-deflate ZIP method)";
  return "nest (cls-nest)";
}

static bool inspect_nested(const char *disk_path, const std::string &rel_path,
                           const std::string &rel_l, uint64_t entry_size,
                           const unsigned char *hdr, size_t hlen,
                           bool is_list, int depth, uint64_t max_cd,
                           const fpm_cls::ClsInventory &cls_inv,
                           FILE *fp_open, NestedEntry &out) {
  std::string base = basename_lower(rel_l);
  std::string ext = ext_of(base);
  out = NestedEntry();
  out.path = rel_path;
  out.size = entry_size;
  out.magic_ok = -1;

  bool is_zip = is_zip_ext(ext) ||
                (hlen >= 4 && hdr[0] == 'P' && hdr[1] == 'K' && hdr[2] == 3 &&
                 hdr[3] == 4);
  if (is_zip) {
    out.kind = "zip";
    if (!is_list && fp_open) {
      bool hdr_ok = (hlen >= 4 && hdr[0] == 'P' && hdr[1] == 'K' &&
                     (hdr[2] == 3 || hdr[2] == 5 || hdr[2] == 7));
      if (depth >= 1) {
        uint64_t fsize = file_size64(fp_open);
        parse_zip_structure(fp_open, fsize, max_cd, out.zip);
      }
      out.magic_ok = (hdr_ok || out.zip.parsed) ? 1 : 0;
    }
    out.hint_cls = zip_hint_cls(out.zip);
    return true;
  }
  if (ext == "gz" || ext == "tgz" ||
      (hlen >= 3 && hdr[0] == 0x1F && hdr[1] == 0x8B && hdr[2] == 0x08)) {
    out.kind = "gzip";
    if (!is_list)
      out.magic_ok = (hlen >= 3 && hdr[0] == 0x1F && hdr[1] == 0x8B &&
                      hdr[2] == 0x08)
                         ? 1
                         : 0;
    out.hint_cls = "nest (cls-nest)";
    return true;
  }
  if (ext == "tar") {
    out.kind = "tar";
    if (!is_list && fp_open) {
      unsigned char blk[512];
      if (seek64(fp_open, 0) && fread(blk, 1, sizeof(blk), fp_open) >= 263)
        out.magic_ok = (memcmp(blk + 257, "ustar", 5) == 0) ? 1 : 0;
      else
        out.magic_ok = 0;
    }
    out.hint_cls = "nest (cls-nest)";
    return true;
  }
  if (ext == "zst" ||
      (hlen >= 4 && memcmp(hdr, "\x28\xB5\x2F\xFD", 4) == 0)) {
    out.kind = "zstd";
    if (!is_list)
      out.magic_ok =
          (hlen >= 4 && memcmp(hdr, "\x28\xB5\x2F\xFD", 4) == 0) ? 1 : 0;
    out.hint_cls = "nest (exact re-encode) / xtool:zstd";
    return true;
  }
  if (ext == "z" && hlen >= 2 && hdr[0] == 0x1F && hdr[1] == 0x9D) {
    out.kind = "lzw_z";
    out.magic_ok = 1;
    out.hint_cls = "nest (cls-nest)";
    return true;
  }
  if (ext == "pdf" || (hlen >= 5 && memcmp(hdr, "%PDF-", 5) == 0)) {
    out.kind = "pdf";
    if (!is_list)
      out.magic_ok = (hlen >= 5 && memcmp(hdr, "%PDF-", 5) == 0) ? 1 : 0;
    out.hint_cls = cls_inv.has("precomp2") ? "precomp2 (cls-precomp2)"
                                           : "precomp (cls-precomp)";
    return true;
  }
  if (ext == "swf" ||
      (hlen >= 3 && (memcmp(hdr, "FWS", 3) == 0 || memcmp(hdr, "CWS", 3) == 0 ||
                     memcmp(hdr, "ZWS", 3) == 0))) {
    out.kind = "swf";
    if (!is_list)
      out.magic_ok = (hlen >= 3 && (memcmp(hdr, "FWS", 3) == 0 ||
                                    memcmp(hdr, "CWS", 3) == 0 ||
                                    memcmp(hdr, "ZWS", 3) == 0))
                         ? 1
                         : 0;
    out.hint_cls = cls_inv.has("precomp2") ? "precomp2 (cls-precomp2)"
                                           : "precomp (cls-precomp)";
    return true;
  }
  if (ext == "bz2" || (hlen >= 3 && memcmp(hdr, "BZh", 3) == 0)) {
    out.kind = "bzip2";
    if (!is_list)
      out.magic_ok = (hlen >= 3 && memcmp(hdr, "BZh", 3) == 0) ? 1 : 0;
    out.hint_cls = cls_inv.has("precomp2") ? "precomp2 (cls-precomp2)"
                                           : "precomp (cls-precomp)";
    return true;
  }
  if (ext == "gif" ||
      (hlen >= 6 && (memcmp(hdr, "GIF87a", 6) == 0 ||
                     memcmp(hdr, "GIF89a", 6) == 0))) {
    out.kind = "gif";
    if (!is_list)
      out.magic_ok = (hlen >= 6 && (memcmp(hdr, "GIF87a", 6) == 0 ||
                                    memcmp(hdr, "GIF89a", 6) == 0))
                         ? 1
                         : 0;
    out.hint_cls = cls_inv.has("paia") ? "paia (cls-paia)"
                                       : "precomp (cls-precomp)";
    return true;
  }
  if (ext == "pak") {
    out.kind = "unreal_pak";
    if (!is_list && fp_open && depth >= 1) {
      uint64_t fsize = file_size64(fp_open);
      out.magic_ok = parse_ue_pak_footer(fp_open, fsize, out.ue_pak) ? 1 : 0;
    }
    if (out.ue_pak.parsed && out.ue_pak.encrypted)
      out.hint_cls = "xtool:ue4:k=<hex> (encrypted index; may need oodle)";
    else
      out.hint_cls = "xtool:ue4 (may need oodle for UE4/UE5 Oodle)";
    return true;
  }
  if (ext == "utoc" || ext == "ucas") {
    out.kind = "unreal_iostore";
    if (!is_list && ext == "utoc")
      out.magic_ok =
          (hlen >= 16 && memcmp(hdr, "-==--==--==--==-", 16) == 0) ? 1 : 0;
    out.hint_cls = "xtool:ue4 (IoStore; check oodle)";
    return true;
  }
  if (ext == "assets" || ext == "asset" || ext == "unity3d" || ext == "bundle" ||
      base == "globalgamemanagers" ||
      (hlen >= 7 && (memcmp(hdr, "UnityFS", 7) == 0 ||
                     memcmp(hdr, "UnityWe", 7) == 0 ||
                     memcmp(hdr, "UnityRa", 7) == 0))) {
    out.kind = "unity";
    if (!is_list) {
      if (hlen >= 7 && (memcmp(hdr, "UnityFS", 7) == 0 ||
                        memcmp(hdr, "UnityWe", 7) == 0 ||
                        memcmp(hdr, "UnityRa", 7) == 0))
        out.magic_ok = 1;
      else if (ext == "unity3d" || ext == "bundle")
        out.magic_ok = 0;
      else
        out.magic_ok = -1; /* serialized .assets/globalgamemanagers vary by version */
    }
    out.hint_cls = cls_inv.has("precomp2")
                       ? "xtool:unity / precomp2 (UnityFS)"
                       : "xtool:unity";
    return true;
  }
  if (ext == "bsa" || ext == "ba2" ||
      (hlen >= 4 && (memcmp(hdr, "BSA\0", 4) == 0 ||
                     memcmp(hdr, "BTDX", 4) == 0))) {
    out.kind = "bethesda";
    if (!is_list)
      out.magic_ok = (hlen >= 4 && (memcmp(hdr, "BSA\0", 4) == 0 ||
                                    memcmp(hdr, "BTDX", 4) == 0))
                         ? 1
                         : 0;
    out.hint_cls = "xtool:bsa";
    return true;
  }
  if (ext == "cpk" || (hlen >= 4 && memcmp(hdr, "CPK ", 4) == 0)) {
    out.kind = "cpk";
    if (!is_list)
      out.magic_ok = (hlen >= 4 && memcmp(hdr, "CPK ", 4) == 0) ? 1 : 0;
    out.hint_cls = "xtool:crilayla";
    return true;
  }
  if (ext == "cab" || (hlen >= 4 && memcmp(hdr, "MSCF", 4) == 0)) {
    out.kind = "cab";
    if (!is_list)
      out.magic_ok = (hlen >= 4 && memcmp(hdr, "MSCF", 4) == 0) ? 1 : 0;
    out.hint_cls = "no native parser (generic xtool scan / storing)";
    return true;
  }
  if (ext == "vpk" ||
      (hlen >= 4 && memcmp(hdr, "\x34\x12\xAA\x55", 4) == 0)) {
    out.kind = "vpk";
    if (!is_list)
      out.magic_ok =
          (hlen >= 4 && memcmp(hdr, "\x34\x12\xAA\x55", 4) == 0) ? 1 : 0;
    out.hint_cls = "no native parser (generic xtool / srep+lzma)";
    return true;
  }
  if (ext == "7z" || (hlen >= 4 && memcmp(hdr, "7z\xBC\xAF", 4) == 0)) {
    out.kind = "7z";
    if (!is_list)
      out.magic_ok = (hlen >= 4 && memcmp(hdr, "7z\xBC\xAF", 4) == 0) ? 1 : 0;
    out.hint_cls = "storing (already compressed)";
    return true;
  }
  if (ext == "rar" || (hlen >= 4 && memcmp(hdr, "Rar!", 4) == 0)) {
    out.kind = "rar";
    if (!is_list)
      out.magic_ok = (hlen >= 4 && memcmp(hdr, "Rar!", 4) == 0) ? 1 : 0;
    out.hint_cls = "storing (already compressed)";
    return true;
  }
  if (ext == "xz" ||
      (hlen >= 6 && memcmp(hdr, "\xFD" "7zXZ\x00", 6) == 0)) {
    out.kind = "xz";
    if (!is_list)
      out.magic_ok =
          (hlen >= 6 && memcmp(hdr, "\xFD" "7zXZ\x00", 6) == 0) ? 1 : 0;
    out.hint_cls = "storing (already compressed)";
    return true;
  }
  (void)disk_path;
  return false;
}

static void tokenize_path(const std::string &rel_l,
                          std::vector<std::string> &tokens) {
  fpm_lang::tokenize_path(rel_l, tokens);
}

static bool starts_with(const std::string &s, const char *prefix) {
  size_t plen = strlen(prefix);
  return s.size() >= plen && memcmp(s.data(), prefix, plen) == 0;
}

static bool has_token(const std::vector<std::string> &tokens, const char *tok) {
  for (size_t i = 0; i < tokens.size(); i++) {
    if (tokens[i] == tok)
      return true;
  }
  return false;
}

struct PeSection {
  uint32_t va;
  uint32_t vsize;
  uint32_t raw_ptr;
  uint32_t raw_size;
};

static bool rva_to_off(uint32_t rva, const std::vector<PeSection> &secs,
                       uint64_t fsize, uint64_t &out_off) {
  for (size_t i = 0; i < secs.size(); i++) {
    uint32_t span = (secs[i].vsize > secs[i].raw_size) ? secs[i].vsize
                                                       : secs[i].raw_size;
    if (rva >= secs[i].va && (uint64_t)(rva - secs[i].va) < (uint64_t)span) {
      uint64_t delta = (uint64_t)(rva - secs[i].va);
      if (delta >= secs[i].raw_size)
        return false;
      uint64_t off = (uint64_t)secs[i].raw_ptr + delta;
      if (off >= fsize)
        return false;
      out_off = off;
      return true;
    }
  }
  return false;
}

static bool find_rsrc_subdir_entry(FILE *fp, uint64_t dir_off, uint64_t fsize,
                                   bool match_id, uint32_t want_id,
                                   bool &is_subdir, uint32_t &target_rel) {
  unsigned char hdr[16];
  if (dir_off + sizeof(hdr) > fsize || !seek64(fp, dir_off) ||
      fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr))
    return false;
  uint16_t n_named = rd_le16(hdr + 12);
  uint16_t n_id = rd_le16(hdr + 14);
  uint32_t total = (uint32_t)n_named + (uint32_t)n_id;
  if (total > 128)
    total = 128;
  uint32_t start = match_id ? (uint32_t)n_named : 0;
  for (uint32_t i = start; i < total; i++) {
    unsigned char ent[8];
    uint64_t eoff = dir_off + 16 + (uint64_t)i * 8;
    if (eoff + 8 > fsize || !seek64(fp, eoff) || fread(ent, 1, 8, fp) != 8)
      return false;
    uint32_t name = rd_le32(ent);
    uint32_t off = rd_le32(ent + 4);
    if (match_id) {
      if ((name & 0x80000000u) || (name & 0xFFFFu) != want_id)
        continue;
    }
    is_subdir = (off & 0x80000000u) != 0;
    target_rel = off & 0x7FFFFFFFu;
    return true;
  }
  return false;
}

/* Strictly read-only, bounded PE header + .rsrc RT_VERSION (VS_FIXEDFILEINFO). */
static void parse_pe_version_info(FILE *fp, PeVersionInfo &info) {
  info = PeVersionInfo();
  info.pe_ok = 0;
  if (!fp)
    return;
  uint64_t fsize = file_size64(fp);
  if (fsize < 64)
    return;
  unsigned char dos[64];
  if (!seek64(fp, 0) || fread(dos, 1, sizeof(dos), fp) != sizeof(dos))
    return;
  if (dos[0] != 'M' || dos[1] != 'Z')
    return;
  uint32_t lfanew = rd_le32(dos + 0x3C);
  if (lfanew < 64 || lfanew > 16u * 1024u * 1024u ||
      (uint64_t)lfanew + 24 > fsize)
    return;

  unsigned char pe[24];
  if (!seek64(fp, lfanew) || fread(pe, 1, sizeof(pe), fp) != sizeof(pe))
    return;
  if (pe[0] != 'P' || pe[1] != 'E' || pe[2] != 0 || pe[3] != 0)
    return;

  info.pe_ok = 1;
  uint16_t machine = rd_le16(pe + 4);
  if (machine == 0x014Cu)
    info.arch = "x86";
  else if (machine == 0x8664u)
    info.arch = "x64";
  else if (machine == 0xAA64u)
    info.arch = "arm64";
  else
    info.arch = "unknown";

  uint16_t num_sec = rd_le16(pe + 6);
  uint16_t opt_size = rd_le16(pe + 20);
  if (num_sec == 0 || num_sec > 96 || opt_size < 96 || opt_size > 4096)
    return;
  uint64_t opt_off = (uint64_t)lfanew + 24;
  uint64_t sec_off = opt_off + (uint64_t)opt_size;
  if (sec_off + (uint64_t)num_sec * 40 > fsize)
    return;

  std::vector<unsigned char> opt(opt_size);
  if (!seek64(fp, opt_off) || fread(&opt[0], 1, opt_size, fp) != opt_size)
    return;
  uint16_t opt_magic = rd_le16(&opt[0]);
  bool is64 = false;
  if (opt_magic == 0x020Bu)
    is64 = true;
  else if (opt_magic != 0x010Bu)
    return;

  size_t rva_cnt_off = is64 ? 108 : 92;
  size_t dd_off = is64 ? 112 : 96;
  uint32_t rsrc_rva = 0, rsrc_size = 0;
  if (rva_cnt_off + 4 <= opt.size() && dd_off + 24 <= opt.size()) {
    uint32_t num_rva = rd_le32(&opt[rva_cnt_off]);
    if (num_rva > 2) {
      rsrc_rva = rd_le32(&opt[dd_off + 16]);
      rsrc_size = rd_le32(&opt[dd_off + 20]);
    }
  }

  std::vector<PeSection> secs;
  secs.reserve(num_sec);
  bool has_rsrc_sec = false;
  for (uint16_t i = 0; i < num_sec; i++) {
    unsigned char sh[40];
    if (!seek64(fp, sec_off + (uint64_t)i * 40) ||
        fread(sh, 1, sizeof(sh), fp) != sizeof(sh))
      return;
    if (memcmp(sh, ".rsrc\0", 6) == 0)
      has_rsrc_sec = true;
    PeSection s;
    s.vsize = rd_le32(sh + 8);
    s.va = rd_le32(sh + 12);
    s.raw_size = rd_le32(sh + 16);
    s.raw_ptr = rd_le32(sh + 20);
    secs.push_back(s);
  }
  info.has_rsrc = has_rsrc_sec || (rsrc_rva != 0 && rsrc_size > 0);
  if (rsrc_rva == 0 || rsrc_size == 0)
    return;

  uint64_t rsrc_base = 0;
  if (!rva_to_off(rsrc_rva, secs, fsize, rsrc_base))
    return;

  bool is_sub = false;
  uint32_t rel1 = 0, rel2 = 0, rel3 = 0;
  if (!find_rsrc_subdir_entry(fp, rsrc_base, fsize, true, 16u, is_sub, rel1) ||
      !is_sub)
    return;
  if (!find_rsrc_subdir_entry(fp, rsrc_base + rel1, fsize, false, 0, is_sub,
                              rel2) ||
      !is_sub)
    return;
  if (!find_rsrc_subdir_entry(fp, rsrc_base + rel2, fsize, false, 0, is_sub,
                              rel3) ||
      is_sub)
    return;

  unsigned char data_ent[16];
  if (rsrc_base + rel3 + 16 > fsize || !seek64(fp, rsrc_base + rel3) ||
      fread(data_ent, 1, 16, fp) != 16)
    return;
  uint32_t ver_rva = rd_le32(data_ent);
  uint32_t ver_size = rd_le32(data_ent + 4);
  if (ver_size < 52)
    return;
  if (ver_size > 65536u)
    ver_size = 65536u;
  uint64_t ver_off = 0;
  if (!rva_to_off(ver_rva, secs, fsize, ver_off) || ver_off + ver_size > fsize)
    return;

  std::vector<unsigned char> vbuf(ver_size);
  if (!seek64(fp, ver_off) || fread(&vbuf[0], 1, ver_size, fp) != ver_size)
    return;
  for (size_t i = 0; i + 52 <= vbuf.size(); i += 4) {
    if (rd_le32(&vbuf[i]) == 0xFEEF04BDu &&
        rd_le32(&vbuf[i + 4]) == 0x00010000u) {
      uint32_t fms = rd_le32(&vbuf[i + 8]);
      uint32_t fls = rd_le32(&vbuf[i + 12]);
      uint32_t pms = rd_le32(&vbuf[i + 16]);
      uint32_t pls = rd_le32(&vbuf[i + 20]);
      char fb[64], pb[64];
      snprintf(fb, sizeof(fb), "%u.%u.%u.%u", (unsigned)(fms >> 16),
               (unsigned)(fms & 0xFFFFu), (unsigned)(fls >> 16),
               (unsigned)(fls & 0xFFFFu));
      snprintf(pb, sizeof(pb), "%u.%u.%u.%u", (unsigned)(pms >> 16),
               (unsigned)(pms & 0xFFFFu), (unsigned)(pls >> 16),
               (unsigned)(pls & 0xFFFFu));
      info.file_version = fb;
      info.product_version = pb;
      break;
    }
  }
}

static std::string infer_arch_from_name(const std::string &base) {
  if (base.find("arm64") != std::string::npos)
    return "arm64";
  if (base.find("x64") != std::string::npos ||
      base.find("amd64") != std::string::npos ||
      base.find("win64") != std::string::npos)
    return "x64";
  if (base.find("x86") != std::string::npos ||
      base.find("win32") != std::string::npos)
    return "x86";
  return "unknown";
}

static std::string vc_family_from_version(const std::string &ver) {
  if (starts_with(ver, "8."))
    return "vcredist_2005";
  if (starts_with(ver, "9."))
    return "vcredist_2008";
  if (starts_with(ver, "10."))
    return "vcredist_2010";
  if (starts_with(ver, "11."))
    return "vcredist_2012";
  if (starts_with(ver, "12."))
    return "vcredist_2013";
  if (starts_with(ver, "14."))
    return "vcredist_2015_2022";
  return "";
}

static std::string classify_vc_year(const std::string &base,
                                    const std::vector<std::string> &tokens) {
  if (base.find("2005") != std::string::npos || has_token(tokens, "2005"))
    return "vcredist_2005";
  if (base.find("2008") != std::string::npos || has_token(tokens, "2008"))
    return "vcredist_2008";
  if (base.find("2010") != std::string::npos || has_token(tokens, "2010"))
    return "vcredist_2010";
  if (base.find("2012") != std::string::npos || has_token(tokens, "2012"))
    return "vcredist_2012";
  if (base.find("2013") != std::string::npos || has_token(tokens, "2013"))
    return "vcredist_2013";
  if (base.find("2015") != std::string::npos ||
      base.find("2017") != std::string::npos ||
      base.find("2019") != std::string::npos ||
      base.find("2022") != std::string::npos ||
      has_token(tokens, "2015") || has_token(tokens, "2017") ||
      has_token(tokens, "2019") || has_token(tokens, "2022"))
    return "vcredist_2015_2022";
  return "vcredist";
}

/* Classify redistributable installers vs runtime DLLs (never auto-exclude
 * everything in Support/ or runtime DLLs sitting beside the game exe). */
static bool classify_redist_entry(const char *rel_path, const std::string &rel_l,
                                  const std::vector<std::string> &tokens,
                                  uint64_t size, bool is_list, FILE *fp_open,
                                  RedistEntry &out) {
  std::string base = basename_lower(rel_l);
  std::string ext = ext_of(base);
  bool in_dir = has_token(tokens, "commonredist") ||
                has_token(tokens, "redist") || has_token(tokens, "support");

  std::string role, family;
  if (ext == "dll") {
    if (starts_with(base, "msvcp") || starts_with(base, "msvcr") ||
        starts_with(base, "vcruntime") || starts_with(base, "concrt") ||
        starts_with(base, "vccorlib") || starts_with(base, "vcomp") ||
        starts_with(base, "mfc1") || base == "ucrtbase.dll" ||
        starts_with(base, "api-ms-win-crt-")) {
      role = "runtime-dll";
      family = "vcredist";
    } else if (starts_with(base, "d3dcompiler_") || starts_with(base, "d3dx9_") ||
               starts_with(base, "d3dx10_") || starts_with(base, "d3dx11_") ||
               starts_with(base, "d3dcsx_") || starts_with(base, "xinput") ||
               starts_with(base, "xaudio2_") || starts_with(base, "xapofx") ||
               base == "dsetup.dll" || base == "dsetup32.dll") {
      role = "runtime-dll";
      family = "directx";
    } else if (base == "openal32.dll" || base == "soft_oal.dll" ||
               base == "wrap_oal.dll") {
      role = "runtime-dll";
      family = "openal";
    } else if (starts_with(base, "physx") || starts_with(base, "pxfoundation")) {
      role = "runtime-dll";
      family = "physx";
    }
  } else if (ext == "exe" || ext == "msi") {
    if (starts_with(base, "vc_redist") || starts_with(base, "vcredist") ||
        (has_token(tokens, "vcredist") && in_dir)) {
      role = "installer";
      family = classify_vc_year(base, tokens);
    } else if (starts_with(base, "dotnetfx") || starts_with(base, "ndp") ||
               starts_with(base, "dotnet-runtime") ||
               starts_with(base, "windowsdesktop-runtime") ||
               (has_token(tokens, "dotnet") && in_dir)) {
      role = "installer";
      family = "dotnet";
    } else if (base == "dxsetup.exe" || base == "dxwebsetup.exe" ||
               (has_token(tokens, "directx") && in_dir &&
                starts_with(base, "dx"))) {
      role = "installer";
      family = "directx";
    } else if (starts_with(base, "xnafx") ||
               (has_token(tokens, "xnafx") && in_dir) ||
               (has_token(tokens, "xna") && in_dir)) {
      role = "installer";
      family = "xna";
    } else if (base == "oalinst.exe" || (has_token(tokens, "openal") && in_dir)) {
      role = "installer";
      family = "openal";
    } else if (starts_with(base, "physx") ||
               (has_token(tokens, "physx") && in_dir)) {
      role = "installer";
      family = "physx";
    } else if (starts_with(base, "ueprereqsetup") ||
               starts_with(base, "ue4prereqsetup") ||
               starts_with(base, "ue5prereqsetup") ||
               starts_with(base, "unrealengineprereq")) {
      role = "installer";
      family = "ue_prereq";
    }
  } else if (ext == "cab" &&
             (has_token(tokens, "directx") || has_token(tokens, "dxredist"))) {
    role = "installer";
    family = "directx";
  }

  if (role.empty())
    return false;

  out = RedistEntry();
  out.path = rel_path;
  out.role = role;
  out.family = family;
  out.in_redist_dir = in_dir;
  out.size = size;
  out.arch = infer_arch_from_name(base);

  if (!is_list && fp_open && (ext == "exe" || ext == "dll")) {
    parse_pe_version_info(fp_open, out.pe);
    if (out.pe.pe_ok == 1 && !out.pe.arch.empty() && out.pe.arch != "unknown")
      out.arch = out.pe.arch;
    if (out.family == "vcredist" && !out.pe.file_version.empty()) {
      std::string by_ver = vc_family_from_version(out.pe.file_version);
      if (!by_ver.empty())
        out.family = by_ver;
    }
  }
  return true;
}

static void write_json_str(FILE *fp, const char *s);

static void emit_redist_outputs(const RepackState &st, FPM_CALLBACK cb,
                                void *inst) {
  if (!st.redist_out_path.empty()) {
    fpm_util::AtomicFile af;
    if (!af.open_temp(st.redist_out_path, false)) {
      std::string err = "cannot write redist JSONL report: " + st.redist_out_path;
      cb(inst, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_WARN);
    } else {
      FILE *fp = af.fp();
      for (size_t i = 0; i < st.redist_items.size(); i++) {
        const RedistEntry &r = st.redist_items[i];
        fputs("{\"record\":\"redist\",\"path\":", fp);
        write_json_str(fp, r.path.c_str());
        fputs(",\"role\":", fp);
        write_json_str(fp, r.role.c_str());
        fputs(",\"family\":", fp);
        write_json_str(fp, r.family.c_str());
        fputs(",\"arch\":", fp);
        write_json_str(fp, r.arch.c_str());
        fprintf(fp, ",\"in_redist_dir\":%s,\"size\":%llu,\"pe_ok\":",
                r.in_redist_dir ? "true" : "false",
                (unsigned long long)r.size);
        if (r.pe.pe_ok < 0)
          fputs("null", fp);
        else
          fputs(r.pe.pe_ok ? "true" : "false", fp);
        fprintf(fp, ",\"has_rsrc\":%s,\"file_version\":",
                r.pe.has_rsrc ? "true" : "false");
        write_json_str(fp, r.pe.file_version.c_str());
        fputs(",\"product_version\":", fp);
        write_json_str(fp, r.pe.product_version.c_str());
        fputs(",\"duplicate_of\":", fp);
        if (r.duplicate_of.empty())
          fputs("null", fp);
        else
          write_json_str(fp, r.duplicate_of.c_str());
        fputs("}\n", fp);
      }
      fprintf(fp,
              "{\"record\":\"summary\",\"installers\":%llu,"
              "\"installer_bytes\":%llu,\"runtime_dlls\":%llu,"
              "\"runtime_dll_bytes\":%llu,\"duplicates\":%llu}\n",
              (unsigned long long)st.redist_installers,
              (unsigned long long)st.redist_installer_bytes,
              (unsigned long long)st.redist_runtime_dlls,
              (unsigned long long)st.redist_runtime_dll_bytes,
              (unsigned long long)st.redist_dups);
      if (!af.commit()) {
        std::string err = "cannot commit redist JSONL report: " + st.redist_out_path;
        cb(inst, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_WARN);
      } else {
        std::string msg = "wrote redist JSONL report: " + st.redist_out_path;
        cb(inst, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_INFO);
      }
    }
  }
  if (!st.redist_lst_path.empty()) {
    fpm_util::AtomicFile af;
    if (!af.open_temp(st.redist_lst_path, false)) {
      std::string err = "cannot write redist list: " + st.redist_lst_path;
      cb(inst, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_WARN);
    } else {
      FILE *fp = af.fp();
      for (size_t i = 0; i < st.redist_lst_entries.size(); i++) {
        fputs(st.redist_lst_entries[i].c_str(), fp);
        fputc('\n', fp);
      }
      if (!af.commit()) {
        std::string err = "cannot commit redist list: " + st.redist_lst_path;
        cb(inst, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_WARN);
      } else {
        std::string msg = "wrote redist installer list: " + st.redist_lst_path;
        cb(inst, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_INFO);
      }
    }
  }
  if (!st.noredist_lst_path.empty()) {
    fpm_util::AtomicFile af;
    if (!af.open_temp(st.noredist_lst_path, false)) {
      std::string err = "cannot write noredist list: " + st.noredist_lst_path;
      cb(inst, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_WARN);
    } else {
      FILE *fp = af.fp();
      for (size_t i = 0; i < st.noredist_lst_entries.size(); i++) {
        fputs(st.noredist_lst_entries[i].c_str(), fp);
        fputc('\n', fp);
      }
      if (!af.commit()) {
        std::string err = "cannot commit noredist list: " + st.noredist_lst_path;
        cb(inst, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_WARN);
      } else {
        std::string msg = "wrote noredist file list: " + st.noredist_lst_path;
        cb(inst, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_INFO);
      }
    }
  }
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

static std::string detect_lang(const std::string &rel_l,
                               const std::vector<std::string> &tokens) {
  fpm_lang::LangMatch m;
  if (!fpm_lang::detect_lang_detailed(rel_l, tokens, m))
    return "";
  return m.base_code;
}

static void write_json_str(FILE *fp, const char *s) {
  fputc('"', fp);
  if (s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
      if (*p == '"')
        fputs("\\\"", fp);
      else if (*p == '\\')
        fputs("\\\\", fp);
      else if (*p == '\n')
        fputs("\\n", fp);
      else if (*p == '\r')
        fputs("\\r", fp);
      else if (*p == '\t')
        fputs("\\t", fp);
      else if (*p < 0x20)
        fprintf(fp, "\\u%04x", *p);
      else
        fputc((int)*p, fp);
    }
  }
  fputc('"', fp);
}

static bool nested_size_desc(const NestedEntry &a, const NestedEntry &b) {
  return a.size > b.size;
}

static std::string suggest_nested_chain(const RepackState &st) {
  bool need_nest = false, need_precomp = false, need_paia = false;
  bool need_unity = false, need_ue4 = false, need_bsa = false, need_cri = false;
  bool need_zip_alt = false;
  for (size_t i = 0; i < st.nested_items.size(); i++) {
    const NestedEntry &it = st.nested_items[i];
    if (it.kind == "zip") {
      if (it.zip.parsed && it.zip.encrypted > 0)
        continue;
      if (it.zip.parsed && (it.zip.zip64 || (it.zip.data_desc > 0 && it.zip.deflate > 0)))
        need_zip_alt = true;
      else
        need_nest = true;
    } else if (it.kind == "gzip" || it.kind == "tar" || it.kind == "zstd" ||
               it.kind == "lzw_z") {
      need_nest = true;
    } else if (it.kind == "pdf" || it.kind == "swf" || it.kind == "bzip2") {
      need_precomp = true;
    } else if (it.kind == "gif") {
      if (st.cls_inv.has("paia"))
        need_paia = true;
      else
        need_precomp = true;
    } else if (it.kind == "unity") {
      need_unity = true;
    } else if (it.kind == "unreal_pak" || it.kind == "unreal_iostore") {
      need_ue4 = true;
    } else if (it.kind == "bethesda") {
      need_bsa = true;
    } else if (it.kind == "cpk") {
      need_cri = true;
    }
  }

  std::string chain = "-m";
  bool any = false;
  if (need_ue4) {
    chain += any ? "+" : "";
    chain += "xtool:ue4";
    any = true;
  }
  if (need_unity) {
    chain += any ? "+" : "";
    chain += "xtool:unity";
    any = true;
  }
  if (need_bsa) {
    chain += any ? "+" : "";
    chain += "xtool:bsa";
    any = true;
  }
  if (need_cri) {
    chain += any ? "+" : "";
    chain += "xtool:crilayla";
    any = true;
  }
  if (need_zip_alt) {
    chain += any ? "+" : "";
    chain += "xtool:deflate";
    any = true;
  }
  if (need_nest) {
    chain += any ? "+" : "";
    chain += "nest";
    any = true;
  }
  if (need_paia) {
    chain += any ? "+" : "";
    chain += "paia";
    any = true;
  }
  if (need_precomp) {
    chain += any ? "+" : "";
    chain += st.cls_inv.has("precomp2") ? "precomp2" : "precomp";
    any = true;
  }
  chain += any ? "+srep+lzma:max" : "srep+lzma:max";
  return chain;
}

static void write_nested_item_json(FILE *fp, const NestedEntry &it,
                                   bool with_record_tag) {
  fputs(with_record_tag ? "{\"record\":\"nested\",\"path\":" : "{\"path\":",
        fp);
  write_json_str(fp, it.path.c_str());
  fputs(",\"kind\":", fp);
  write_json_str(fp, it.kind.c_str());
  fputs(",\"magic_ok\":", fp);
  if (it.magic_ok < 0)
    fputs("null", fp);
  else
    fputs(it.magic_ok ? "true" : "false", fp);
  fprintf(fp, ",\"size\":%llu,\"hint_cls\":", (unsigned long long)it.size);
  write_json_str(fp, it.hint_cls.c_str());
  if (it.zip.parsed) {
    fprintf(fp,
            ",\"zip\":{\"entries\":%llu,\"scanned\":%llu,\"stored\":%llu,"
            "\"deflate\":%llu,\"other_methods\":%llu,\"encrypted\":%llu,"
            "\"data_desc\":%llu,\"zip64\":%s,\"truncated_cd\":%s}",
            (unsigned long long)it.zip.total_entries,
            (unsigned long long)it.zip.scanned_entries,
            (unsigned long long)it.zip.stored,
            (unsigned long long)it.zip.deflate,
            (unsigned long long)it.zip.other_methods,
            (unsigned long long)it.zip.encrypted,
            (unsigned long long)it.zip.data_desc,
            it.zip.zip64 ? "true" : "false",
            it.zip.truncated_cd ? "true" : "false");
  }
  if (it.ue_pak.parsed) {
    fprintf(fp, ",\"ue_pak\":{\"version\":%u,\"encrypted\":%s}",
            (unsigned)it.ue_pak.version,
            it.ue_pak.encrypted ? "true" : "false");
  }
  fputc('}', fp);
}

static void emit_nested_jsonl(const RepackState &st,
                              const std::string &suggested_chain,
                              FPM_CALLBACK cb, void *inst) {
  if (st.nested_out_path.empty())
    return;
  fpm_util::AtomicFile af;
  if (!af.open_temp(st.nested_out_path, false)) {
    std::string err = "cannot write nested JSONL report: " + st.nested_out_path;
    cb(inst, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_WARN);
    return;
  }
  FILE *fp = af.fp();
  for (size_t i = 0; i < st.nested_items.size(); i++) {
    write_nested_item_json(fp, st.nested_items[i], true);
    fputc('\n', fp);
  }
  fputs("{\"record\":\"summary\",\"count\":", fp);
  fprintf(fp, "%llu,\"bytes\":%llu,\"by_kind\":{",
          (unsigned long long)st.nested_items.size(),
          (unsigned long long)st.nested_total_bytes);
  bool first = true;
  for (std::map<std::string, BucketStat>::const_iterator it =
           st.nested_by_kind.begin();
       it != st.nested_by_kind.end(); ++it) {
    if (!first)
      fputc(',', fp);
    first = false;
    write_json_str(fp, it->first.c_str());
    fprintf(fp, ":{\"files\":%llu,\"bytes\":%llu}",
            (unsigned long long)it->second.files,
            (unsigned long long)it->second.bytes);
  }
  fputs("},\"suggested_chain\":", fp);
  write_json_str(fp, suggested_chain.c_str());
  fputs("}\n", fp);
  if (!af.commit()) {
    std::string err = "cannot commit nested JSONL report: " + st.nested_out_path;
    cb(inst, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_WARN);
    return;
  }
  std::string msg = "wrote nested JSONL report: " + st.nested_out_path;
  cb(inst, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_INFO);
}

static void emit_groups_file(const RepackState &st, FPM_CALLBACK cb,
                             void *inst) {
  if (st.groups_path.empty())
    return;
  fpm_util::AtomicFile af;
  if (!af.open_temp(st.groups_path, false)) {
    std::string msg = "cannot write arc.groups file: " + st.groups_path;
    cb(inst, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_WARN);
    return;
  }
  FILE *fp = af.fp();
  fputs("; Generated by fpm-repack (one token per line; review before use)\n",
        fp);
  if (st.fam[FAM_DDS].files > 0)
    fputs("\n$dds\n*.dds\n", fp);
  if (st.fam[FAM_KTX2].files > 0)
    fputs("\n$ktx2\n*.ktx2\n", fp);
  if (st.fam[FAM_WWISE].files > 0)
    fputs("\n$wwise\n*.wem\n*.bnk\n*.pck\n*.fsb\n", fp);
  if (st.fam[FAM_WAV].files > 0)
    fputs("\n$wav_lossless\n*.wav\n*.aif\n*.aiff\n*.rf64\n*.bw64\n", fp);
  if (st.fam[FAM_FLAC].files > 0)
    fputs("\n$flac\n*.flac\n", fp);
  if (st.fam[FAM_AUDIO_RECOMP].files > 0)
    fputs("\n$audio_recomp\n*.ogg\n*.opus\n*.mp3\n*.mod\n*.it\n*.s3m\n*.xm\n*.mp1\n*.mp2\n",
          fp);
  if (st.fam[FAM_AI_WEIGHTS].files > 0)
    fputs("\n$ai_weights\n*.safetensors\n*.gguf\n", fp);
  if (st.fam[FAM_MESH].files > 0)
    fputs("\n$mesh\n*.glb\n*.gltf\n", fp);
  if (st.fam[FAM_IMAGE].files > 0)
    fputs("\n$images\n*.jpg\n*.jpeg\n*.j2k\n*.jp2\n*.jls\n*.png\n*.apng\n*.mng\n*.jng\n*.gif\n*.webp\n*.fli\n*.flc\n*.ani\n*.flif\n*.bmp\n*.tga\n*.tif\n*.tiff\n*.fits\n*.pnm\n*.ppm\n*.pgm\n*.pbm\n",
          fp);
  if (st.fam[FAM_DISC].files > 0)
    fputs("\n$disc\n*.cso\n*.zso\n", fp);
  if (st.fam[FAM_SCIENTIFIC].files > 0)
    fputs("\n$scientific\n*.npy\n*.mca\n*.mcr\n*.pcap\n*.pcapng\n*.rnx\n*.crx\n",
          fp);
  if (st.fam[FAM_NESTED].files > 0)
    fputs("\n$nested\n*.zip\n*.7z\n*.gz\n*.bz2\n*.xz\n*.zst\n*.z\n*.cpk\n*.pdf\n*.swf\n",
          fp);
  if (st.fam[FAM_VIDEO].files > 0)
    fputs("\n$video\n*.bik\n*.bk2\n*.mp4\n*.mkv\n*.avi\n*.mov\n*.webm\n*.usm\n",
          fp);
  if (st.fam[FAM_AUDIO_LOSSY].files > 0)
    fputs("\n$audio_lossy\n*.aac\n*.m4a\n*.wma\n", fp);
  if (st.fam[FAM_EXE].files > 0)
    fputs("\n$exe\n*.exe\n*.dll\n*.so\n*.asi\n", fp);
  if (st.fam[FAM_TEXT].files > 0)
    fputs("\n$text\n*.ini\n*.cfg\n*.xml\n*.json\n*.txt\n*.lua\n*.csv\n*.locres\n",
          fp);
  if (!af.commit()) {
    std::string msg = "cannot commit arc.groups file: " + st.groups_path;
    cb(inst, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_WARN);
    return;
  }
  std::string msg = "wrote arc.groups skeleton: " + st.groups_path;
  cb(inst, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_INFO);
}

static void record_cls(const fpm_cls::ClsInventory &inv, const char *name,
                       std::vector<std::string> &present,
                       std::vector<std::string> &missing,
                       std::vector<std::string> &auto_present) {
  if (!name)
    return;
  if (inv.has(name)) {
    fpm_cls::add_unique_name(present, name);
    if (fpm_cls::is_auto_cls(name))
      fpm_cls::add_unique_name(auto_present, name);
  } else {
    fpm_cls::add_unique_name(missing, name);
  }
}

static std::string family_hint_dynamic(GameFamily f, const RepackState &st,
                                       std::vector<std::string> &present,
                                       std::vector<std::string> &missing,
                                       std::vector<std::string> &auto_present) {
  const fpm_cls::ClsInventory &inv = st.cls_inv;
  switch (f) {
  case FAM_EXE:
    if (inv.has("dispack")) {
      record_cls(inv, "dispack", present, missing, auto_present);
      return "dispack+srep+lzma:max (~11% smaller than exe on x86/x64)";
    }
    fpm_cls::add_unique_name(missing, "dispack");
    return "exe+srep+lzma:max (install cls-dispack for ~11% gain on x86/x64)";
  case FAM_DDS:
    record_cls(inv, "dds", present, missing, auto_present);
    return inv.has("dds") ? "dds+srep+lzma:max [auto-cls]"
                          : "dds+srep+lzma:max [cls-dds missing]";
  case FAM_KTX2:
    record_cls(inv, "ktx2", present, missing, auto_present);
    return inv.has("ktx2") ? "ktx2+lzma:max [auto-cls]"
                           : "ktx2+lzma:max [cls-ktx2 missing]";
  case FAM_WWISE:
    record_cls(inv, "wwise", present, missing, auto_present);
    return inv.has("wwise") ? "wwise+lzma:max (PCM/Vorbis/Opus/FSB5) [auto-cls]"
                            : "wwise+lzma:max [cls-wwise missing]";
  case FAM_WAV:
    record_cls(inv, "wavpack", present, missing, auto_present);
    return inv.has("wavpack")
               ? "tta (16/24-bit int) or wavpack (float32/AIFF/RF64) [auto-cls]"
               : "tta (cls-wavpack missing for float32/AIFF)";
  case FAM_FLAC:
    record_cls(inv, "flac", present, missing, auto_present);
    return inv.has("flac") ? "flac+tta (16-bit) / flac+wavpack (24-bit)"
                           : "flac+tta [cls-flac missing; else storing]";
  case FAM_AUDIO_RECOMP: {
    std::string h;
    if (st.has_balrogg) {
      record_cls(inv, "balrogg", present, missing, auto_present);
      h += inv.has("balrogg") ? "balrogg" : "balrogg [missing]";
    }
    if (st.has_mp12) {
      const char *m = inv.has("mp12") ? "mp12"
                      : (inv.has("unpackmp2") ? "unpackmp2" : "mp12");
      record_cls(inv, m, present, missing, auto_present);
      if (!h.empty())
        h += " + ";
      h += m;
      if (!inv.has(m))
        h += " [missing]";
    }
    return h.empty() ? kFamilies[f].method_hint : h + " (fallback: storing)";
  }
  case FAM_AI_WEIGHTS:
    record_cls(inv, "zipnn", present, missing, auto_present);
    return inv.has("zipnn") ? "zipnn+zstd:3 / zipnn+lzma:16m"
                            : "zipnn+zstd:3 [cls-zipnn missing]";
  case FAM_MESH:
    record_cls(inv, "mesh", present, missing, auto_present);
    return inv.has("mesh") ? "mesh+lzma:max [auto-cls]"
                           : "mesh+lzma:max [cls-mesh missing]";
  case FAM_IMAGE: {
    std::vector<std::string> picks;
    if (st.has_jpg) {
      if (inv.has("pja")) {
        record_cls(inv, "pja", present, missing, auto_present);
        picks.push_back("pja (JPG)");
      } else {
        record_cls(inv, "brunsli", present, missing, auto_present);
        picks.push_back(inv.has("brunsli") ? "brunsli (JPG) [auto-cls]"
                                           : "brunsli (JPG) [missing]");
      }
    }
    if (st.has_j2k_jls) {
      record_cls(inv, "pja", present, missing, auto_present);
      picks.push_back(inv.has("pja") ? "pja (J2K/JLS)"
                                     : "pja (J2K/JLS) [missing]");
    }
    if (st.has_png) {
      if (inv.has("ppa")) {
        record_cls(inv, "ppa", present, missing, auto_present);
        picks.push_back("ppa (PNG) [auto-cls]");
      } else if (inv.has("nest")) {
        record_cls(inv, "nest", present, missing, auto_present);
        picks.push_back("nest (PNG) [auto-cls]");
      } else {
        record_cls(inv, "reflate", present, missing, auto_present);
        picks.push_back(inv.has("reflate") ? "reflate (PNG)"
                                           : "reflate (PNG) [missing]");
      }
    }
    if (st.has_gif) {
      if (inv.has("paia")) {
        record_cls(inv, "paia", present, missing, auto_present);
        picks.push_back("paia (GIF) [auto-cls]");
      } else {
        record_cls(inv, "precomp", present, missing, auto_present);
        picks.push_back(inv.has("precomp") ? "precomp (GIF)"
                                           : "precomp (GIF) [missing]");
      }
    }
    if (st.has_webp_anim) {
      if (inv.has("paia")) {
        record_cls(inv, "paia", present, missing, auto_present);
        picks.push_back("paia (WebP/anim) [auto-cls]");
      } else {
        record_cls(inv, "webp", present, missing, auto_present);
        picks.push_back(inv.has("webp") ? "webp" : "paia [missing]");
      }
    }
    if (st.has_raw16) {
      record_cls(inv, "raw16", present, missing, auto_present);
      picks.push_back(inv.has("raw16") ? "raw16 (TIFF/FITS) [auto-cls]"
                                       : "raw16 [missing]");
    }
    if (st.has_bmp_pnm) {
      if (inv.has("packpnm")) {
        record_cls(inv, "packpnm", present, missing, auto_present);
        picks.push_back("packpnm [auto-cls]");
      } else {
        record_cls(inv, "webp", present, missing, auto_present);
        picks.push_back(inv.has("webp") ? "webp" : "packpnm [missing]");
      }
    }
    return picks.empty() ? kFamilies[f].method_hint : fpm_cls::join_csv(picks);
  }
  case FAM_DISC: {
    std::vector<std::string> picks;
    if (st.has_cso) {
      record_cls(inv, "cso", present, missing, auto_present);
      picks.push_back(inv.has("cso") ? "cso [auto-cls]" : "cso [missing]");
    }
    if (st.has_ecm) {
      record_cls(inv, "ecm", present, missing, auto_present);
      picks.push_back(inv.has("ecm") ? "ecm [auto-cls]" : "ecm [missing]");
    }
    return picks.empty() ? kFamilies[f].method_hint
                         : fpm_cls::join_csv(picks) + "+srep+lzma:max";
  }
  case FAM_SCIENTIFIC: {
    std::vector<std::string> picks;
    if (st.has_npy) {
      if (inv.has("pco")) {
        record_cls(inv, "pco", present, missing, auto_present);
        picks.push_back("pco (.npy) [auto-cls]");
      } else {
        record_cls(inv, "bitshuffle", present, missing, auto_present);
        picks.push_back(inv.has("bitshuffle") ? "bitshuffle (.npy)"
                                              : "bitshuffle (.npy) [missing]");
      }
    }
    if (st.has_mca) {
      record_cls(inv, "minecraftw", present, missing, auto_present);
      picks.push_back(inv.has("minecraftw") ? "minecraftw [auto-cls]"
                                            : "minecraftw [missing]");
    }
    if (st.has_pcap) {
      record_cls(inv, "pcap", present, missing, auto_present);
      picks.push_back(inv.has("pcap") ? "pcap [auto-cls]" : "pcap [missing]");
    }
    if (st.has_hatanaka) {
      record_cls(inv, "hatanaka", present, missing, auto_present);
      picks.push_back(inv.has("hatanaka") ? "hatanaka [auto-cls]"
                                          : "hatanaka [missing]");
    }
    return picks.empty() ? kFamilies[f].method_hint : fpm_cls::join_csv(picks);
  }
  case FAM_UNREAL:
  case FAM_UNITY:
  case FAM_BETHESDA:
    record_cls(inv, "xtool", present, missing, auto_present);
    return kFamilies[f].method_hint;
  case FAM_NESTED:
    record_cls(inv, "nest", present, missing, auto_present);
    if (st.has_pdf_swf_bz2) {
      const char *p = inv.has("precomp2") ? "precomp2" : "precomp";
      record_cls(inv, p, present, missing, auto_present);
      return std::string("nest+srep+lzma / ") + p +
             (inv.has(p) ? "" : " [missing]");
    }
    return kFamilies[f].method_hint;
  case FAM_TEXT:
    if (inv.has("bsc") || inv.has("mcm") || inv.has("tovyct")) {
      std::string extra = "ppmd / lzma:max (installed:";
      if (inv.has("bsc"))
        extra += " bsc";
      if (inv.has("mcm"))
        extra += " mcm";
      if (inv.has("tovyct"))
        extra += " tovyct";
      extra += ")";
      return extra;
    }
    return kFamilies[f].method_hint;
  default:
    return kFamilies[f].method_hint;
  }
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
           "%sfiles=%llu dirs=%llu bytes=%llu heuristic_packed=%llu..%llu (%.0f%%..%.0f%%)",
           st.is_list_mode ? "[LIST] " : "",
           (unsigned long long)st.files, (unsigned long long)st.dirs,
           (unsigned long long)st.total_bytes,
           (unsigned long long)est_min, (unsigned long long)est_max,
           min_pct, max_pct);
  cb(inst, FPM_CB_LOG, head, FPM_LOG_INFO);

  char scanline[512];
  snprintf(scanline, sizeof(scanline),
           "cls_scan: %llu plugin(s) found (source=%s%s%s)",
           (unsigned long long)st.cls_inv.installed.size(),
           st.cls_inv.source.c_str(),
           st.cls_inv.dirs.empty() ? "" : ", dir=",
           st.cls_inv.dirs.empty() ? "" : st.cls_inv.dirs[0].c_str());
  cb(inst, FPM_CB_LOG, scanline, FPM_LOG_INFO);

  std::vector<std::string> rec_present, rec_missing, auto_present;
  std::string dyn_hints[FAM_COUNT];
  for (int i = 0; i < FAM_COUNT; i++) {
    if (st.fam[i].files == 0)
      continue;
    dyn_hints[i] = family_hint_dynamic((GameFamily)i, st, rec_present,
                                       rec_missing, auto_present);
    double share = st.total_bytes > 0
                       ? (100.0 * (double)st.fam[i].bytes / (double)st.total_bytes)
                       : 0.0;
    char line[384];
    snprintf(line, sizeof(line), "  %-14s %5llu files %12llu B (%5.1f%%) -> %s",
             kFamilies[i].key, (unsigned long long)st.fam[i].files,
             (unsigned long long)st.fam[i].bytes, share,
             dyn_hints[i].c_str());
    cb(inst, FPM_CB_LOG, line, FPM_LOG_INFO);
  }
  if (!rec_missing.empty()) {
    std::string mmsg = "missing recommended CLS: " + fpm_cls::join_csv(rec_missing);
    cb(inst, FPM_CB_LOG, (void *)mmsg.c_str(), FPM_LOG_INFO);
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

  std::string suggested_chain = suggest_nested_chain(st);
  if (st.nested_enabled && !st.nested_items.empty()) {
    char nmsg[256];
    snprintf(nmsg, sizeof(nmsg),
             "nested containers: %llu file(s), %llu B | suggested: %s",
             (unsigned long long)st.nested_items.size(),
             (unsigned long long)st.nested_total_bytes,
             suggested_chain.c_str());
    cb(inst, FPM_CB_LOG, nmsg, FPM_LOG_INFO);
  }
  if (!st.redist_items.empty()) {
    char dmsg[256];
    snprintf(dmsg, sizeof(dmsg),
             "redist audit: %llu installer(s) (%llu B, %llu dup), %llu runtime-dll(s) (%llu B)",
             (unsigned long long)st.redist_installers,
             (unsigned long long)st.redist_installer_bytes,
             (unsigned long long)st.redist_dups,
             (unsigned long long)st.redist_runtime_dlls,
             (unsigned long long)st.redist_runtime_dll_bytes);
    cb(inst, FPM_CB_LOG, dmsg, FPM_LOG_INFO);
  }

  emit_groups_file(st, cb, inst);
  if (st.nested_enabled)
    emit_nested_jsonl(st, suggested_chain, cb, inst);
  emit_redist_outputs(st, cb, inst);

  if (!st.out_path.empty()) {
    fpm_util::AtomicFile af;
    if (!af.open_temp(st.out_path, false)) {
      std::string err = "cannot write repack JSON report: " + st.out_path;
      cb(inst, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_WARN);
      return;
    }
    FILE *fp = af.fp();
    fprintf(fp,
            "{\n"
            "  \"files\": %llu,\n"
            "  \"dirs\": %llu,\n"
            "  \"total_bytes\": %llu,\n"
            "  \"list_mode\": %s,\n"
            "  \"heuristic_note\": \"indicative ranges only; actual ratio depends on data & CLS plugins\",\n"
            "  \"estimated_min_bytes\": %llu,\n"
            "  \"estimated_max_bytes\": %llu,\n"
            "  \"families\": {\n",
            (unsigned long long)st.files, (unsigned long long)st.dirs,
            (unsigned long long)st.total_bytes,
            st.is_list_mode ? "true" : "false",
            (unsigned long long)est_min, (unsigned long long)est_max);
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
      write_json_str(fp, dyn_hints[i].empty() ? kFamilies[i].method_hint
                                              : dyn_hints[i].c_str());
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
    fputs("},\n  \"nested\": {\n    \"count\": ", fp);
    fprintf(fp, "%llu,\n    \"bytes\": %llu,\n    \"suggested_chain\": ",
            (unsigned long long)st.nested_items.size(),
            (unsigned long long)st.nested_total_bytes);
    write_json_str(fp, suggested_chain.c_str());
    fputs(",\n    \"by_kind\": {", fp);
    first = true;
    for (std::map<std::string, BucketStat>::const_iterator it =
             st.nested_by_kind.begin();
         it != st.nested_by_kind.end(); ++it) {
      if (!first)
        fputs(", ", fp);
      first = false;
      write_json_str(fp, it->first.c_str());
      fprintf(fp, ": {\"files\": %llu, \"bytes\": %llu}",
              (unsigned long long)it->second.files,
              (unsigned long long)it->second.bytes);
    }
    fputs("},\n    \"top20\": [\n", fp);
    std::vector<NestedEntry> top = st.nested_items;
    std::sort(top.begin(), top.end(), nested_size_desc);
    size_t lim = (top.size() < 20) ? top.size() : 20;
    for (size_t i = 0; i < lim; i++) {
      if (i > 0)
        fputs(",\n", fp);
      fputs("      ", fp);
      write_nested_item_json(fp, top[i], false);
    }
    fputs("\n    ]\n  },\n  \"cls_scan\": {\"source\": ", fp);
    write_json_str(fp, st.cls_inv.source.c_str());
    fputs(", \"dirs\": ", fp);
    fpm_cls::write_json_str_array(fp, st.cls_inv.dirs);
    fprintf(fp, ", \"installed_count\": %llu, \"recommended_present\": ",
            (unsigned long long)st.cls_inv.installed.size());
    fpm_cls::write_json_str_array(fp, rec_present);
    fputs(", \"recommended_missing\": ", fp);
    fpm_cls::write_json_str_array(fp, rec_missing);
    fputs(", \"auto_cls_present\": ", fp);
    fpm_cls::write_json_str_array(fp, auto_present);
    fputs("},\n  \"redist_summary\": {", fp);
    fprintf(fp,
            "\"installers\": %llu, \"installer_bytes\": %llu, "
            "\"runtime_dlls\": %llu, \"runtime_dll_bytes\": %llu, "
            "\"duplicates\": %llu}\n}\n",
            (unsigned long long)st.redist_installers,
            (unsigned long long)st.redist_installer_bytes,
            (unsigned long long)st.redist_runtime_dlls,
            (unsigned long long)st.redist_runtime_dll_bytes,
            (unsigned long long)st.redist_dups);
    if (!af.commit()) {
      std::string err = "cannot commit repack JSON report: " + st.out_path;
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
    RepackState &g_st = states()[instance];
    g_st = RepackState();
    callback(instance, FPM_CB_SET_ID, (void *)"repack", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.3.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Game-directory repack inventory, installed-CLS matcher, nested & redist/PE inspector, arc.groups generator",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=repack[:opt1,opt2,...]\n  out=<path>          JSON/JSONL inventory path (alias: file)\n  cls_dir=<dir>       Directory scanned for installed CLS plugins\n  emit_groups=<path>  Emit arc.groups skeleton file (alias: groups)\n  nested=0|1, depth=<n>, maxcd=<n>  Inspect nested containers (nested_out=)\n  redist_out=<path>, redist_lst=<path>, noredist_lst=<path>\n  dry_run=0|1         Stop cleanly before writing archive (alias: dry)", 0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK | FPM_CAP_PRE_ADD);
    std::string param_str, perr;
    if (!fpm_util::get_param_str(callback, instance, 4096, param_str, perr) ||
        (!param_str.empty() && !parse_params(param_str.c_str(), g_st))) {
      callback(instance, FPM_CB_LOG,
               (void *)(!perr.empty()
                            ? perr.c_str()
                            : "invalid option (expected dry_run=0|1, out=<path>, "
                              "emit_groups=<path>, nested=0|1, depth=0|1, "
                              "maxcd=<size>, nested_out=<path>, redist_out=<path>, "
                              "redist_lst=<path>, noredist_lst=<path>, cls_dir=<dir>)"),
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
    fpm_cls::scan(callback, instance, g_st.cls_dir, g_st.cls_inv);
    const FpmArchiveInfo *info = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &info, 0);
    if (sz >= (int)sizeof(FpmArchiveInfo) && info) {
      g_st.expected_entries = info->entry_count;
      if (g_st.dry_run && info->entry_count == 0)
        return FPM_ACTION_STOP;
    }
    return FPM_OK;
  }

  case FPM_ENTRY: {
    RepackState &g_st = states()[instance];
    const FpmEntryInfo *e = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz < (int)sizeof(FpmEntryInfo) || !e)
      return FPM_ERROR_INVALID_PARAM;
    bool is_list = (e->stage == FPM_STAGE_LIST);
    if (e->stage != FPM_STAGE_PRE_ADD && !is_list)
      return FPM_OK;
    if (is_list)
      g_st.is_list_mode = true;

    g_st.seen_entries++;
    if (e->flags & FPM_ENTRY_IS_DIR) {
      g_st.dirs++;
    } else {
      g_st.files++;
      g_st.total_bytes += e->size;
      const char *rel_c = e->rel_path ? e->rel_path : "";
      std::string rel_l = lower_ascii(rel_c);
      unsigned char hdr[32];
      size_t hlen = 0;
      FILE *fp = NULL;
      if (!is_list && !(e->flags & FPM_ENTRY_IS_SYMLINK) && e->size > 0 &&
          e->disk_path && e->disk_path[0] != '\0') {
        fp = open_utf8(e->disk_path, "rb");
        if (fp)
          hlen = fread(hdr, 1, sizeof(hdr), fp);
      }
      GameFamily f = classify_asset(rel_l, hdr, hlen, g_st);
      g_st.fam[f].files++;
      g_st.fam[f].bytes += e->size;

      if (g_st.nested_enabled) {
        NestedEntry ne;
        if (inspect_nested(e->disk_path, rel_c, rel_l, e->size, hdr, hlen,
                           is_list, g_st.nested_depth, g_st.max_cd_bytes,
                           g_st.cls_inv, fp, ne)) {
          g_st.nested_by_kind[ne.kind].files++;
          g_st.nested_by_kind[ne.kind].bytes += ne.size;
          g_st.nested_total_bytes += ne.size;
          g_st.nested_items.push_back(ne);
        }
      }
      std::vector<std::string> tokens;
      tokenize_path(rel_l, tokens);
      RedistEntry re;
      bool is_redist_installer = false;
      if (classify_redist_entry(rel_c, rel_l, tokens, e->size, is_list, fp,
                                re)) {
        if (re.role == "installer") {
          is_redist_installer = true;
          char sz_key[32];
          snprintf(sz_key, sizeof(sz_key), "sz:%llu",
                   (unsigned long long)re.size);
          std::string dup_key =
              re.family + "|" + re.arch + "|" +
              (re.pe.file_version.empty() ? std::string(sz_key)
                                          : re.pe.file_version);
          std::map<std::string, std::string>::const_iterator dit =
              g_st.redist_seen.find(dup_key);
          if (dit != g_st.redist_seen.end()) {
            re.duplicate_of = dit->second;
            g_st.redist_dups++;
          } else {
            g_st.redist_seen[dup_key] = re.path;
          }
          g_st.redist_installers++;
          g_st.redist_installer_bytes += re.size;
          g_st.redists[re.family].files++;
          g_st.redists[re.family].bytes += re.size;
        } else {
          g_st.redist_runtime_dlls++;
          g_st.redist_runtime_dll_bytes += re.size;
        }
        g_st.redist_items.push_back(re);
      } else {
        std::string redist = detect_redist(tokens);
        if (!redist.empty()) {
          g_st.redists[redist].files++;
          g_st.redists[redist].bytes += e->size;
        }
      }
      if (is_redist_installer)
        g_st.redist_lst_entries.push_back(rel_c);
      else
        g_st.noredist_lst_entries.push_back(rel_c);
      if (fp)
        fclose(fp);
      std::string lang = detect_lang(rel_l, tokens);
      if (!lang.empty()) {
        g_st.langs[lang].files++;
        g_st.langs[lang].bytes += e->size;
      }
    }

    if (e->stage == FPM_STAGE_PRE_ADD && g_st.dry_run &&
        g_st.expected_entries > 0 &&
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
