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
 *   cls_dir=<dir>  Directory to scan for installed cls-*.so/.dll (default: host exe dir)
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

#include "../common/fpm_util.h"
#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#endif

#define XXH_INLINE_ALL
#include "../../cls/third_party/xtool/xxhash/xxhash.h"
#include "../common/b3.h"
#include "../common/cls_detect.h"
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

struct DupEntry {
  std::string rel_path;
  std::string disk_path;
  bool has_b3;
  bool b3_failed;
  char b3_hex[65];
  DupEntry() : has_b3(false), b3_failed(false) { b3_hex[0] = '\0'; }
};

struct ExactDupKey {
  uint64_t size;
  std::string b3_hex;
  bool operator<(const ExactDupKey &o) const {
    return (size != o.size) ? (size < o.size) : (b3_hex < o.b3_hex);
  }
};

struct ProbeState {
  bool dry_run;
  bool exact_dups;
  size_t sample_bytes;
  std::string out_path;
  std::string dup_out_path;
  std::string cls_dir;
  fpm_cls::ClsInventory cls_inv;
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
  uint64_t b3_hashed_files;
  std::map<DupKey, uint64_t> dup_map;
  std::map<DupKey, std::vector<DupEntry> > dup_buckets;
  std::vector<unsigned char> buf;
  bool has_exec;
  bool has_dds;
  bool has_ktx2;
  bool has_wav;
  bool has_flac;
  bool has_wwise;
  bool has_balrogg;
  bool has_mp12;
  bool has_zipnn;
  bool has_mesh;
  bool has_jpg;
  bool has_j2k_jls;
  bool has_png;
  bool has_gif;
  bool has_webp_anim;
  bool has_bmp_pnm;
  bool has_raw16;
  bool has_reflate;
  bool has_pdf_swf_bz2;
  bool has_cso;
  bool has_ecm;
  bool has_mca;
  bool has_pcap;
  bool has_hatanaka;
  bool has_npy;

  ProbeState()
      : dry_run(false), exact_dups(false), sample_bytes(64 * 1024),
        expected_entries(0), seen_entries(0), files(0), dirs(0),
        total_bytes(0), sampled_bytes(0), entropy_weighted_sum(0.0),
        high_ent_bytes(0), dup_files(0), dup_bytes(0), b3_hashed_files(0) {
    reset_flags();
    memset(cat_bytes, 0, sizeof(cat_bytes));
    memset(cat_files, 0, sizeof(cat_files));
  }

  void reset_flags() {
    has_exec = has_dds = has_ktx2 = has_wav = has_flac = has_wwise = false;
    has_balrogg = has_mp12 = has_zipnn = has_mesh = has_jpg = false;
    has_j2k_jls = has_png = has_gif = has_webp_anim = has_bmp_pnm = false;
    has_raw16 = has_reflate = has_pdf_swf_bz2 = has_cso = has_ecm = false;
    has_mca = has_pcap = has_hatanaka = has_npy = false;
  }

