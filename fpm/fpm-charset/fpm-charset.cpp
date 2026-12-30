/*
 * fpm-charset - FreeArc Plugin Module (FPM) for UTF-8 path validation,
 *               Cyrillic NFC/case collision detection, and legacy text
 *               encoding diagnostics (CP1251, CP866, KOI8-R, ISO-8859-5)
 *
 * Dedicated to the Russian-speaking FreeArc community (legacy Windows OEM/ANSI
 * listfiles, comments, arc.ini, and mixed Linux <-> Windows archives).
 *
 * Diagnostic only: never rewrites archive names or transcodes files.
 * Zero external dependencies (no ICU); shares fpm/common/utf8.h with
 * fpm-pathcheck.
 *
 * Stages:
 *   - PRE_ADD (supports dry_run=1 and fail=names|any abort BEFORE archiving)
 *   - ADD (deduped after PRE_ADD; on m/M host emits FPM before unlink)
 *   - LIST (disk_path empty -> validates rel_path UTF-8/NFC/collisions only)
 *
 * Options (via --fpm=charset:<opt1>,<opt2>... or ';' separated):
 *   out=<path>|none|-   JSONL output path (default: <archive>.charset.jsonl)
 *   stem=1|0            Override --checksum-stem for default sidecar name
 *   maxread=<size>      Max bytes read per text file (default: 64k, 1k..4m)
 *   text=<spec>         Text extensions (+/|/: separated, or ',' with ';' opts;
 *                       default: txt+ini+csv+xml+html+htm+srt+nfo+bat+cmd+lst+diz+groups)
 *   all=0|1             Emit clean UTF-8/ASCII entries too (default: 0)
 *   nfc=1|0             Flag non-NFC Cyrillic paths & NFC/case collisions (def 1)
 *   lists=1|0           Write .charset.{badnames,cp1251,legacy} (default: 1)
 *   fail=off|names|any  Abort on invalid names or any legacy encoding (def off)
 *   scan=<dir>          Additionally audit a directory of listfiles/scripts
 *   dry_run=0|1         Stop cleanly in PRE_ADD before archiving (default: 0)
 *   soft=1|0            Warn instead of failing on unreadable files/I/O (def 1)
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <io.h>
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "../common/utf8.h"
#include "../fpm.h"

namespace {

static const uint64_t kDefaultMaxRead = 64ULL * 1024ULL;
static const uint64_t kMinMaxRead = 1024ULL;
static const uint64_t kHardMaxRead = 4ULL * 1024ULL * 1024ULL;
static const size_t kMaxScanFiles = 4096U;
static const int kMaxScanDepth = 8;

enum FailMode { FAIL_OFF = 0, FAIL_NAMES = 1, FAIL_ANY = 2 };

struct CharsetRecord {
  std::string origin;   /* "archive" or "scan" */
  std::string path;     /* valid UTF-8 (sanitized if !name_utf8) */
  std::string raw_hex;  /* set only when !name_utf8 */
  std::string raw_path; /* original bytes for @listfile outputs */
  bool name_utf8;
  bool name_ctrl;
  bool name_nfc;
  bool name_collision;
  bool has_content;
  std::string content; /* ascii, utf8, utf16le, utf16be, utf32le, utf32be, cp1251, cp866, koi8r, iso8859-5, binary, unknown */
  bool bom;
  double confidence;
  std::string issue;
  bool is_dir;

  CharsetRecord()
      : name_utf8(true), name_ctrl(false), name_nfc(true),
        name_collision(false), has_content(false), bom(false),
        confidence(0.0), is_dir(false) {}
};

struct CharsetState {
  std::string out_path;
  int stem_override;
  uint64_t max_read;
  std::set<std::string> text_exts;
  bool emit_all;
  bool check_nfc;
  bool emit_lists;
  FailMode fail_mode;
  std::string scan_dir;
  bool dry_run;
  bool soft;

  /* Per-run state */
  std::string archive_path;
  bool archive_stem_flag;
  uint64_t expected_entries;
  uint64_t seen_entries;
  bool seen_pre_add;
  bool scan_done;
  bool aborted;
  uint64_t entries_total;
  uint64_t bad_names;
  uint64_t ctrl_names;
  uint64_t nfd_names;
  uint64_t collisions;
  uint64_t cnt_utf8;
  uint64_t cnt_ascii;
  uint64_t cnt_utf16;
  uint64_t cnt_cp1251;
  uint64_t cnt_cp866;
  uint64_t cnt_koi8r;
  uint64_t cnt_iso5;
  uint64_t cnt_binary;
  uint64_t cnt_unknown;
  std::map<std::string, std::string> seen_folded; /* folded -> first raw path */
  std::vector<CharsetRecord> records;

  CharsetState()
      : stem_override(-1), max_read(kDefaultMaxRead), emit_all(false),
        check_nfc(true), emit_lists(true), fail_mode(FAIL_OFF), dry_run(false),
        soft(true), archive_stem_flag(false), expected_entries(0),
        seen_entries(0), seen_pre_add(false), scan_done(false), aborted(false),
        entries_total(0), bad_names(0), ctrl_names(0), nfd_names(0),
        collisions(0), cnt_utf8(0), cnt_ascii(0), cnt_utf16(0), cnt_cp1251(0),
        cnt_cp866(0), cnt_koi8r(0), cnt_iso5(0), cnt_binary(0),
        cnt_unknown(0) {
    init_default_exts();
  }

