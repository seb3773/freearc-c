/*
 * fpm-filehash - FreeArc Plugin Module (FPM) for per-file checksum lists
 *
 * Writes & verifies standard sidecar checksum files listing every archived file
 * in a single disk read pass:
 *   <archive>.files.b3       (BLAKE3, 256-bit — b3sum / RapidCRC)
 *   <archive>.files.sha256   (SHA-256, 256-bit — sha256sum / RapidCRC)
 *   <archive>.files.md5      (MD5, 128-bit — md5sum / RSFV / RapidCRC / zhashgen)
 *   <archive>.files.sfv      (CRC-32, 32-bit — RSFV / QuickSFV / RapidCRC / NewCrc)
 *   <archive>.files.xxh3     (XXH3-64, 64-bit — xxhsum / NewCrc / zhashgen)
 *   <archive>.files.xxh128   (XXH3-128, 128-bit — xxh128sum)
 * Honoring --checksum-stem yields <stem>.files.<ext>.
 *
 * On extraction (unarc x/e), verifies extracted files (skipping FPM_STATUS_SKIPPED
 * such as -n and FPM_STATUS_ERROR) against the sidecar (or check=<path>) in
 * constant time.
 *
 * Options (passed via --fpm=filehash:<opt1>,<opt2>...):
 *   alg=<list>                 blake3|sha256|md5|sfv|xxh64|xxh128 (combinable
 *                              with '+' or '|'; presets: both=blake3+sha256,
 *                              repack=blake3+md5+sfv, all=all 6; default: blake3)
 *   out=<path>                 Explicit sidecar path (single algorithm, write)
 *   check=<path> / verify=<p>  Verify an existing checksum list on extract
 *                              (auto-detects algorithm from file extension)
 *   eol=lf|crlf                Line ending for generated files (default: lf)
 *   sep=/|\                    Path separator for generated files (default: /)
 *   mode=gnu|bsd               '  ' (gnu) or ' *' (bsd binary) marker (default: gnu)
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

#define XXH_INLINE_ALL
#include "../../cls/third_party/xtool/xxhash/xxhash.h"
#include "../common/b3.h"
#include "../common/crc32.h"
#include "../common/fpm_util.h"
#include "../common/md5.h"
#include "../common/sha256.h"
#include "../fpm.h"

namespace {

enum OnMismatch { MM_ERROR = 0, MM_WARN = 1, MM_ABORT = 2 };

enum AlgIdx {
  ALG_B3 = 0,
  ALG_SHA256 = 1,
  ALG_MD5 = 2,
  ALG_SFV = 3,
  ALG_XXH64 = 4,
  ALG_XXH128 = 5,
  ALG_COUNT = 6
};

static const unsigned MASK_B3 = 1u << ALG_B3;
static const unsigned MASK_SHA256 = 1u << ALG_SHA256;
static const unsigned MASK_MD5 = 1u << ALG_MD5;
static const unsigned MASK_SFV = 1u << ALG_SFV;
static const unsigned MASK_XXH64 = 1u << ALG_XXH64;
static const unsigned MASK_XXH128 = 1u << ALG_XXH128;
static const unsigned MASK_ALL = (1u << ALG_COUNT) - 1u;

struct AlgMeta {
  const char *name;
  const char *suffix;
  size_t hex_len;
  bool is_sfv;
};

static const AlgMeta kAlgMeta[ALG_COUNT] = {
    {"BLAKE3", ".files.b3", 64, false},
    {"SHA-256", ".files.sha256", 64, false},
    {"MD5", ".files.md5", 32, false},
    {"CRC-32 (SFV)", ".files.sfv", 8, true},
    {"XXH3-64", ".files.xxh3", 16, false},
    {"XXH3-128", ".files.xxh128", 32, false},
};

struct Digests {
  char hex[ALG_COUNT][65];
  Digests() { memset(hex, 0, sizeof(hex)); }
};

struct FileHashState {
  unsigned alg_mask;
  bool alg_explicit;
  std::string out_path;
  std::string check_path;
  bool use_crlf;
  bool use_backslash;
  bool bsd_mode;
  int stem_override; /* -1 = follow host --checksum-stem, 0 = off, 1 = on */
  OnMismatch on_mismatch;
  bool optional_sidecar;
  bool strict;
  bool write_mode;
  bool verify_mode;
  bool failed;
  bool loaded[ALG_COUNT];
  std::string paths[ALG_COUNT];
  fpm_util::AtomicFile *afs[ALG_COUNT];
  std::map<std::string, std::string> expect[ALG_COUNT];
  std::vector<uint8_t> io_buf;
  uint64_t hashed_files;
  uint64_t ok_files;
  uint64_t mismatch_files;
  uint64_t missing_files;
  uint64_t skipped_files;
  uint64_t unreadable_files;

  FileHashState()
      : alg_mask(MASK_B3), alg_explicit(false), use_crlf(false),
        use_backslash(false), bsd_mode(false), stem_override(-1),
        on_mismatch(MM_ERROR), optional_sidecar(false), strict(false),
        write_mode(false), verify_mode(false), failed(false), hashed_files(0),
        ok_files(0), mismatch_files(0), missing_files(0), skipped_files(0),
        unreadable_files(0) {
    for (int i = 0; i < ALG_COUNT; i++) {
      loaded[i] = false;
      afs[i] = NULL;
    }
  }

  void close_files(bool commit_ok = false) {
    for (int i = 0; i < ALG_COUNT; i++) {
      if (afs[i]) {
        if (commit_ok) {
          if (!afs[i]->commit())
            failed = true;
        } else {
          afs[i]->abort();
        }
        delete afs[i];
        afs[i] = NULL;
      }
    }
  }

  void reset_run() {
    close_files();
    write_mode = false;
    verify_mode = false;
    failed = false;
    for (int i = 0; i < ALG_COUNT; i++) {
      loaded[i] = false;
      paths[i].clear();
      expect[i].clear();
    }
    hashed_files = 0;
    ok_files = 0;
    mismatch_files = 0;
    missing_files = 0;
    skipped_files = 0;
    unreadable_files = 0;
  }
};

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