  bool any_cls_signal() const {
    return has_exec || has_dds || has_ktx2 || has_wav || has_flac ||
           has_wwise || has_balrogg || has_mp12 || has_zipnn || has_mesh ||
           has_jpg || has_j2k_jls || has_png || has_gif || has_webp_anim ||
           has_bmp_pnm || has_raw16 || has_reflate || has_pdf_swf_bz2 ||
           has_cso || has_ecm || has_mca || has_pcap || has_hatanaka || has_npy;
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
    b3_hashed_files = 0;
    dup_map.clear();
    dup_buckets.clear();
    reset_flags();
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
      else if (tok == "exact")
        st.exact_dups = true;
      else
        return false;
      continue;
    }
    std::string k = tok.substr(0, eq);
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    if (k == "dry_run" || k == "dry-run" || k == "dry") {
      if (!fpm_util::parse_strict_bool(v, st.dry_run))
        return false;
    } else if (k == "exact") {
      if (!fpm_util::parse_strict_bool(v, st.exact_dups))
        return false;
    } else if (k == "dup_out") {
      st.dup_out_path = v;
    } else if (k == "sample_kb") {
      uint64_t kb = 0;
      if (!fpm_util::parse_strict_u64(v, kb) || kb == 0)
        return false;
      if (kb > 1024)
        kb = 1024;
      st.sample_bytes = (size_t)kb * 1024;
    } else if (k == "out" || k == "file") {
      st.out_path = v;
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
#include "../common/fpm_util.h"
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

static bool is_cd_sync(const unsigned char *hdr, size_t hdr_len) {
  static const unsigned char kCdSync[12] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                            0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
  return hdr_len >= 16 && memcmp(hdr, kCdSync, 12) == 0;
}

static bool is_rinex_obs_ext(const std::string &ext) {
  if (ext == "rnx" || ext == "crx")
    return true;
  if (ext.size() == 3 && isdigit((unsigned char)ext[0]) &&
      isdigit((unsigned char)ext[1]) && ext[2] == 'o')
    return true;
  return false;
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
  if (ext == "png" || ext == "apng" || ext == "mng" || ext == "jng") {
    st.has_png = true;
    st.has_reflate = true;
    return CAT_REFLATE;
  }
  if (ext == "zip" || ext == "gz" || ext == "tgz" || ext == "docx" ||
      ext == "xlsx" || ext == "pptx" || ext == "jar" || ext == "apk" ||
      ext == "epub" || ext == "odt" || ext == "ods" || ext == "odp" ||
      ext == "tar") {
    st.has_reflate = true;
    return CAT_REFLATE;
  }
  if (ext == "z" && hdr_len >= 2 && hdr[0] == 0x1F && hdr[1] == 0x9D) {
    st.has_reflate = true;
    return CAT_REFLATE;
  }
  if (ext == "pdf" || ext == "swf" || ext == "bz2") {
    st.has_pdf_swf_bz2 = true;
    return CAT_REFLATE;
  }
  if (ext == "wav" || ext == "aif" || ext == "aiff" || ext == "rf64" ||
      ext == "bw64") {
    st.has_wav = true;
    return CAT_AUDIO;
  }
  if (ext == "flac" || (hdr_len >= 4 && memcmp(hdr, "fLaC", 4) == 0)) {
    st.has_flac = true;
    return CAT_AUDIO;
  }
  if (ext == "wem" || ext == "bnk" || ext == "pck" || ext == "fsb" ||
      (hdr_len >= 4 && (memcmp(hdr, "BKHD", 4) == 0 ||
                        memcmp(hdr, "AKPK", 4) == 0 ||
                        memcmp(hdr, "FSB5", 4) == 0))) {
    st.has_wwise = true;
    return CAT_AUDIO;
  }
  if (ext == "ogg" || ext == "opus" || ext == "mp3" || ext == "mod" ||
      ext == "it" || ext == "s3m" || ext == "xm") {
    st.has_balrogg = true;
    return CAT_AUDIO;
  }
  if (ext == "mp1" || ext == "mp2") {
    st.has_mp12 = true;
    return CAT_AUDIO;
  }
  if (ext == "dds" || (hdr_len >= 4 && memcmp(hdr, "DDS ", 4) == 0)) {
    st.has_dds = true;
    return CAT_IMAGE_RAW;
  }
  if (ext == "ktx2" ||
      (hdr_len >= 12 && memcmp(hdr, "\xABKTX 20\xBB\r\n\x1A\n", 12) == 0)) {
    st.has_ktx2 = true;
    return CAT_IMAGE_RAW;
  }
  if (ext == "jpg" || ext == "jpeg") {
    st.has_jpg = true;
    return CAT_IMAGE_RAW;
  }
  if (ext == "j2k" || ext == "jp2" || ext == "jls" || ext == "jph") {
    st.has_j2k_jls = true;
    return CAT_IMAGE_RAW;
  }
  if (ext == "gif" ||
      (hdr_len >= 6 && (memcmp(hdr, "GIF87a", 6) == 0 ||
                        memcmp(hdr, "GIF89a", 6) == 0))) {
    st.has_gif = true;
    return CAT_IMAGE_RAW;
  }
  if (ext == "webp" || ext == "fli" || ext == "flc" || ext == "ani" ||
      ext == "flif") {
    st.has_webp_anim = true;
    return CAT_IMAGE_RAW;
  }
  if (ext == "tif" || ext == "tiff" || ext == "fits" || ext == "fit") {
    st.has_raw16 = true;
    return CAT_IMAGE_RAW;
  }
  if (ext == "bmp" || ext == "tga" || ext == "raw" || ext == "pnm" ||
      ext == "ppm" || ext == "pgm" || ext == "pbm") {
    st.has_bmp_pnm = true;
    return CAT_IMAGE_RAW;
  }
  if (ext == "safetensors" || ext == "gguf" ||
      (hdr_len >= 4 && memcmp(hdr, "GGUF", 4) == 0)) {
    st.has_zipnn = true;
    return CAT_OTHER;
  }
  if (ext == "glb" || ext == "gltf" ||
      (hdr_len >= 4 && memcmp(hdr, "glTF", 4) == 0)) {
    st.has_mesh = true;
    return CAT_OTHER;
  }
  if (ext == "cso" || ext == "zso" ||
      (hdr_len >= 4 && (memcmp(hdr, "CISO", 4) == 0 ||
                        memcmp(hdr, "ZISO", 4) == 0))) {
    st.has_cso = true;
    return CAT_OTHER;
  }
  if (is_cd_sync(hdr, hdr_len)) {
    st.has_ecm = true;
    return CAT_OTHER;
  }
  if (ext == "mca" || ext == "mcr") {
    st.has_mca = true;
    return CAT_OTHER;
  }
  if (ext == "pcap" || ext == "pcapng" ||
      (hdr_len >= 4 && (memcmp(hdr, "\xA1\xB2\xC3\xD4", 4) == 0 ||
                        memcmp(hdr, "\xD4\xC3\xB2\xA1", 4) == 0 ||
                        memcmp(hdr, "\x0A\x0D\x0D\x0A", 4) == 0))) {
    st.has_pcap = true;
    return CAT_OTHER;
  }
  if (is_rinex_obs_ext(ext)) {
    st.has_hatanaka = true;
    return CAT_OTHER;
  }
  if (ext == "npy" || (hdr_len >= 6 && memcmp(hdr, "\x93NUMPY", 6) == 0)) {
    st.has_npy = true;
    return CAT_OTHER;
  }
  if (ext == "7z" || ext == "xz" || ext == "zst" || ext == "rar" ||
      ext == "arc" || ext == "lz4" || ext == "avif" || ext == "mp4" ||
      ext == "mkv" || ext == "avi" || ext == "mov" || ext == "webm" ||
      ext == "bik" || ext == "bk2" || ext == "usm" || ext == "aac" ||
      ext == "m4a" || ext == "wma") {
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
    st.has_exec = true;
    return CAT_EXEC;
  }

  /* Magic fallback for extensionless files */
  if (hdr_len >= 4) {
    if ((hdr[0] == 0x7F && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F') ||
        (hdr[0] == 'M' && hdr[1] == 'Z')) {
      st.has_exec = true;
      return CAT_EXEC;
    }
    if (hdr[0] == 0x89 && hdr[1] == 'P' && hdr[2] == 'N' && hdr[3] == 'G') {
      st.has_png = true;
      st.has_reflate = true;
      return CAT_REFLATE;
    }
    if ((hdr[0] == 'P' && hdr[1] == 'K' && hdr[2] == 3 && hdr[3] == 4) ||
        (hdr[0] == 0x1F && hdr[1] == 0x8B)) {
      st.has_reflate = true;
      return CAT_REFLATE;
    }
    if (hdr_len >= 5 && memcmp(hdr, "%PDF-", 5) == 0) {
      st.has_pdf_swf_bz2 = true;
      return CAT_REFLATE;
    }
    if (hdr[0] == 0xFF && hdr[1] == 0xD8 && hdr[2] == 0xFF) {
      st.has_jpg = true;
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
    FILE *fp = open_utf8(e->disk_path, "rb");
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
#include "../common/fpm_util.h"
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
    if (st.exact_dups || !st.dup_out_path.empty()) {
      DupEntry de;
      de.rel_path = e->rel_path ? e->rel_path : "";
      de.disk_path = e->disk_path ? e->disk_path : "";
      st.dup_buckets[dk].push_back(de);
    } else {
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
}

static bool compute_file_blake3_hex(const std::string &path, char out_hex[65]) {
  static const char kHex[17] = "0123456789abcdef";
  FILE *fp = open_utf8(path.c_str(), "rb");
  if (!fp)
    return false;
  fpm_b3::B3Hasher h;
  h.reset();
  std::vector<uint8_t> chunk(256u * 1024u);
  for (;;) {
    size_t nr = fread(&chunk[0], 1, chunk.size(), fp);
    if (nr > 0)
      h.update(&chunk[0], nr);
    if (nr < chunk.size()) {
      if (ferror(fp)) {
        fclose(fp);
        return false;
      }
      break;
    }
  }
  fclose(fp);
  uint8_t digest[32];
  h.finalize(digest);
  for (int i = 0; i < 32; i++) {
    out_hex[i * 2] = kHex[(digest[i] >> 4) & 0xFu];
    out_hex[i * 2 + 1] = kHex[digest[i] & 0xFu];
  }
  out_hex[64] = '\0';
  return true;
}

static void finalize_dups_and_emit(ProbeState &st, FPM_CALLBACK cb, void *inst) {
  if (!st.exact_dups && st.dup_out_path.empty())
    return;
  st.dup_files = 0;
  st.dup_bytes = 0;
  fpm_util::AtomicFile daf;
  FILE *dfp = NULL;
  if (!st.dup_out_path.empty()) {
    if (daf.open_temp(st.dup_out_path, false)) {
      dfp = daf.fp();
    } else {
      std::string err = "cannot write duplicate report: " + st.dup_out_path;
      cb(inst, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_WARN);
    }
  }
  uint64_t dup_groups = 0;
  if (st.exact_dups) {
    for (std::map<DupKey, std::vector<DupEntry> >::iterator it =
             st.dup_buckets.begin();
         it != st.dup_buckets.end(); ++it) {
      std::vector<DupEntry> &vec = it->second;
      if (vec.size() < 2)
        continue;
      std::map<ExactDupKey, std::vector<std::string> > confirmed;
      for (size_t i = 0; i < vec.size(); i++) {
        if (!vec[i].has_b3 && !vec[i].b3_failed) {
          if (compute_file_blake3_hex(vec[i].disk_path, vec[i].b3_hex)) {
            vec[i].has_b3 = true;
            st.b3_hashed_files++;
          } else {
            vec[i].b3_failed = true;
          }
        }
        if (vec[i].has_b3) {
          ExactDupKey ek;
          ek.size = it->first.size;
          ek.b3_hex = vec[i].b3_hex;
          confirmed[ek].push_back(vec[i].rel_path);
        }
      }
      for (std::map<ExactDupKey, std::vector<std::string> >::iterator cit =
               confirmed.begin();
           cit != confirmed.end(); ++cit) {
        const std::vector<std::string> &paths = cit->second;
        if (paths.size() < 2)
          continue;
        uint64_t extra = (uint64_t)(paths.size() - 1);
        uint64_t wasted = cit->first.size * extra;
        dup_groups++;
        st.dup_files += extra;
        st.dup_bytes += wasted;
        if (dfp) {
          fprintf(dfp,
                  "{\"kind\":\"dup_group\",\"mode\":\"exact_blake3\","
                  "\"size\":%llu,\"sample_xxh3\":\"%016llx\","
                  "\"blake3\":\"%s\",\"count\":%llu,\"wasted_bytes\":%llu,"
                  "\"paths\":",
                  (unsigned long long)cit->first.size,
                  (unsigned long long)it->first.hash,
                  cit->first.b3_hex.c_str(),
                  (unsigned long long)paths.size(),
                  (unsigned long long)wasted);
          fpm_cls::write_json_str_array(dfp, paths);
          fputs("}\n", dfp);
        }
      }
    }
  } else {
    for (std::map<DupKey, std::vector<DupEntry> >::iterator it =
             st.dup_buckets.begin();
         it != st.dup_buckets.end(); ++it) {
      const std::vector<DupEntry> &vec = it->second;
      if (vec.size() < 2)
        continue;
      uint64_t extra = (uint64_t)(vec.size() - 1);
      uint64_t wasted = it->first.size * extra;
      dup_groups++;
      st.dup_files += extra;
      st.dup_bytes += wasted;
      if (dfp) {
        std::vector<std::string> paths;
        paths.reserve(vec.size());
        for (size_t i = 0; i < vec.size(); i++)
          paths.push_back(vec[i].rel_path);
        fprintf(dfp,
                "{\"kind\":\"dup_group\",\"mode\":\"sampled_xxh3\","
                "\"size\":%llu,\"sample_xxh3\":\"%016llx\","
                "\"count\":%llu,\"wasted_bytes\":%llu,\"paths\":",
                (unsigned long long)it->first.size,
                (unsigned long long)it->first.hash,
                (unsigned long long)vec.size(),
                (unsigned long long)wasted);
        fpm_cls::write_json_str_array(dfp, paths);
        fputs("}\n", dfp);
      }
    }
  }
  if (dfp) {
    fprintf(dfp,
            "{\"kind\":\"summary\",\"mode\":\"%s\",\"groups\":%llu,"
            "\"duplicate_files\":%llu,\"wasted_bytes\":%llu,"
            "\"b3_hashed_files\":%llu}\n",
            st.exact_dups ? "exact_blake3" : "sampled_xxh3",
            (unsigned long long)dup_groups,
            (unsigned long long)st.dup_files,
            (unsigned long long)st.dup_bytes,
            (unsigned long long)st.b3_hashed_files);
    if (!daf.commit()) {
      std::string err = "cannot commit duplicate report: " + st.dup_out_path;
      cb(inst, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_WARN);
    }
  }
}

static void emit_report(ProbeState &st, FPM_CALLBACK cb, void *inst) {
  finalize_dups_and_emit(st, cb, inst);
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

  std::vector<std::string> auto_cls;
  std::vector<std::string> explicit_cls;
  std::vector<std::string> missing_cls;
  auto pick = [&](const char *primary, const char *fallback,
                  std::vector<std::string> &dst) {
    if (st.cls_inv.has(primary)) {
      fpm_cls::add_unique_name(dst, primary);
    } else if (fallback && st.cls_inv.has(fallback)) {
      fpm_cls::add_unique_name(dst, fallback);
    } else {
      fpm_cls::add_unique_name(dst, primary);
      fpm_cls::add_unique_name(missing_cls, primary);
    }
  };

  if (st.has_cso)
    pick("cso", NULL, auto_cls);
  if (st.has_mca)
    pick("minecraftw", NULL, auto_cls);
  if (st.has_hatanaka)
    pick("hatanaka", NULL, auto_cls);
  if (st.has_ecm)
    pick("ecm", NULL, auto_cls);
  if (st.has_pcap)
    pick("pcap", NULL, auto_cls);
  if (st.has_dds)
    pick("dds", NULL, auto_cls);
  if (st.has_ktx2)
    pick("ktx2", NULL, auto_cls);
  if (st.has_mesh)
    pick("mesh", NULL, auto_cls);
  if (st.has_wwise)
    pick("wwise", NULL, auto_cls);
  if (st.has_wav)
    pick("wavpack", NULL, auto_cls);
  if (st.has_jpg) {
    if (st.cls_inv.has("pja"))
      fpm_cls::add_unique_name(explicit_cls, "pja");
    else
      pick("brunsli", NULL, auto_cls);
  }
  if (st.has_j2k_jls)
    pick("pja", NULL, explicit_cls);
  if (st.has_png) {
    if (st.cls_inv.has("ppa"))
      fpm_cls::add_unique_name(auto_cls, "ppa");
    else if (st.cls_inv.has("nest"))
      fpm_cls::add_unique_name(auto_cls, "nest");
    else
      pick("reflate", NULL, explicit_cls);
  }
  if (st.has_reflate) {
    if (st.cls_inv.has("nest"))
      fpm_cls::add_unique_name(auto_cls, "nest");
    else
      pick("reflate", NULL, explicit_cls);
  }
  if (st.has_gif) {
    if (st.cls_inv.has("paia"))
      fpm_cls::add_unique_name(auto_cls, "paia");
    else
      pick("precomp", NULL, explicit_cls);
  }
  if (st.has_webp_anim) {
    if (st.cls_inv.has("paia"))
      fpm_cls::add_unique_name(auto_cls, "paia");
    else if (st.cls_inv.has("webp"))
      fpm_cls::add_unique_name(explicit_cls, "webp");
    else {
      fpm_cls::add_unique_name(auto_cls, "paia");
      fpm_cls::add_unique_name(missing_cls, "paia");
    }
  }
  if (st.has_raw16)
    pick("raw16", NULL, auto_cls);
  if (st.has_bmp_pnm) {
    if (st.cls_inv.has("packpnm"))
      fpm_cls::add_unique_name(auto_cls, "packpnm");
    else if (st.cls_inv.has("webp"))
      fpm_cls::add_unique_name(explicit_cls, "webp");
    else {
      fpm_cls::add_unique_name(auto_cls, "packpnm");
      fpm_cls::add_unique_name(missing_cls, "packpnm");
    }
  }
  if (st.has_npy) {
    if (st.cls_inv.has("pco"))
      fpm_cls::add_unique_name(auto_cls, "pco");
    else
      pick("bitshuffle", NULL, explicit_cls);
  }
  if (st.has_pdf_swf_bz2) {
    if (st.cls_inv.has("precomp2"))
      fpm_cls::add_unique_name(auto_cls, "precomp2");
    else
      pick("precomp", NULL, explicit_cls);
  }
  if (st.has_exec) {
    if (st.cls_inv.has("dispack"))
      fpm_cls::add_unique_name(explicit_cls, "dispack");
    else
      fpm_cls::add_unique_name(missing_cls, "dispack");
  }
  if (st.has_flac)
    pick("flac", NULL, explicit_cls);
  if (st.has_balrogg)
    pick("balrogg", NULL, explicit_cls);
  if (st.has_mp12)
    pick("mp12", "unpackmp2", explicit_cls);
  if (st.has_zipnn)
    pick("zipnn", NULL, explicit_cls);

  std::vector<std::string> gp_cls;
  static const char *const kGpNames[] = {"lzma2", "bsc",    "mcm",   "tovyct",
                                         "lz6",   "zxc",    "wlz4",  "misa77",
                                         "orz",   "balz",   "lizard","lzav"};
  for (size_t i = 0; i < sizeof(kGpNames) / sizeof(kGpNames[0]); i++) {
    if (st.cls_inv.has(kGpNames[i]))
      gp_cls.push_back(kGpNames[i]);
  }

  std::string rec;
  if (comp_pct >= 80.0 && refl_pct < 5.0 && !st.any_cls_signal()) {
    rec = "-m0 or -ms (mostly already compressed / high entropy)";
  } else if (text_pct >= 50.0) {
    rec = "-nobitexact -m5 (or -m9 for max ratio; text-heavy corpus)";
  } else if (dup_pct >= 10.0) {
    rec = "-nobitexact -msrep+lzma (significant duplicate bytes detected)";
  } else {
    rec = "-nobitexact -m5 (balanced speed/ratio, legacy-unarc compatible)";
  }
  if (!auto_cls.empty()) {
    rec += " + --auto-cls (";
    for (size_t i = 0; i < auto_cls.size(); i++) {
      if (i > 0)
        rec += ", ";
      rec += "cls-" + auto_cls[i];
      if (!st.cls_inv.has(auto_cls[i].c_str()))
        rec += " [missing]";
    }
    rec += ")";
  }
  if (!explicit_cls.empty()) {
    rec += " | explicit -m: ";
    for (size_t i = 0; i < explicit_cls.size(); i++) {
      if (i > 0)
        rec += ", ";
      rec += "cls-" + explicit_cls[i];
      if (!st.cls_inv.has(explicit_cls[i].c_str()))
        rec += " [missing]";
    }
  }
  if (st.has_exec && !st.cls_inv.has("dispack")) {
    rec += " (built-in exe available; install cls-dispack for ~11% smaller x86/x64)";
  }

  char line[512];
  snprintf(line, sizeof(line),
           "files=%llu dirs=%llu bytes=%llu sampled=%llu entropy=%.2f/8.00 "
           "compressed=%.1f%% text=%.1f%% %s=%llu (%llu bytes, %.1f%%)",
           (unsigned long long)st.files, (unsigned long long)st.dirs,
           (unsigned long long)st.total_bytes,
           (unsigned long long)st.sampled_bytes, avg_ent, comp_pct, text_pct,
           st.exact_dups ? "dups_exact" : "dups",
           (unsigned long long)st.dup_files, (unsigned long long)st.dup_bytes,
           dup_pct);
  cb(inst, FPM_CB_LOG, line, FPM_LOG_INFO);
  char scanline[512];
  snprintf(scanline, sizeof(scanline),
           "cls_scan: %llu plugin(s) found (source=%s%s%s)",
           (unsigned long long)st.cls_inv.installed.size(),
           st.cls_inv.source.c_str(),
           st.cls_inv.dirs.empty() ? "" : ", dir=",
           st.cls_inv.dirs.empty() ? "" : st.cls_inv.dirs[0].c_str());
  cb(inst, FPM_CB_LOG, scanline, FPM_LOG_INFO);
  std::string rmsg = "recommendation: " + rec;
  cb(inst, FPM_CB_LOG, (void *)rmsg.c_str(), FPM_LOG_INFO);
  if (!gp_cls.empty()) {
    std::string gmsg = "general-purpose CLS available: " + fpm_cls::join_csv(gp_cls);
    cb(inst, FPM_CB_LOG, (void *)gmsg.c_str(), FPM_LOG_INFO);
  }

  if (!st.out_path.empty()) {
    fpm_util::AtomicFile af;
    if (af.open_temp(st.out_path, false)) {
      FILE *fp = af.fp();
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
              "  \"duplicate_mode\": \"%s\",\n"
              "  \"b3_hashed_files\": %llu,\n"
              "  \"categories\": {\n",
              (unsigned long long)st.files, (unsigned long long)st.dirs,
              (unsigned long long)st.total_bytes,
              (unsigned long long)st.sampled_bytes, avg_ent,
              (unsigned long long)st.high_ent_bytes,
              (unsigned long long)st.dup_files,
              (unsigned long long)st.dup_bytes,
              st.exact_dups ? "exact_blake3" : "sampled_xxh3",
              (unsigned long long)st.b3_hashed_files);
      for (int c = 0; c < CAT_COUNT; c++) {
        fprintf(fp, "    \"%s\": {\"files\": %llu, \"bytes\": %llu}%s\n",
                kCatNames[c], (unsigned long long)st.cat_files[c],
                (unsigned long long)st.cat_bytes[c],
                (c + 1 < CAT_COUNT) ? "," : "");
      }
      fputs("  },\n  \"cls_scan\": {\"source\": ", fp);
      fpm_cls::write_json_str_basic(fp, st.cls_inv.source.c_str());
      fputs(", \"dirs\": ", fp);
      fpm_cls::write_json_str_array(fp, st.cls_inv.dirs);
      fprintf(fp, ", \"installed_count\": %llu},\n  \"auto_cls\": ",
              (unsigned long long)st.cls_inv.installed.size());
      fpm_cls::write_json_str_array(fp, auto_cls);
      fputs(",\n  \"explicit_cls\": ", fp);
      fpm_cls::write_json_str_array(fp, explicit_cls);
      fputs(",\n  \"missing_cls\": ", fp);
      fpm_cls::write_json_str_array(fp, missing_cls);
      fputs(",\n  \"general_cls_available\": ", fp);
      fpm_cls::write_json_str_array(fp, gp_cls);
      fputs(",\n  \"recommendation\": ", fp);
      fpm_cls::write_json_str_basic(fp, rec.c_str());
      fputs("\n}\n", fp);
      if (!af.commit()) {
        std::string err = "cannot commit probe JSON report: " + st.out_path;
        cb(inst, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_WARN);
      }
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
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.2.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Pre-flight corpus entropy, duplicate (optional exact BLAKE3) & installed-CLS recommender",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=probe[:opt1,opt2,...]\n  out=<path>          Optional JSON report path (alias: file)\n  cls_dir=<dir>       Directory scanned for installed CLS plugins\n  sample_kb=<n>       Sample size per file in KiB (default: 64)\n  exact=0|1           Confirm duplicate collisions with full BLAKE3\n  dup_out=<path>      Write JSONL duplicate groups report\n  dry_run=0|1         Stop cleanly before writing archive (alias: dry)", 0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK | FPM_CAP_PRE_ADD);
    std::string param_str, perr;
    if (!fpm_util::get_param_str(callback, instance, 4096, param_str, perr) ||
        (!param_str.empty() && !parse_params(param_str.c_str(), g_st))) {
      callback(instance, FPM_CB_LOG,
               (void *)(!perr.empty()
                            ? perr.c_str()
                            : "invalid option (expected dry_run=0|1, sample_kb=N, out=<path>, cls_dir=<dir>)"),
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