  void init_default_exts() {
    text_exts.clear();
    static const char *kDef[] = {"txt", "ini", "csv", "xml", "html", "htm",
                                 "srt", "nfo", "bat", "cmd", "lst",  "diz",
                                 "groups"};
    for (size_t i = 0; i < sizeof(kDef) / sizeof(kDef[0]); i++)
      text_exts.insert(kDef[i]);
  }

  void reset_run() {
    archive_path.clear();
    archive_stem_flag = false;
    expected_entries = 0;
    seen_entries = 0;
    seen_pre_add = false;
    scan_done = false;
    aborted = false;
    entries_total = 0;
    bad_names = 0;
    ctrl_names = 0;
    nfd_names = 0;
    collisions = 0;
    cnt_utf8 = 0;
    cnt_ascii = 0;
    cnt_utf16 = 0;
    cnt_cp1251 = 0;
    cnt_cp866 = 0;
    cnt_koi8r = 0;
    cnt_iso5 = 0;
    cnt_binary = 0;
    cnt_unknown = 0;
    seen_folded.clear();
    records.clear();
  }
};

/* Heap-allocated per-instance state (no static destructors; safe with dlopen). */
static std::map<void *, CharsetState> *g_states = NULL;

static std::map<void *, CharsetState> &states() {
  if (!g_states)
    g_states = new std::map<void *, CharsetState>();
  return *g_states;
}

static void erase_state(void *inst) {
  if (g_states)
    g_states->erase(inst);
}

static FILE *open_utf8(const char *path, const char *mode) {
#ifdef _WIN32
  if (!path || !mode)
    return NULL;
  int wp = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
  int wm = MultiByteToWideChar(CP_UTF8, 0, mode, -1, NULL, 0);
  if (wp > 0 && wm > 0) {
    std::vector<wchar_t> wpath(wp), wmode(wm);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, &wpath[0], wp);
    MultiByteToWideChar(CP_UTF8, 0, mode, -1, &wmode[0], wm);
    return _wfopen(&wpath[0], &wmode[0]);
  }
#endif
  return fopen(path, mode);
}

static int seek64(FILE *fp, int64_t off, int whence) {
#ifdef _WIN32
  return _fseeki64(fp, off, whence);
#else
  return fseeko(fp, (off_t)off, whence);
#endif
}

static int64_t tell64(FILE *fp) {
#ifdef _WIN32
  return (int64_t)_ftelli64(fp);
#else
  return (int64_t)ftello(fp);
#endif
}