static std::string to_lower_copy(const std::string &s) {
  std::string out = s;
  for (size_t i = 0; i < out.size(); i++)
    out[i] = (char)tolower((unsigned char)out[i]);
  return out;
}

static unsigned alg_token_to_mask(const std::string &raw) {
  std::string v = to_lower_copy(raw);
  if (v == "blake3" || v == "b3")
    return MASK_B3;
  if (v == "sha256" || v == "sha")
    return MASK_SHA256;
  if (v == "md5")
    return MASK_MD5;
  if (v == "sfv" || v == "crc32" || v == "crc")
    return MASK_SFV;
  if (v == "xxh64" || v == "xxh3-64" || v == "xxh3_64" || v == "xxh3")
    return MASK_XXH64;
  if (v == "xxh128" || v == "xxh3-128" || v == "xxh3_128")
    return MASK_XXH128;
  if (v == "both")
    return MASK_B3 | MASK_SHA256;
  if (v == "repack")
    return MASK_B3 | MASK_MD5 | MASK_SFV;
  if (v == "all")
    return MASK_ALL;
  return 0u;
}

static bool parse_alg_list(const std::string &v, unsigned &mask_out) {
  unsigned mask = 0u;
  size_t pos = 0;
  while (pos < v.size()) {
    size_t sep = v.find_first_of("+|", pos);
    std::string part = (sep == std::string::npos) ? v.substr(pos)
                                                  : v.substr(pos, sep - pos);
    pos = (sep == std::string::npos) ? v.size() : sep + 1;
    trim_inplace(part);
    if (part.empty())
      continue;
    unsigned m = alg_token_to_mask(part);
    if (m == 0u)
      return false;
    mask |= m;
  }
  if (mask == 0u)
    return false;
  mask_out = mask;
  return true;
}

static int count_bits(unsigned m) {
  int c = 0;
  while (m) {
    c += (m & 1u) ? 1 : 0;
    m >>= 1;
  }
  return c;
}