static void remove_utf8(const char *path) {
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

static std::string lower_ascii(const char *s) {
  std::string out;
  if (!s)
    return out;
  for (const unsigned char *p = (const unsigned char *)s; *p; p++)
    out.push_back((char)tolower(*p));
  return out;
}

static void trim_inplace(std::string &s) {
  while (!s.empty() && isspace((unsigned char)s[0]))
    s.erase(0, 1);
  while (!s.empty() && isspace((unsigned char)s[s.size() - 1]))
    s.erase(s.size() - 1, 1);
}

static bool has_suffix(const std::string &s, const char *suf) {
  size_t slen = strlen(suf);
  return s.size() >= slen && memcmp(s.data() + (s.size() - slen), suf, slen) == 0;
}

static std::string base_name_lower(const std::string &p) {
  size_t sl = p.find_last_of("/\\");
  std::string b = (sl == std::string::npos) ? p : p.substr(sl + 1);
  return lower_ascii(b.c_str());
}

static bool is_text_target(const CharsetState &st, const char *rel_c) {
  std::string base = base_name_lower(rel_c ? rel_c : "");
  if (base == "arc.ini" || base == "arc.groups" ||
      (base.size() >= 8 && memcmp(base.data(), "filelist", 8) == 0))
    return true;
  size_t dot = base.find_last_of('.');
  if (dot == std::string::npos || dot + 1 >= base.size())
    return false;
  return st.text_exts.find(base.substr(dot + 1)) != st.text_exts.end();
}

/* KOI8-R mapping for 0xC0..0xFF -> index 0..31 (А..Я) or 32..63 (а..я).
 * Standard KOI8-R: 0xC0..0xDF are lowercase; 0xE0..0xFF are uppercase. */
static const int8_t kKoi8LowIdx[32] = {
    30, 0,  1,  22, 4,  5,  20, 3,  21, 8,  9,  10, 11, 12, 13, 14, /* C0..CF: юабцдефгхийклмно */
    15, 31, 16, 17, 18, 19, 6,  2,  28, 27, 7,  24, 29, 25, 23, 26  /* D0..DF: пярстужвьызшэщчъ */
};

/* Approximate Russian letter frequency weights (index 0=А..31=Я, normalized). */
static const double kRuFreq[32] = {
    8.0, 1.6, 4.5, 1.7, 3.0, 8.5, 0.9, 1.6, 7.4, 1.2, 3.5, 4.4, 3.2, 6.7, 10.9, 2.8,
    4.7, 5.5, 6.3, 2.6, 0.3, 1.0, 0.5, 1.4, 0.7, 0.4, 0.04, 1.9, 1.7, 0.3, 0.6, 2.0
};

/* Returns letter index 0..31 for Cyrillic А..Я / а..я, plus is_upper & is_yo.
 * Returns -1 if not a Cyrillic letter in this codepage. */
static int map_cyr_byte(int cp_kind, uint8_t b, bool &is_upper, bool &is_box) {
  is_upper = false;
  is_box = false;
  if (cp_kind == 0) { /* CP1251 */
    if (b == 0xA8) { is_upper = true; return 5; }
    if (b == 0xB8) { is_upper = false; return 5; }
    if (b >= 0xC0 && b <= 0xDF) { is_upper = true; return b - 0xC0; }
    if (b >= 0xE0) { is_upper = false; return b - 0xE0; }
    return -1;
  }
  if (cp_kind == 1) { /* CP866 */
    if (b == 0xF0) { is_upper = true; return 5; }
    if (b == 0xF1) { is_upper = false; return 5; }
    if (b >= 0x80 && b <= 0x9F) { is_upper = true; return b - 0x80; }
    if (b >= 0xA0 && b <= 0xAF) { is_upper = false; return b - 0xA0; }
    if (b >= 0xE0 && b <= 0xEF) { is_upper = false; return 16 + (b - 0xE0); }
    if (b >= 0xB0 && b <= 0xDF) { is_box = true; return -1; }
    return -1;
  }
  if (cp_kind == 2) { /* KOI8-R */
    if (b == 0xB3) { is_upper = true; return 5; }
    if (b == 0xA3) { is_upper = false; return 5; }
    if (b >= 0xC0 && b <= 0xDF) { is_upper = false; return kKoi8LowIdx[b - 0xC0]; }
    if (b >= 0xE0) { is_upper = true; return kKoi8LowIdx[b - 0xE0]; }
    return -1;
  }
  /* ISO-8859-5 */
  if (b == 0xA1) { is_upper = true; return 5; }
  if (b == 0xF1) { is_upper = false; return 5; }
  if (b >= 0xB0 && b <= 0xCF) { is_upper = true; return b - 0xB0; }
  if (b >= 0xD0 && b <= 0xEF) { is_upper = false; return b - 0xD0; }
  return -1;
}

static bool is_common_ru_bigram(int a, int b) {
  /* 0=а,1=б,2=в,3=г,4=д,5=е,6=ж,7=з,8=и,9=й,10=к,11=л,12=м,13=н,14=о,15=п,
   * 16=р,17=с,18=т,19=у,20=ф,21=х,22=ц,23=ч,24=ш,25=щ,26=ъ,27=ы,28=ь,29=э,30=ю,31=я */
  int code = a * 32 + b;
  switch (code) {
  case 17*32+18: case 13*32+14: case 5*32+13:  case 18*32+14: case 13*32+0:
  case 14*32+2:  case 13*32+8:  case 16*32+0:  case 10*32+14: case 14*32+17:
  case 15*32+16: case 15*32+14: case 14*32+16: case 3*32+14:  case 16*32+14:
  case 13*32+5:  case 0*32+11:  case 5*32+16:  case 14*32+11: case 16*32+5:
  case 5*32+11:  case 11*32+8:  case 14*32+18: case 2*32+14:  case 5*32+18:
  case 18*32+5:  case 18*32+0:  case 0*32+16:  case 10*32+0:  case 14*32+4:
  case 8*32+18:  case 14*32+13: case 0*32+13:  case 0*32+18:  case 14*32+12:
  case 2*32+0:   case 11*32+0:  case 5*32+17:  case 8*32+17:  case 11*32+5:
  case 17*32+10: case 18*32+16: case 18*32+28: case 13*32+27:
  case 11*32+31: case 16*32+8:  case 4*32+5:   case 4*32+14:  case 12*32+5:
  case 2*32+5:   case 17*32+5:  case 2*32+8:   case 8*32+13:
  case 19*32+18: case 10*32+16: case 16*32+19: case 3*32+16:  case 11*32+14:
    return true;
  default:
    return false;
  }
}

static void detect_encoding(const uint8_t *buf, size_t len, bool truncated,
                            std::string &enc, bool &bom, double &conf) {
  enc = "ascii";
  bom = false;
  conf = 1.0;
  if (len == 0)
    return;

  /* 1. BOM checks */
  if (len >= 4 && buf[0] == 0xFF && buf[1] == 0xFE && buf[2] == 0x00 && buf[3] == 0x00) {
    enc = "utf32le"; bom = true; conf = 1.0; return;
  }
  if (len >= 4 && buf[0] == 0x00 && buf[1] == 0x00 && buf[2] == 0xFE && buf[3] == 0xFF) {
    enc = "utf32be"; bom = true; conf = 1.0; return;
  }
  if (len >= 3 && buf[0] == 0xEF && buf[1] == 0xBB && buf[2] == 0xBF) {
    enc = "utf8"; bom = true; conf = 1.0; return;
  }
  if (len >= 2 && buf[0] == 0xFF && buf[1] == 0xFE) {
    enc = "utf16le"; bom = true; conf = 1.0; return;
  }
  if (len >= 2 && buf[0] == 0xFE && buf[1] == 0xFF) {
    enc = "utf16be"; bom = true; conf = 1.0; return;
  }

  /* 2. BOM-less UTF-16 & binary checks */
  size_t nuls = 0, nul_even = 0, nul_odd = 0, ctrls = 0, high = 0;
  for (size_t i = 0; i < len; i++) {
    uint8_t b = buf[i];
    if (b == 0) {
      nuls++;
      if ((i & 1) == 0) nul_even++; else nul_odd++;
    } else if (b < 0x09 || b == 0x0B || b == 0x0C || (b >= 0x0E && b < 0x20)) {
      ctrls++;
    } else if (b >= 0x80) {
      high++;
    }
  }
  if (len >= 8 && nuls * 4 >= len) {
    if (nul_odd > nul_even * 4 && nul_odd * 4 >= len) {
      enc = "utf16le"; conf = 0.85; return;
    }
    if (nul_even > nul_odd * 4 && nul_even * 4 >= len) {
      enc = "utf16be"; conf = 0.85; return;
    }
  }
  if (nuls > 0 || ctrls >= 4 || (len > 0 && ctrls * 50 > len)) {
    enc = "binary"; conf = 0.90; return;
  }

  /* 3. Pure ASCII or strict UTF-8 */
  if (high == 0) {
    enc = "ascii"; conf = 1.0; return;
  }
  if (fpm_utf8::is_valid_utf8_prefix(buf, len, truncated)) {
    enc = "utf8"; conf = 0.99; return;
  }

  /* 4. Score legacy 8-bit Cyrillic encodings */
  if (high < 4) {
    enc = "unknown"; conf = 0.0; return;
  }

  static const char *kNames[4] = {"cp1251", "cp866", "koi8r", "iso8859-5"};
  double scores[4] = {0.0, 0.0, 0.0, 0.0};
  size_t cyr_counts[4] = {0, 0, 0, 0};

  for (int cp = 0; cp < 4; cp++) {
    double sc = 0.0;
    size_t cyr = 0;
    size_t bad_bytes = 0;
    size_t box_bytes = 0;
    int prev_idx = -1;
    bool prev_upper = false;
    bool in_word = false;

    for (size_t i = 0; i < len; i++) {
      uint8_t b = buf[i];
      if (b < 0x80) {
        in_word = false;
        prev_idx = -1;
        continue;
      }
      bool is_upper = false;
      bool is_box = false;
      int idx = map_cyr_byte(cp, b, is_upper, is_box);
      if (idx >= 0) {
        cyr++;
        sc += kRuFreq[idx];
        if (in_word && prev_idx >= 0) {
          if (!prev_upper && is_upper)
            sc -= 18.0; /* rare lower->UPPER transition inside a word */
          else if (prev_upper && !is_upper)
            sc += 1.5;
          if (is_common_ru_bigram(prev_idx, idx))
            sc += 5.5;
        }
        prev_idx = idx;
        prev_upper = is_upper;
        in_word = true;
      } else if (is_box) {
        box_bytes++;
        sc += 0.3;
        in_word = false;
        prev_idx = -1;
      } else {
        /* Mild penalty for non-Cyrillic high bytes (worse for undefined slots) */
        if ((cp == 0 && b == 0x98) || (cp == 3 && b >= 0x80 && b <= 0x9F))
          bad_bytes += 2;
        else if (cp == 2 && b >= 0x80 && b <= 0x9F)
          bad_bytes++;
        else if (cp == 3 && b >= 0xF2)
          bad_bytes++;
        else
          bad_bytes++;
        in_word = false;
        prev_idx = -1;
      }
    }

    cyr_counts[cp] = cyr;
    /* Guard CP866 against Western CP437 box-drawing .nfo files */
    if (cp == 1 && box_bytes > 0 && (cyr < 2 || cyr * 10 < high)) {
      scores[cp] = -100.0;
    } else if (cyr == 0) {
      scores[cp] = -100.0;
    } else {
      sc -= (double)bad_bytes * 6.0;
      scores[cp] = sc / (double)high;
    }
  }

  int best = 0;
  int second = 1;
  if (scores[1] > scores[0]) { best = 1; second = 0; }
  for (int i = 2; i < 4; i++) {
    if (scores[i] > scores[best]) {
      second = best;
      best = i;
    } else if (scores[i] > scores[second]) {
      second = i;
    }
  }

  double best_s = scores[best];
  double sec_s = (scores[second] < 0.0) ? 0.0 : scores[second];
  if (best_s < 1.2 || cyr_counts[best] < 2) {
    enc = "unknown"; conf = 0.0; return;
  }
  double margin = (best_s - sec_s) / (best_s > 0.01 ? best_s : 0.01);
  if (margin < 0.12) {
    enc = "unknown"; conf = 0.35; return;
  }
  enc = kNames[best];
  double c = 0.50 + 0.48 * (margin > 1.0 ? 1.0 : margin);
  if (c > 0.98) c = 0.98;
  conf = c;
}

static bool has_ctrl_chars(const uint8_t *s, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (s[i] < 0x20 || s[i] == 0x7F)
      return true;
  }
  return false;
}

static void tally_content(CharsetState &st, const std::string &enc) {
  if (enc == "utf8") st.cnt_utf8++;
  else if (enc == "ascii") st.cnt_ascii++;
  else if (enc == "utf16le" || enc == "utf16be" || enc == "utf32le" || enc == "utf32be") st.cnt_utf16++;
  else if (enc == "cp1251") st.cnt_cp1251++;
  else if (enc == "cp866") st.cnt_cp866++;
  else if (enc == "koi8r") st.cnt_koi8r++;
  else if (enc == "iso8859-5") st.cnt_iso5++;
  else if (enc == "binary") st.cnt_binary++;
  else st.cnt_unknown++;
}

static bool is_legacy_content(const std::string &enc) {
  return enc == "cp1251" || enc == "cp866" || enc == "koi8r" ||
         enc == "iso8859-5";
}

static void inspect_text_content(CharsetState &st, const char *disk_path,
                                 CharsetRecord &rec, FPM_CALLBACK cb,
                                 void *inst) {
  FILE *fp = open_utf8(disk_path, "rb");
  if (!fp) {
    if (!st.soft) {
      std::string w = "cannot read file: " + rec.path;
      cb(inst, FPM_CB_LOG, (void *)w.c_str(), FPM_LOG_WARN);
    }
    return;
  }
  bool truncated = false;
  if (seek64(fp, 0, SEEK_END) == 0) {
    int64_t fsz = tell64(fp);
    if (fsz >= 0 && (uint64_t)fsz > st.max_read)
      truncated = true;
    seek64(fp, 0, SEEK_SET);
  }
  std::vector<uint8_t> buf((size_t)st.max_read);
  size_t n = fread(&buf[0], 1, buf.size(), fp);
  fclose(fp);
  rec.has_content = true;
  detect_encoding(&buf[0], n, truncated, rec.content, rec.bom, rec.confidence);
  tally_content(st, rec.content);
}