static int single_alg_index(unsigned m) {
  for (int i = 0; i < ALG_COUNT; i++) {
    if (m == (1u << i))
      return i;
  }
  return -1;
}

static int detect_alg_from_path(const std::string &path) {
  size_t sl = path.find_last_of("/\\");
  size_t dot = path.find_last_of('.');
  if (dot == std::string::npos || (sl != std::string::npos && dot < sl))
    return -1;
  std::string ext = to_lower_copy(path.substr(dot));
  if (ext == ".b3" || ext == ".blake3")
    return ALG_B3;
  if (ext == ".sha256" || ext == ".sha")
    return ALG_SHA256;
  if (ext == ".md5")
    return ALG_MD5;
  if (ext == ".sfv" || ext == ".crc" || ext == ".crc32")
    return ALG_SFV;
  if (ext == ".xxh3" || ext == ".xxh64" || ext == ".xxh3-64")
    return ALG_XXH64;
  if (ext == ".xxh128" || ext == ".xxh3-128")
    return ALG_XXH128;
  return -1;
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
      unsigned m = 0u;
      if (parse_alg_list(tok, m)) {
        st.alg_mask = m;
        st.alg_explicit = true;
      } else if (tok == "stem") {
        st.stem_override = 1;
      } else if (tok == "optional") {
        st.optional_sidecar = true;
      } else if (tok == "strict") {
        st.strict = true;
      } else if (tok == "crlf") {
        st.use_crlf = true;
      } else if (tok == "lf") {
        st.use_crlf = false;
      } else if (tok == "bsd") {
        st.bsd_mode = true;
      } else if (tok == "gnu") {
        st.bsd_mode = false;
      } else {
        return false;
      }
      continue;
    }
    std::string k = to_lower_copy(tok.substr(0, eq));
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    if (k == "alg" || k == "algo") {
      unsigned m = 0u;
      if (!parse_alg_list(v, m))
        return false;
      st.alg_mask = m;
      st.alg_explicit = true;
    } else if (k == "out" || k == "file") {
      st.out_path = v;
    } else if (k == "check" || k == "verify") {
      st.check_path = v;
    } else if (k == "eol") {
      std::string lv = to_lower_copy(v);
      if (lv == "crlf" || lv == "win" || lv == "dos")
        st.use_crlf = true;
      else if (lv == "lf" || lv == "unix")
        st.use_crlf = false;
      else
        return false;
    } else if (k == "sep") {
      if (v == "\\" || to_lower_copy(v) == "win" || to_lower_copy(v) == "bs")
        st.use_backslash = true;
      else if (v == "/" || to_lower_copy(v) == "unix" ||
               to_lower_copy(v) == "posix")
        st.use_backslash = false;
      else
        return false;
    } else if (k == "mode" || k == "fmt") {
      std::string lv = to_lower_copy(v);
      if (lv == "bsd" || lv == "bin" || lv == "binary")
        st.bsd_mode = true;
      else if (lv == "gnu" || lv == "text")
        st.bsd_mode = false;
      else
        return false;
    } else if (k == "stem") {
      bool b = false;
      if (!fpm_util::parse_strict_bool(v, b))
        return false;
      st.stem_override = b ? 1 : 0;
    } else if (k == "on_mismatch") {
      std::string lv = to_lower_copy(v);
      if (lv == "error" || lv == "fail")
        st.on_mismatch = MM_ERROR;
      else if (lv == "warn")
        st.on_mismatch = MM_WARN;
      else if (lv == "abort")
        st.on_mismatch = MM_ABORT;
      else
        return false;
    } else if (k == "optional") {
      if (!fpm_util::parse_strict_bool(v, st.optional_sidecar))
        return false;
    } else if (k == "strict") {
      if (!fpm_util::parse_strict_bool(v, st.strict))
        return false;
    } else {
      return false;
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

static std::string format_rel_out(const std::string &rel, bool use_backslash) {
  if (!use_backslash)
    return rel;
  std::string out = rel;
  for (size_t i = 0; i < out.size(); i++)
    if (out[i] == '/')
      out[i] = '\\';
  return out;
}

static bool needs_gnu_escape(const std::string &s, bool allow_backslash) {
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '\n' || s[i] == '\r' || (s[i] == '\\' && !allow_backslash))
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

static void write_entry_line(FILE *fp, int alg, const char *hex,
                             const std::string &rel_norm,
                             const FileHashState &st) {
  const char *eol = st.use_crlf ? "\r\n" : "\n";
  std::string rel = format_rel_out(rel_norm, st.use_backslash);
  if (kAlgMeta[alg].is_sfv) {
    fprintf(fp, "%s %s%s", rel.c_str(), hex, eol);
    return;
  }
  const char mark = st.bsd_mode ? '*' : ' ';
  if (needs_gnu_escape(rel, st.use_backslash)) {
    std::string esc = gnu_escape(rel);
    fprintf(fp, "\\%s %c%s%s", hex, mark, esc.c_str(), eol);
  } else {
    fprintf(fp, "%s %c%s%s", hex, mark, rel.c_str(), eol);
  }
}

static bool is_hex_n(const std::string &s, size_t n) {
  if (s.size() != n)
    return false;
  for (size_t i = 0; i < n; i++) {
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

static bool load_sfv_file(const std::string &path,
                          std::map<std::string, std::string> &out) {
  static const size_t kMaxLineBytes = 1024u * 1024u;
  static const size_t kMaxTotalBytes = 64u * 1024u * 1024u;
  FILE *fp = open_utf8(path, "rb");
  if (!fp)
    return false;
  std::string line;
  char buf[4096];
  size_t total_read = 0;
  while (fgets(buf, sizeof(buf), fp)) {
    size_t blen = strlen(buf);
    if (blen > kMaxTotalBytes - total_read || line.size() + blen > kMaxLineBytes) {
      fclose(fp);
      return false;
    }
    total_read += blen;
    line.append(buf, blen);
    if (!line.empty() && line[line.size() - 1] != '\n' && !feof(fp))
      continue;
    while (!line.empty() &&
           (line[line.size() - 1] == '\n' || line[line.size() - 1] == '\r' ||
            line[line.size() - 1] == ' ' || line[line.size() - 1] == '\t'))
      line.resize(line.size() - 1);
    if (line.empty() || line[0] == ';') {
      line.clear();
      continue;
    }
    if (line.size() >= 10) {
      std::string hex = line.substr(line.size() - 8);
      size_t fn_end = line.size() - 8;
      if ((line[fn_end - 1] == ' ' || line[fn_end - 1] == '\t') &&
          is_hex_n(hex, 8)) {
        while (fn_end > 0 &&
               (line[fn_end - 1] == ' ' || line[fn_end - 1] == '\t'))
          fn_end--;
        if (fn_end > 0) {
          std::string fn = line.substr(0, fn_end);
          for (size_t i = 0; i < hex.size(); i++)
            hex[i] = (char)toupper((unsigned char)hex[i]);
          out[normalize_rel(fn.c_str())] = hex;
        }
      }
    }
    line.clear();
  }
  fclose(fp);
  return true;
}

static bool load_hex_file(const std::string &path, size_t expected_len,
                          std::map<std::string, std::string> &out) {
  static const size_t kMaxLineBytes = 1024u * 1024u;
  static const size_t kMaxTotalBytes = 64u * 1024u * 1024u;
  FILE *fp = open_utf8(path, "rb");
  if (!fp)
    return false;
  std::string line;
  char buf[4096];
  size_t total_read = 0;
  while (fgets(buf, sizeof(buf), fp)) {
    size_t blen = strlen(buf);
    if (blen > kMaxTotalBytes - total_read || line.size() + blen > kMaxLineBytes) {
      fclose(fp);
      return false;
    }
    total_read += blen;
    line.append(buf, blen);
    if (!line.empty() && line[line.size() - 1] != '\n' && !feof(fp))
      continue;
    while (!line.empty() &&
           (line[line.size() - 1] == '\n' || line[line.size() - 1] == '\r'))
      line.resize(line.size() - 1);
    if (line.empty() || line[0] == '#' || line[0] == ';') {
      line.clear();
      continue;
    }
    bool escaped = false;
    size_t pos = 0;
    if (line[0] == '\\') {
      escaped = true;
      pos = 1;
    }
    if (line.size() >= pos + expected_len + 2 &&
        (line[pos + expected_len] == ' ' || line[pos + expected_len] == '\t') &&
        (line[pos + expected_len + 1] == ' ' ||
         line[pos + expected_len + 1] == '*' ||
         line[pos + expected_len + 1] == '\t')) {
      std::string hex = line.substr(pos, expected_len);
      if (is_hex_n(hex, expected_len)) {
        std::string fn = line.substr(pos + expected_len + 2);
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

static bool load_checksum_file(int alg, const std::string &path,
                               std::map<std::string, std::string> &out) {
  if (kAlgMeta[alg].is_sfv)
    return load_sfv_file(path, out);
  return load_hex_file(path, kAlgMeta[alg].hex_len, out);
}

static bool hash_file(const char *disk_path, unsigned mask,
                      std::vector<uint8_t> &io_buf, Digests &out) {
  FILE *fp = open_utf8(disk_path, "rb");
  if (!fp)
    return false;
  if (io_buf.size() < 256 * 1024)
    io_buf.resize(256 * 1024);

  fpm_b3::B3Hasher b3;
  fpm_sha256::Sha256Hasher sha;
  fpm_md5::Md5Hasher md5;
  fpm_crc32::Crc32Hasher crc;
  XXH3_state_t xxh64;
  XXH3_state_t xxh128;

  if (mask & MASK_B3)
    b3.reset();
  if (mask & MASK_SHA256)
    sha.reset();
  if (mask & MASK_MD5)
    md5.reset();
  if (mask & MASK_SFV)
    crc.reset();
  if (mask & MASK_XXH64)
    XXH3_64bits_reset(&xxh64);
  if (mask & MASK_XXH128)
    XXH3_128bits_reset(&xxh128);

  size_t nr;
  while ((nr = fread(&io_buf[0], 1, io_buf.size(), fp)) > 0) {
    if (mask & MASK_B3)
      b3.update(&io_buf[0], nr);
    if (mask & MASK_SHA256)
      sha.update(&io_buf[0], nr);
    if (mask & MASK_MD5)
      md5.update(&io_buf[0], nr);
    if (mask & MASK_SFV)
      crc.update(&io_buf[0], nr);
    if (mask & MASK_XXH64)
      XXH3_64bits_update(&xxh64, &io_buf[0], nr);
    if (mask & MASK_XXH128)
      XXH3_128bits_update(&xxh128, &io_buf[0], nr);
  }
  int err = ferror(fp);
  fclose(fp);
  if (err)
    return false;

  if (mask & MASK_B3) {
    uint8_t d[32];
    b3.finalize(d);
    fpm_b3::to_hex(d, 32, out.hex[ALG_B3]);
  }
  if (mask & MASK_SHA256) {
    uint8_t d[32];
    sha.finalize(d);
    fpm_b3::to_hex(d, 32, out.hex[ALG_SHA256]);
  }
  if (mask & MASK_MD5) {
    uint8_t d[16];
    md5.finalize(d);
    fpm_b3::to_hex(d, 16, out.hex[ALG_MD5]);
  }
  if (mask & MASK_SFV) {
    fpm_crc32::to_hex_upper(crc.finalize(), out.hex[ALG_SFV]);
  }
  if (mask & MASK_XXH64) {
    XXH64_canonical_t canon;
    XXH64_canonicalFromHash(&canon, XXH3_64bits_digest(&xxh64));
    fpm_b3::to_hex(canon.digest, 8, out.hex[ALG_XXH64]);
  }
  if (mask & MASK_XXH128) {
    XXH128_canonical_t canon;
    XXH128_canonicalFromHash(&canon, XXH3_128bits_digest(&xxh128));
    fpm_b3::to_hex(canon.digest, 16, out.hex[ALG_XXH128]);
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
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.1.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Per-file BLAKE3 / SHA-256 / MD5 / SFV (CRC-32) / XXH3-64 / XXH3-128 writer and verifier",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=filehash[:opt1,opt2,...]\n  alg=<list>          blake3|sha256|md5|sfv|xxh64|xxh128|both|repack|all\n  out=<path>          Explicit output file path (single algorithm)\n  check=<path>        Verify extracted files against checksum list (alias: verify=<path>)\n  strict=0|1, optional=0|1, on_mismatch=<act>\n  eol=lf|crlf         Line endings; mode=gnu|bsd; sep=<str>; stem=0|1", 0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK);
    std::string param_str, perr;
    if (!fpm_util::get_param_str(callback, instance, 4096, param_str, perr) ||
        (!param_str.empty() && !parse_params(param_str.c_str(), g_st))) {
      callback(instance, FPM_CB_LOG,
               (void *)(!perr.empty()
                            ? perr.c_str()
                            : "invalid option (expected alg=blake3|sha256|md5|sfv|xxh64|xxh128|both|repack|all, eol=lf|crlf, sep=/|\\, mode=gnu|bsd, check=<path>, on_mismatch=error|warn|abort)"),
               FPM_LOG_ERROR);
      erase_state(instance);
      return FPM_ERROR_INVALID_PARAM;
    }
    if (!g_st.check_path.empty() && !g_st.alg_explicit) {
      int det = detect_alg_from_path(g_st.check_path);
      if (det < 0) {
        callback(instance, FPM_CB_LOG,
                 (void *)"cannot infer algorithm from check= extension; pass alg=<single>",
                 FPM_LOG_ERROR);
        erase_state(instance);
        return FPM_ERROR_INVALID_PARAM;
      }
      g_st.alg_mask = 1u << det;
    } else if (!g_st.check_path.empty() && count_bits(g_st.alg_mask) != 1) {
      callback(instance, FPM_CB_LOG,
               (void *)"check= requires a single algorithm", FPM_LOG_ERROR);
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
    bool single_alg = (count_bits(g_st.alg_mask) == 1);
    for (int i = 0; i < ALG_COUNT; i++) {
      if (g_st.alg_mask & (1u << i)) {
        g_st.paths[i] = sidecar_path_for(callback, instance, info,
                                         kAlgMeta[i].suffix, g_st, single_alg);
      }
    }
    g_st.write_mode = (info->cmd == 'a' || info->cmd == 'm' ||
                       info->cmd == 'M' || info->cmd == 'u' ||
                       info->cmd == 'f');
    g_st.verify_mode = (info->cmd == 'x' || info->cmd == 'e');

    if (g_st.write_mode) {
      const char *eol = g_st.use_crlf ? "\r\n" : "\n";
      for (int i = 0; i < ALG_COUNT; i++) {
        if (!(g_st.alg_mask & (1u << i)))
          continue;
        g_st.afs[i] = new fpm_util::AtomicFile();
        if (!g_st.afs[i]->open_temp(g_st.paths[i], false)) {
          g_st.failed = true;
          g_st.close_files(false);
          std::string msg = "cannot open output file: " + g_st.paths[i];
          callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_ERROR);
          return FPM_ERROR_IO;
        }
        if (kAlgMeta[i].is_sfv)
          fprintf(g_st.afs[i]->fp(), "; Generated by FreeArc-c fpm-filehash%s",
                  eol);
      }
    } else if (g_st.verify_mode) {
      bool any_loaded = false;
      std::string first_missing;
      if (!g_st.check_path.empty()) {
        int idx = single_alg_index(g_st.alg_mask);
        if (idx >= 0) {
          g_st.paths[idx] = g_st.check_path;
          g_st.loaded[idx] =
              load_checksum_file(idx, g_st.paths[idx], g_st.expect[idx]);
          any_loaded = g_st.loaded[idx];
          if (!any_loaded)
            first_missing = g_st.paths[idx];
        }
      } else {
        for (int i = 0; i < ALG_COUNT; i++) {
          if (!(g_st.alg_mask & (1u << i)))
            continue;
          g_st.loaded[i] =
              load_checksum_file(i, g_st.paths[i], g_st.expect[i]);
          if (g_st.loaded[i])
            any_loaded = true;
          else if (first_missing.empty())
            first_missing = g_st.paths[i];
        }
      }
      if (!any_loaded) {
        std::string msg =
            "per-file checksum sidecar not found: " + first_missing;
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
      if (e->status == FPM_STATUS_SKIPPED || e->status == FPM_STATUS_ERROR ||
          !e->disk_path || !e->disk_path[0]) {
        g_st.skipped_files++;
        return FPM_OK;
      }
      Digests d;
      if (!hash_file(e->disk_path, g_st.alg_mask, g_st.io_buf, d)) {
        g_st.unreadable_files++;
        std::string msg =
            std::string("cannot read file for hashing: ") + e->disk_path;
        callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_WARN);
        return FPM_OK;
      }
      std::string rel = normalize_rel(e->rel_path);
      for (int i = 0; i < ALG_COUNT; i++) {
        if (g_st.afs[i] && g_st.afs[i]->fp())
          write_entry_line(g_st.afs[i]->fp(), i, d.hex[i], rel, g_st);
      }
      g_st.hashed_files++;
    } else if (g_st.verify_mode) {
      bool any_loaded = false;
      for (int i = 0; i < ALG_COUNT; i++)
        if (g_st.loaded[i])
          any_loaded = true;
      if (!any_loaded)
        return FPM_OK;
      if (e->status == FPM_STATUS_SKIPPED || e->status == FPM_STATUS_ERROR) {
        g_st.skipped_files++;
        return FPM_OK;
      }
      if (!e->disk_path || !e->disk_path[0])
        return FPM_OK;

      std::string rel = normalize_rel(e->rel_path);
      unsigned check_mask = 0u;
      std::map<std::string, std::string>::const_iterator iters[ALG_COUNT];
      for (int i = 0; i < ALG_COUNT; i++) {
        if (!g_st.loaded[i])
          continue;
        iters[i] = g_st.expect[i].find(rel);
        if (iters[i] != g_st.expect[i].end())
          check_mask |= (1u << i);
      }
      if (check_mask == 0u) {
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

      Digests d;
      if (!hash_file(e->disk_path, check_mask, g_st.io_buf, d)) {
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
      for (int i = 0; i < ALG_COUNT; i++) {
        if (!(check_mask & (1u << i)))
          continue;
        if (!consttime_eq_hex(iters[i]->second, d.hex[i])) {
          ok = false;
          std::string msg = std::string(kAlgMeta[i].name) + " mismatch: " + rel;
          callback(instance, FPM_CB_LOG, (void *)msg.c_str(),
                   g_st.on_mismatch == MM_WARN ? FPM_LOG_WARN : FPM_LOG_ERROR);
        }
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
    int exit_code =
        (sz >= (int)sizeof(FpmArchiveSummary) && s) ? s->exit_code : 0;

    int io_err = 0;
    bool was_verify = false;
    for (int i = 0; i < ALG_COUNT; i++) {
      if (g_st.afs[i] && g_st.afs[i]->fp() && ferror(g_st.afs[i]->fp()))
        io_err = 1;
      if (g_st.loaded[i])
        was_verify = true;
    }
    bool was_write = g_st.write_mode;
    bool had_failed = g_st.failed;
    bool commit_ok = (was_write && exit_code == 0 && !io_err && !had_failed);
    g_st.close_files(commit_ok);
    if (was_write && commit_ok && g_st.failed)
      io_err = 1;

    if (was_write) {
      if (exit_code != 0 || io_err || had_failed) {
        g_st.reset_run();
        return (io_err || had_failed) ? FPM_ERROR_IO : FPM_OK;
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