static bool check_record(CharsetState &st, const char *origin,
                         const char *rel_c, const char *disk_path,
                         bool is_dir, FPM_CALLBACK cb, void *inst,
                         bool &out_bad_name, bool &out_legacy) {
  out_bad_name = false;
  out_legacy = false;
  CharsetRecord rec;
  rec.origin = origin;
  rec.is_dir = is_dir;
  const uint8_t *raw = (const uint8_t *)(rel_c ? rel_c : "");
  size_t rlen = strlen((const char *)raw);
  rec.raw_path.assign((const char *)raw, rlen);

  rec.name_utf8 = fpm_utf8::is_valid_utf8(raw, rlen);
  rec.name_ctrl = has_ctrl_chars(raw, rlen);
  if (rec.name_utf8) {
    rec.path = rec.raw_path;
    if (st.check_nfc)
      rec.name_nfc = fpm_utf8::is_cyrillic_nfc(raw, rlen);
  } else {
    rec.path = fpm_utf8::sanitize_to_utf8(raw, rlen);
    rec.raw_hex = fpm_utf8::bytes_to_hex(raw, rlen);
    rec.name_nfc = false;
    rec.issue = "invalid_utf8_name";
    st.bad_names++;
    out_bad_name = true;
  }
  if (rec.name_ctrl) {
    st.ctrl_names++;
    if (rec.issue.empty())
      rec.issue = "control_char_name";
    out_bad_name = true;
  }
  if (rec.name_utf8 && st.check_nfc && !rec.name_nfc) {
    st.nfd_names++;
    if (rec.issue.empty())
      rec.issue = "non_nfc_name";
  }

  if (strcmp(origin, "archive") == 0 && st.check_nfc && rlen > 0) {
    std::string folded = fpm_utf8::normalize_nfc_and_fold(raw, rlen);
    std::map<std::string, std::string>::const_iterator it =
        st.seen_folded.find(folded);
    if (it != st.seen_folded.end() && it->second != rec.raw_path) {
      rec.name_collision = true;
      st.collisions++;
      if (rec.issue.empty())
        rec.issue = "nfc_or_case_collision";
    } else {
      st.seen_folded[folded] = rec.raw_path;
    }
  }

  if (!is_dir && disk_path && disk_path[0] != '\0' && is_text_target(st, rel_c)) {
    inspect_text_content(st, disk_path, rec, cb, inst);
    if (is_legacy_content(rec.content)) {
      out_legacy = true;
      if (rec.issue.empty())
        rec.issue = "legacy_" + rec.content;
    } else if (rec.content == "utf16le" || rec.content == "utf16be" ||
               rec.content == "utf32le" || rec.content == "utf32be") {
      if (rec.issue.empty())
        rec.issue = "non_utf8_" + rec.content;
    }
  }

  bool interesting = !rec.name_utf8 || rec.name_ctrl || !rec.name_nfc ||
                     rec.name_collision ||
                     (rec.has_content && rec.content != "ascii" &&
                      rec.content != "utf8");
  if (st.emit_all || interesting)
    st.records.push_back(rec);
  return interesting;
}

static void scan_dir_rec(CharsetState &st, const std::string &root,
                         const std::string &rel_prefix, int depth,
                         size_t &visited, FPM_CALLBACK cb, void *inst,
                         bool &any_legacy) {
  if (depth > kMaxScanDepth || visited >= kMaxScanFiles)
    return;
  std::string cur_dir = rel_prefix.empty() ? root : (root + "/" + rel_prefix);
#ifdef _WIN32
  std::string pat = cur_dir + "\\*";
  int wlen = MultiByteToWideChar(CP_UTF8, 0, pat.c_str(), -1, NULL, 0);
  if (wlen <= 0)
    return;
  std::vector<wchar_t> wpat(wlen);
  MultiByteToWideChar(CP_UTF8, 0, pat.c_str(), -1, &wpat[0], wlen);
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(&wpat[0], &fd);
  if (h == INVALID_HANDLE_VALUE)
    return;
  do {
    if (fd.cFileName[0] == L'.' &&
        (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0')))
      continue;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
      continue;
    int n = WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, NULL, 0, NULL, NULL);
    if (n <= 0)
      continue;
    std::vector<char> nb(n);
    WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, &nb[0], n, NULL, NULL);
    std::string rel = rel_prefix.empty() ? std::string(&nb[0])
                                         : (rel_prefix + "/" + &nb[0]);
    std::string full = cur_dir + "\\" + &nb[0];
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      scan_dir_rec(st, root, rel, depth + 1, visited, cb, inst, any_legacy);
    } else if (is_text_target(st, rel.c_str()) && visited < kMaxScanFiles) {
      visited++;
      bool bn = false, lg = false;
      check_record(st, "scan", rel.c_str(), full.c_str(), false, cb, inst, bn, lg);
      if (lg) any_legacy = true;
    }
  } while (FindNextFileW(h, &fd) && visited < kMaxScanFiles);
  FindClose(h);
#else
  DIR *d = opendir(cur_dir.c_str());
  if (!d)
    return;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL && visited < kMaxScanFiles) {
    if (ent->d_name[0] == '.' &&
        (ent->d_name[1] == '\0' || (ent->d_name[1] == '.' && ent->d_name[2] == '\0')))
      continue;
    std::string rel = rel_prefix.empty() ? std::string(ent->d_name)
                                         : (rel_prefix + "/" + ent->d_name);
    std::string full = cur_dir + "/" + ent->d_name;
    struct stat sb;
    if (lstat(full.c_str(), &sb) != 0 || S_ISLNK(sb.st_mode))
      continue;
    if (S_ISDIR(sb.st_mode)) {
      scan_dir_rec(st, root, rel, depth + 1, visited, cb, inst, any_legacy);
    } else if (S_ISREG(sb.st_mode) && is_text_target(st, rel.c_str())) {
      visited++;
      bool bn = false, lg = false;
      check_record(st, "scan", rel.c_str(), full.c_str(), false, cb, inst, bn, lg);
      if (lg) any_legacy = true;
    }
  }
  closedir(d);
#endif
}

static bool parse_bool(const std::string &v, bool &out) {
  if (v == "1" || v == "true" || v == "yes" || v == "on") {
    out = true;
    return true;
  }
  if (v == "0" || v == "false" || v == "no" || v == "off") {
    out = false;
    return true;
  }
  return false;
}

static bool parse_size(const std::string &v, uint64_t &out) {
  if (v.empty())
    return false;
  char *endp = NULL;
  unsigned long long n = strtoull(v.c_str(), &endp, 10);
  if (!endp || endp == v.c_str())
    return false;
  uint64_t mult = 1;
  if (*endp != '\0') {
    char c = (char)tolower((unsigned char)*endp);
    if (c == 'k' && (endp[1] == '\0' || (tolower((unsigned char)endp[1]) == 'b' && endp[2] == '\0')))
      mult = 1024ULL;
    else if (c == 'm' && (endp[1] == '\0' || (tolower((unsigned char)endp[1]) == 'b' && endp[2] == '\0')))
      mult = 1024ULL * 1024ULL;
    else if (c == 'b' && endp[1] == '\0')
      mult = 1;
    else
      return false;
  }
  if (n > kHardMaxRead / mult)
    return false;
  uint64_t total = (uint64_t)n * mult;
  if (total < kMinMaxRead)
    return false;
  out = total;
  return true;
}

static void parse_ext_list(const std::string &spec, std::set<std::string> &out) {
  out.clear();
  size_t pos = 0;
  while (pos < spec.size()) {
    size_t sep = spec.find_first_of(",+|:", pos);
    std::string tok = (sep == std::string::npos) ? spec.substr(pos)
                                                 : spec.substr(pos, sep - pos);
    pos = (sep == std::string::npos) ? spec.size() : sep + 1;
    std::string e = lower_ascii(tok.c_str());
    trim_inplace(e);
    if (!e.empty() && e[0] == '.')
      e.erase(0, 1);
    if (!e.empty())
      out.insert(e);
  }
}

static bool parse_params(const char *params, CharsetState &st, std::string &err) {
  if (!params || !*params)
    return true;
  std::string s(params);
  char delim = (s.find(';') != std::string::npos) ? ';' : ',';
  size_t pos = 0;
  while (pos < s.size()) {
    size_t sep = s.find(delim, pos);
    std::string tok = (sep == std::string::npos) ? s.substr(pos)
                                                 : s.substr(pos, sep - pos);
    pos = (sep == std::string::npos) ? s.size() : sep + 1;
    trim_inplace(tok);
    if (tok.empty())
      continue;
    size_t eq = tok.find('=');
    if (eq == std::string::npos) {
      if (tok == "dry_run") { st.dry_run = true; continue; }
      if (tok == "stem") { st.stem_override = 1; continue; }
      if (tok == "all") { st.emit_all = true; continue; }
      err = "unexpected option token '" + tok +
            "' (for multiple extensions use text=txt+ini or ';' between options)";
      return false;
    }
    std::string k = lower_ascii(tok.substr(0, eq).c_str());
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    std::string vl = lower_ascii(v.c_str());
    bool b = false;
    if (k == "out") {
      st.out_path = v;
    } else if (k == "stem") {
      if (!parse_bool(vl, b)) { err = "invalid stem value (expected 0|1)"; return false; }
      st.stem_override = b ? 1 : 0;
    } else if (k == "maxread") {
      if (!parse_size(v, st.max_read)) { err = "invalid maxread value (expected 1k..4m)"; return false; }
    } else if (k == "text") {
      parse_ext_list(v, st.text_exts);
    } else if (k == "all") {
      if (!parse_bool(vl, st.emit_all)) { err = "invalid all value (expected 0|1)"; return false; }
    } else if (k == "nfc") {
      if (!parse_bool(vl, st.check_nfc)) { err = "invalid nfc value (expected 0|1)"; return false; }
    } else if (k == "lists") {
      if (!parse_bool(vl, st.emit_lists)) { err = "invalid lists value (expected 0|1)"; return false; }
    } else if (k == "fail") {
      if (vl == "off" || vl == "0" || vl == "none") st.fail_mode = FAIL_OFF;
      else if (vl == "names") st.fail_mode = FAIL_NAMES;
      else if (vl == "any") st.fail_mode = FAIL_ANY;
      else { err = "invalid fail value (expected off|names|any)"; return false; }
    } else if (k == "scan") {
      st.scan_dir = v;
    } else if (k == "dry_run") {
      if (!parse_bool(vl, st.dry_run)) { err = "invalid dry_run value (expected 0|1)"; return false; }
    } else if (k == "soft") {
      if (!parse_bool(vl, st.soft)) { err = "invalid soft value (expected 0|1)"; return false; }
    } else {
      err = "unknown option '" + k + "'";
      return false;
    }
  }
  return true;
}

static std::string strip_arc_ext(const std::string &path) {
  std::string l = lower_ascii(path.c_str());
  const char *exts[] = {".arc", ".sfx", ".run", ".exe", ".bin"};
  for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
    if (has_suffix(l, exts[i]))
      return path.substr(0, path.size() - strlen(exts[i]));
  }
  return path;
}

static std::string compute_base(const CharsetState &st) {
  bool use_stem = (st.stem_override >= 0) ? (st.stem_override != 0)
                                          : st.archive_stem_flag;
  std::string base = st.archive_path.empty() ? "archive" : st.archive_path;
  if (use_stem)
    base = strip_arc_ext(base);
  return base;
}

static std::string resolve_jsonl_path(const CharsetState &st) {
  if (st.out_path == "none" || st.out_path == "-")
    return "";
  if (!st.out_path.empty())
    return st.out_path;
  return compute_base(st) + ".charset.jsonl";
}

static void append_json_str(std::string &out, const char *s) {
  out.push_back('"');
  if (s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
      if (*p == '"') out += "\\\"";
      else if (*p == '\\') out += "\\\\";
      else if (*p == '\n') out += "\\n";
      else if (*p == '\r') out += "\\r";
      else if (*p == '\t') out += "\\t";
      else if (*p < 0x20) {
        char buf[8];
        snprintf(buf, sizeof(buf), "\\u%04x", (unsigned)*p);
        out += buf;
      } else {
        out.push_back((char)*p);
      }
    }
  }
  out.push_back('"');
}

static int emit_report(CharsetState &st, FPM_CALLBACK cb, void *inst) {
  char sum_buf[256];
  snprintf(sum_buf, sizeof(sum_buf),
           "charset: entries=%llu, bad_names=%llu, non_nfc=%llu, collisions=%llu, cp1251=%llu, cp866=%llu, koi8r=%llu, utf16=%llu",
           (unsigned long long)st.entries_total,
           (unsigned long long)st.bad_names, (unsigned long long)st.nfd_names,
           (unsigned long long)st.collisions, (unsigned long long)st.cnt_cp1251,
           (unsigned long long)st.cnt_cp866, (unsigned long long)st.cnt_koi8r,
           (unsigned long long)st.cnt_utf16);
  cb(inst, FPM_CB_LOG, sum_buf,
     (st.bad_names > 0 || st.cnt_cp1251 > 0 || st.cnt_cp866 > 0 ||
      st.cnt_koi8r > 0)
         ? FPM_LOG_WARN
         : FPM_LOG_INFO);

  std::string badnames_lst, cp1251_lst, legacy_lst;
  for (size_t i = 0; i < st.records.size(); i++) {
    const CharsetRecord &r = st.records[i];
    if (r.is_dir)
      continue;
    if (!r.name_utf8 || r.name_ctrl) {
      badnames_lst += r.raw_path;
      badnames_lst.push_back('\n');
    }
    if (r.has_content && r.content == "cp1251") {
      cp1251_lst += r.path;
      cp1251_lst.push_back('\n');
    } else if (r.has_content &&
               (r.content == "cp866" || r.content == "koi8r" ||
                r.content == "iso8859-5")) {
      legacy_lst += r.path;
      legacy_lst.push_back('\n');
    }
  }

  bool io_failed = false;
  std::string jpath = resolve_jsonl_path(st);
  if (!jpath.empty()) {
    std::string data;
    data.reserve(st.records.size() * 192 + 256);
    for (size_t i = 0; i < st.records.size(); i++) {
      const CharsetRecord &r = st.records[i];
      char nb[64];
      data += "{\"origin\":";
      append_json_str(data, r.origin.c_str());
      data += ",\"path\":";
      append_json_str(data, r.path.c_str());
      if (!r.raw_hex.empty()) {
        data += ",\"raw_path_hex\":";
        append_json_str(data, r.raw_hex.c_str());
      }
      data += r.name_utf8 ? ",\"name_utf8\":true" : ",\"name_utf8\":false";
      if (r.name_ctrl)
        data += ",\"name_ctrl\":true";
      if (st.check_nfc)
        data += r.name_nfc ? ",\"name_nfc\":true" : ",\"name_nfc\":false";
      if (r.name_collision)
        data += ",\"name_collision\":true";
      if (r.has_content) {
        data += ",\"content\":";
        append_json_str(data, r.content.c_str());
        data += r.bom ? ",\"bom\":true" : ",\"bom\":false";
        snprintf(nb, sizeof(nb), ",\"confidence\":%.2f", r.confidence);
        data += nb;
      } else {
        data += ",\"content\":null";
      }
      if (!r.issue.empty()) {
        data += ",\"issue\":";
        append_json_str(data, r.issue.c_str());
      }
      data += "}\n";
    }
    char sb[384];
    snprintf(sb, sizeof(sb),
             "{\"record\":\"summary\",\"entries\":%llu,\"bad_names\":%llu,"
             "\"ctrl_names\":%llu,\"non_nfc\":%llu,\"collisions\":%llu,"
             "\"utf8\":%llu,\"ascii\":%llu,\"utf16\":%llu,\"cp1251\":%llu,"
             "\"cp866\":%llu,\"koi8r\":%llu,\"iso8859_5\":%llu,"
             "\"binary\":%llu,\"unknown\":%llu}\n",
             (unsigned long long)st.entries_total,
             (unsigned long long)st.bad_names,
             (unsigned long long)st.ctrl_names,
             (unsigned long long)st.nfd_names,
             (unsigned long long)st.collisions,
             (unsigned long long)st.cnt_utf8, (unsigned long long)st.cnt_ascii,
             (unsigned long long)st.cnt_utf16,
             (unsigned long long)st.cnt_cp1251,
             (unsigned long long)st.cnt_cp866,
             (unsigned long long)st.cnt_koi8r, (unsigned long long)st.cnt_iso5,
             (unsigned long long)st.cnt_binary,
             (unsigned long long)st.cnt_unknown);
    data += sb;
    if (!write_all_atomic(jpath, data)) {
      std::string err = "cannot write charset JSONL: " + jpath;
      cb(inst, FPM_CB_LOG, (void *)err.c_str(),
         st.soft ? FPM_LOG_WARN : FPM_LOG_ERROR);
      io_failed = true;
    }
  }

  if (st.emit_lists && !jpath.empty()) {
    std::string base = compute_base(st);
    if (!badnames_lst.empty() &&
        !write_all_atomic(base + ".charset.badnames", badnames_lst))
      io_failed = true;
    if (!cp1251_lst.empty() &&
        !write_all_atomic(base + ".charset.cp1251", cp1251_lst))
      io_failed = true;
    if (!legacy_lst.empty() &&
        !write_all_atomic(base + ".charset.legacy", legacy_lst))
      io_failed = true;
  }

  if (st.aborted)
    return FPM_ERROR_IO;
  if (io_failed)
    return st.soft ? FPM_ERROR_SOFT : FPM_ERROR_IO;
  return FPM_OK;
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    CharsetState &st = states()[instance];
    st = CharsetState();
    callback(instance, FPM_CB_SET_ID, (void *)"charset", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"UTF-8 path, Cyrillic NFC/case collision & legacy text encoding auditor",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=charset[:opt1,opt2,...]\n  out=<path>          JSONL report path\n  scan=<dir>          Scan directory directly without archive input\n  fail=off|names|any  Abort PRE_ADD on bad names or encoding issues\n  text=0|1, nfc=0|1   Toggle text encoding / NFC collision checks\n  all=0|1, lists=0|1  Include clean entries / emit @listfiles\n  maxread=<bytes>     Max bytes sampled per text file\n  dry_run=0|1, stem=0|1, soft=0|1", 0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK | FPM_CAP_PRE_ADD);
    char params[1024];
    params[0] = '\0';
    int n = callback(instance, FPM_CB_GET_PARAMSTR, params,
                     (int64_t)sizeof(params));
    std::string err;
    if (n > 0 && !parse_params(params, st, err)) {
      callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
      erase_state(instance);
      return FPM_ERROR_INVALID_PARAM;
    }
    return FPM_OK;
  }

  case FPM_DONE:
    erase_state(instance);
    return FPM_OK;

  case FPM_ARCHIVE_BEGIN: {
    CharsetState &st = states()[instance];
    st.reset_run();
    const FpmArchiveInfo *info = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &info, 0);
    if (sz >= (int)sizeof(FpmArchiveInfo) && info) {
      st.expected_entries = info->entry_count;
      if (info->archive_path)
        st.archive_path = info->archive_path;
      st.archive_stem_flag = (info->flags & FPM_ARC_FLAG_STEM_NAME) != 0;
    }
    return FPM_OK;
  }

  case FPM_ENTRY: {
    CharsetState &st = states()[instance];
    const FpmEntryInfo *e = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz < (int)sizeof(FpmEntryInfo) || !e)
      return FPM_ERROR_INVALID_PARAM;

    if (e->stage != FPM_STAGE_PRE_ADD && e->stage != FPM_STAGE_ADD &&
        e->stage != FPM_STAGE_LIST)
      return FPM_OK;
    if (e->stage == FPM_STAGE_PRE_ADD)
      st.seen_pre_add = true;
    else if (e->stage == FPM_STAGE_ADD && st.seen_pre_add)
      return FPM_ACTION_ALLOW;

    st.seen_entries++;
    st.entries_total++;
    bool is_dir = (e->flags & FPM_ENTRY_IS_DIR) != 0;
    bool is_sym = (e->flags & FPM_ENTRY_IS_SYMLINK) != 0;
    bool bad_name = false, legacy = false;
    check_record(st, "archive", e->rel_path,
                 (is_dir || is_sym) ? NULL : e->disk_path, is_dir, callback,
                 instance, bad_name, legacy);

    if (e->stage == FPM_STAGE_PRE_ADD) {
      if ((st.fail_mode == FAIL_NAMES && bad_name) ||
          (st.fail_mode == FAIL_ANY && (bad_name || legacy))) {
        std::string msg = std::string("charset check failed (fail=") +
                          (st.fail_mode == FAIL_NAMES ? "names" : "any") +
                          "); aborting before archive write";
        callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_ERROR);
        st.aborted = true;
        return FPM_ACTION_ABORT;
      }
      if (st.dry_run && st.expected_entries > 0 &&
          st.seen_entries >= st.expected_entries) {
        return FPM_ACTION_STOP;
      }
    }
    return FPM_ACTION_ALLOW;
  }

  case FPM_ARCHIVE_END: {
    CharsetState &st = states()[instance];
    bool scan_legacy = false;
    if (!st.scan_dir.empty() && !st.scan_done) {
      st.scan_done = true;
      size_t visited = 0;
      scan_dir_rec(st, st.scan_dir, "", 0, visited, callback, instance,
                   scan_legacy);
      if (st.fail_mode == FAIL_ANY && scan_legacy)
        st.aborted = true;
    }
    int rc = FPM_OK;
    if (st.seen_entries > 0 || !st.scan_dir.empty())
      rc = emit_report(st, callback, instance);
    st.reset_run();
    return rc;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}
