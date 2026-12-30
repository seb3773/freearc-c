/*
 * fpm-1c - FreeArc Plugin Module (FPM) for 1C:Enterprise backup inventory
 *          and cold-backup (lock-file) verification
 *
 * Dedicated to the Russian-speaking FreeArc & 1C developer community.
 *
 * Zero external dependencies (reuses fpm/common/sha256.h). Never reads table
 * records, user lists, or dump payloads; never executes 1cv8; never locks files.
 *
 * Recognized files (case-insensitive names/extensions, magic-confirmed):
 *   1Cv8.1CD              ib            "1CDBMSV8" + ver + pages + pagesize (8.3.8+)
 *   1Cv8ddb.1CD           config_store  same signature
 *   1Cv8tmp.1CD           temp_db       same signature (listed in .1c.skip-temp)
 *   other *.1CD           satellite_db  same signature (e.g. 1Cv8snc.1CD)
 *   1Cv8.1CL / *.1CL      lock          lock marker beside .1CD (.1c.skip-temp)
 *   1Cv8tmp.1CL           temp_lock     temp DB lock marker (.1c.skip-temp)
 *   *.dt                  dump          "1CIBDmpF" + ASCII digit '0'..'3' (8.0..8.3)
 *   *.cf/.cfe/.epf/.erf/  config*       16-byte 1C v8 container header plausibility
 *   *.cfu
 *
 * Live/open-base detection:
 *   Cross-checks sibling .1CL / 1Cv8tmp.1CD / 1Cv8tmp.1CL both inside FPM
 *   entries AND directly on disk (case-insensitive directory scan in parent of
 *   disk_path) so hot backups are caught even when -x*.1CL excludes lock files!
 *
 * Stages:
 *   - PRE_ADD (supports dry_run=1 and live=fail abort BEFORE writing archive)
 *   - ADD (deduped after PRE_ADD; on m/M host emits FPM before unlink)
 *   - LIST (disk_path empty -> name/extension only, status="no_source")
 *
 * Options (via --fpm=1c:<opt1>,<opt2>... or ';' separated):
 *   out=<path>|none|-   JSONL output path (default: <archive>.1c.jsonl)
 *   stem=1|0            Override --checksum-stem for default sidecar name
 *   deep=0              Deep parsing reserved for v2 (deep=1 rejected in v1)
 *   hash=sha256|0       Streaming SHA-256 of .1CD/.dt/.cf* (default: sha256)
 *   live=warn|fail|off  Action when lock/temp files sit beside 1Cv8.1CD (def warn)
 *   lists=1|0           Write .1c.bases / .1c.dumps / .1c.skip-temp (default: 1)
 *   dry_run=0|1         Stop cleanly in PRE_ADD before archiving (default: 0)
 *   soft=1|0            Warn instead of failing on unreadable files/I/O (def 1)
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
#include <unistd.h>
#endif

#include "../common/sha256.h"
#include "../fpm.h"

namespace {

static const size_t kHashBufBytes = 1024U * 1024U;

enum LiveMode { LIVE_WARN = 0, LIVE_FAIL = 1, LIVE_OFF = 2 };

struct OneCRecord {
  std::string path;
  std::string rel_dir;
  std::string kind;   /* ib, config_store, temp_db, satellite_db, lock, temp_lock, dump, config, extension, epf, erf, config_update */
  std::string status; /* ok, no_source, error */
  std::string format;
  std::string error;
  std::string live_hint; /* none, lock_file, temp_db, temp_lock, multiple */
  std::string sha256;
  uint64_t size;
  bool is_1cd;
  uint32_t pagesize;
  uint32_t pages;
  bool size_ok;
  bool size_aligned;
  bool future_version;

  OneCRecord()
      : size(0), is_1cd(false), pagesize(0), pages(0), size_ok(false),
        size_aligned(false), future_version(false) {}
};

struct OneCState {
  std::string out_path;
  int stem_override;
  bool do_hash;
  LiveMode live_mode;
  bool emit_lists;
  bool dry_run;
  bool soft;

  /* Per-run state */
  std::string archive_path;
  bool archive_stem_flag;
  uint64_t expected_entries;
  uint64_t seen_entries;
  bool seen_pre_add;
  uint64_t total_files;
  bool aborted_live;
  std::map<std::string, uint32_t> dir_live_flags; /* norm_rel_dir -> bitmask */
  std::vector<OneCRecord> records;

  OneCState()
      : stem_override(-1), do_hash(true), live_mode(LIVE_WARN),
        emit_lists(true), dry_run(false), soft(true), archive_stem_flag(false),
        expected_entries(0), seen_entries(0), seen_pre_add(false),
        total_files(0), aborted_live(false) {}

  void reset_run() {
    archive_path.clear();
    archive_stem_flag = false;
    expected_entries = 0;
    seen_entries = 0;
    seen_pre_add = false;
    total_files = 0;
    aborted_live = false;
    dir_live_flags.clear();
    records.clear();
  }
};

static const uint32_t kLiveLock = 1u << 0;
static const uint32_t kLiveTempDb = 1u << 1;
static const uint32_t kLiveTempLock = 1u << 2;

/* Heap-allocated per-instance state (no static destructors; safe with dlopen). */
static std::map<void *, OneCState> *g_states = NULL;

static std::map<void *, OneCState> &states() {
  if (!g_states)
    g_states = new std::map<void *, OneCState>();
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

static uint32_t u32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static std::string parent_dir(const std::string &p) {
  size_t sl = p.find_last_of("/\\");
  if (sl == std::string::npos)
    return "";
  if (sl == 0)
    return "/";
  return p.substr(0, sl);
}

static std::string base_name_lower(const std::string &p) {
  size_t sl = p.find_last_of("/\\");
  std::string b = (sl == std::string::npos) ? p : p.substr(sl + 1);
  return lower_ascii(b.c_str());
}

static std::string norm_rel_dir_lower(const char *rel_c) {
  std::string s = lower_ascii(rel_c ? rel_c : "");
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '\\')
      s[i] = '/';
  }
  if (s.size() >= 2 && s[0] == '.' && s[1] == '/')
    s.erase(0, 2);
  return parent_dir(s);
}

static std::string classify_name(const std::string &base_l) {
  if (base_l == "1cv8.1cd")
    return "ib";
  if (base_l == "1cv8ddb.1cd")
    return "config_store";
  if (base_l == "1cv8tmp.1cd")
    return "temp_db";
  if (has_suffix(base_l, ".1cd"))
    return "satellite_db";
  if (base_l == "1cv8tmp.1cl")
    return "temp_lock";
  if (base_l == "1cv8.1cl" || has_suffix(base_l, ".1cl"))
    return "lock";
  if (has_suffix(base_l, ".dt"))
    return "dump";
  if (has_suffix(base_l, ".cf"))
    return "config";
  if (has_suffix(base_l, ".cfe"))
    return "extension";
  if (has_suffix(base_l, ".epf"))
    return "epf";
  if (has_suffix(base_l, ".erf"))
    return "erf";
  if (has_suffix(base_l, ".cfu"))
    return "config_update";
  return "";
}

static bool is_valid_pagesize(uint32_t ps) {
  return ps == 4096U || ps == 8192U || ps == 16384U || ps == 32768U ||
         ps == 65536U;
}

static uint32_t live_flag_for_name(const std::string &base_l) {
  if (base_l == "1cv8tmp.1cd")
    return kLiveTempDb;
  if (base_l == "1cv8tmp.1cl")
    return kLiveTempLock;
  if (base_l == "1cv8.1cl" || has_suffix(base_l, ".1cl"))
    return kLiveLock;
  return 0;
}

/* Case-insensitive read-only directory scan on disk to catch live lock/temp
 * files even when the user excluded *.1CL or 1Cv8tmp.* via -x. */
static uint32_t scan_disk_live_flags(const char *disk_path) {
  if (!disk_path || !*disk_path)
    return 0;
  std::string dir = parent_dir(disk_path);
  if (dir.empty())
    dir = ".";
  uint32_t flags = 0;
#ifdef _WIN32
  std::string pat = dir;
  if (!pat.empty() && pat[pat.size() - 1] != '\\' && pat[pat.size() - 1] != '/')
    pat.push_back('\\');
  pat.push_back('*');
  int wlen = MultiByteToWideChar(CP_UTF8, 0, pat.c_str(), -1, NULL, 0);
  if (wlen > 0) {
    std::vector<wchar_t> wpat(wlen);
    MultiByteToWideChar(CP_UTF8, 0, pat.c_str(), -1, &wpat[0], wlen);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(&wpat[0], &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
          continue;
        int n = WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, NULL, 0, NULL, NULL);
        if (n > 0) {
          std::vector<char> nb(n);
          WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, &nb[0], n, NULL, NULL);
          flags |= live_flag_for_name(lower_ascii(&nb[0]));
        }
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
  }
#else
  DIR *d = opendir(dir.c_str());
  if (!d)
    return 0;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (ent->d_name[0] == '.' &&
        (ent->d_name[1] == '\0' || (ent->d_name[1] == '.' && ent->d_name[2] == '\0')))
      continue;
    flags |= live_flag_for_name(lower_ascii(ent->d_name));
  }
  closedir(d);
#endif
  return flags;
}

static std::string live_hint_from_flags(uint32_t flags) {
  int bits = ((flags & kLiveLock) ? 1 : 0) + ((flags & kLiveTempDb) ? 1 : 0) +
             ((flags & kLiveTempLock) ? 1 : 0);
  if (bits == 0)
    return "none";
  if (bits > 1)
    return "multiple";
  if (flags & kLiveLock)
    return "lock_file";
  if (flags & kLiveTempDb)
    return "temp_db";
  return "temp_lock";
}

static bool compute_sha256_file(FILE *fp, std::string &hex_out) {
  if (seek64(fp, 0, SEEK_SET) != 0)
    return false;
  std::vector<uint8_t> buf(kHashBufBytes);
  fpm_sha256::Sha256Hasher h;
  h.reset();
  for (;;) {
    size_t n = fread(&buf[0], 1, buf.size(), fp);
    if (n > 0)
      h.update(&buf[0], n);
    if (n < buf.size()) {
      if (ferror(fp))
        return false;
      break;
    }
  }
  uint8_t dig[32];
  h.finalize(dig);
  static const char kHex[] = "0123456789abcdef";
  hex_out.assign(64, '0');
  for (int i = 0; i < 32; i++) {
    hex_out[i * 2] = kHex[(dig[i] >> 4) & 0xF];
    hex_out[i * 2 + 1] = kHex[dig[i] & 0xF];
  }
  return true;
}

static void inspect_1cd(FILE *fp, uint64_t fsz, OneCRecord &rec) {
  rec.is_1cd = true;
  if (fsz < 24) {
    rec.status = "error";
    rec.error = "truncated 1CD header (<24 bytes)";
    return;
  }
  uint8_t hdr[24];
  if (seek64(fp, 0, SEEK_SET) != 0 || fread(hdr, 1, 24, fp) != 24) {
    rec.status = "error";
    rec.error = "cannot read 1CD header";
    return;
  }
  if (memcmp(hdr, "1CDBMSV8", 8) != 0) {
    rec.status = "error";
    rec.error = "invalid 1CD signature (expected 1CDBMSV8)";
    return;
  }
  unsigned v1 = hdr[8], v2 = hdr[9], v3 = hdr[10], v4 = hdr[11];
  char vbuf[32];
  snprintf(vbuf, sizeof(vbuf), "%u.%u.%u.%u", v1, v2, v3, v4);
  rec.format = vbuf;
  rec.pages = u32_le(hdr + 12);

  bool is_838_plus = (v1 > 8) || (v1 == 8 && v2 > 3) ||
                     (v1 == 8 && v2 == 3 && v3 >= 8);
  if (is_838_plus) {
    uint32_t raw_ps = u32_le(hdr + 20);
    if (raw_ps == 0) {
      rec.pagesize = 4096U;
    } else if (is_valid_pagesize(raw_ps)) {
      rec.pagesize = raw_ps;
    } else {
      rec.status = "error";
      rec.error = "invalid 1CD page size";
      return;
    }
  } else {
    rec.pagesize = 4096U;
  }

  rec.size_aligned = (fsz > 0 && (fsz % (uint64_t)rec.pagesize) == 0);
  uint64_t expected = 0;
  if (rec.pages > 0 &&
      (uint64_t)rec.pages <= UINT64_MAX / (uint64_t)rec.pagesize) {
    expected = (uint64_t)rec.pages * (uint64_t)rec.pagesize;
  }
  rec.size_ok = (expected > 0 && expected == fsz);
  rec.status = "ok";
}

static void inspect_dt(FILE *fp, uint64_t fsz, OneCRecord &rec) {
  if (fsz < 9) {
    rec.status = "error";
    rec.error = "truncated .dt header (<9 bytes)";
    return;
  }
  uint8_t hdr[9];
  if (seek64(fp, 0, SEEK_SET) != 0 || fread(hdr, 1, 9, fp) != 9) {
    rec.status = "error";
    rec.error = "cannot read .dt header";
    return;
  }
  if (memcmp(hdr, "1CIBDmpF", 8) != 0) {
    rec.status = "error";
    rec.error = "invalid .dt signature (expected 1CIBDmpF)";
    return;
  }
  uint8_t gen = hdr[8];
  if (gen == '0')
    rec.format = "dt_v0_8.0";
  else if (gen == '1')
    rec.format = "dt_v1_8.1";
  else if (gen == '2')
    rec.format = "dt_v2_8.2";
  else if (gen == '3')
    rec.format = "dt_v3_8.3";
  else if (gen >= '4' && gen <= '9') {
    char fb[32];
    snprintf(fb, sizeof(fb), "dt_v%c_future", (char)gen);
    rec.format = fb;
    rec.future_version = true;
  } else {
    rec.status = "error";
    rec.error = "invalid .dt generation digit";
    return;
  }
  rec.status = "ok";
}

static void inspect_v8_container(FILE *fp, uint64_t fsz, OneCRecord &rec) {
  if (fsz < 16) {
    rec.status = "error";
    rec.error = "truncated 1C v8 container (<16 bytes)";
    return;
  }
  uint8_t hdr[16];
  if (seek64(fp, 0, SEEK_SET) != 0 || fread(hdr, 1, 16, fp) != 16) {
    rec.status = "error";
    rec.error = "cannot read 1C v8 container header";
    return;
  }
  uint32_t next_page = u32_le(hdr);
  uint32_t page_size = u32_le(hdr + 4);
  uint32_t storage_ver = u32_le(hdr + 8);
  uint32_t reserved = u32_le(hdr + 12);
  bool next_ok = (next_page == 0x7FFFFFFFU || (uint64_t)next_page < fsz);
  bool ps_ok = (page_size >= 16U && page_size <= 16U * 1024U * 1024U);
  bool ver_ok = (storage_ver <= 16U && reserved == 0U);
  if (!next_ok || !ps_ok || !ver_ok) {
    rec.status = "error";
    rec.error = "implausible 1C v8 container header";
    return;
  }
  rec.pagesize = page_size;
  rec.format = "v8_container";
  rec.status = "ok";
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

static bool parse_params(const char *params, OneCState &st, std::string &err) {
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
      if (tok == "dry_run") {
        st.dry_run = true;
        continue;
      }
      if (tok == "stem") {
        st.stem_override = 1;
        continue;
      }
      err = "unexpected option token '" + tok + "'";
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
      if (!parse_bool(vl, b)) {
        err = "invalid stem value (expected 0|1)";
        return false;
      }
      st.stem_override = b ? 1 : 0;
    } else if (k == "deep") {
      if (!parse_bool(vl, b) || b) {
        err = "deep=1 is not implemented in v1 (only deep=0 supported)";
        return false;
      }
    } else if (k == "hash") {
      if (vl == "sha256")
        st.do_hash = true;
      else if (vl == "0" || vl == "none" || vl == "off")
        st.do_hash = false;
      else {
        err = "invalid hash value (expected sha256|0)";
        return false;
      }
    } else if (k == "live") {
      if (vl == "warn")
        st.live_mode = LIVE_WARN;
      else if (vl == "fail" || vl == "error" || vl == "abort")
        st.live_mode = LIVE_FAIL;
      else if (vl == "off" || vl == "0" || vl == "none")
        st.live_mode = LIVE_OFF;
      else {
        err = "invalid live value (expected warn|fail|off)";
        return false;
      }
    } else if (k == "lists") {
      if (!parse_bool(vl, st.emit_lists)) {
        err = "invalid lists value (expected 0|1)";
        return false;
      }
    } else if (k == "dry_run") {
      if (!parse_bool(vl, st.dry_run)) {
        err = "invalid dry_run value (expected 0|1)";
        return false;
      }
    } else if (k == "soft") {
      if (!parse_bool(vl, st.soft)) {
        err = "invalid soft value (expected 0|1)";
        return false;
      }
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

static std::string compute_base(const OneCState &st) {
  bool use_stem = (st.stem_override >= 0) ? (st.stem_override != 0)
                                          : st.archive_stem_flag;
  std::string base = st.archive_path.empty() ? "archive" : st.archive_path;
  if (use_stem)
    base = strip_arc_ext(base);
  return base;
}

static std::string resolve_jsonl_path(const OneCState &st) {
  if (st.out_path == "none" || st.out_path == "-")
    return "";
  if (!st.out_path.empty())
    return st.out_path;
  return compute_base(st) + ".1c.jsonl";
}

static void append_json_str(std::string &out, const char *s) {
  out.push_back('"');
  if (s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
      if (*p == '"')
        out += "\\\"";
      else if (*p == '\\')
        out += "\\\\";
      else if (*p == '\n')
        out += "\\n";
      else if (*p == '\r')
        out += "\\r";
      else if (*p == '\t')
        out += "\\t";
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

static int emit_report(OneCState &st, FPM_CALLBACK cb, void *inst) {
  uint64_t bases = 0, dumps = 0, configs = 0, temp_items = 0;
  uint64_t live_warnings = 0, errors = 0, no_source = 0, total_bytes = 0;
  std::string bases_lst, dumps_lst, skip_temp_lst;

  for (size_t i = 0; i < st.records.size(); i++) {
    OneCRecord &r = st.records[i];
    total_bytes += r.size;
    if (r.kind == "ib" || r.kind == "config_store") {
      std::map<std::string, uint32_t>::const_iterator dit =
          st.dir_live_flags.find(r.rel_dir);
      uint32_t flags = (dit != st.dir_live_flags.end()) ? dit->second : 0;
      if (r.live_hint.empty() || r.live_hint == "none")
        r.live_hint = live_hint_from_flags(flags);
      if (r.live_hint != "none" && st.live_mode != LIVE_OFF)
        live_warnings++;
      bases++;
      bases_lst += r.path;
      bases_lst.push_back('\n');
    } else if (r.kind == "dump") {
      dumps++;
      dumps_lst += r.path;
      dumps_lst.push_back('\n');
    } else if (r.kind == "temp_db" || r.kind == "lock" || r.kind == "temp_lock") {
      temp_items++;
      skip_temp_lst += r.path;
      skip_temp_lst.push_back('\n');
    } else if (r.kind == "config" || r.kind == "extension" || r.kind == "epf" ||
               r.kind == "erf" || r.kind == "config_update") {
      configs++;
    }
    if (r.status == "error")
      errors++;
    else if (r.status == "no_source")
      no_source++;
  }

  char sum_buf[256];
  snprintf(sum_buf, sizeof(sum_buf),
           "1c: bases=%llu, dumps=%llu, configs=%llu, temp_lock=%llu, live_warnings=%llu, no_source=%llu, errors=%llu",
           (unsigned long long)bases, (unsigned long long)dumps,
           (unsigned long long)configs, (unsigned long long)temp_items,
           (unsigned long long)live_warnings, (unsigned long long)no_source,
           (unsigned long long)errors);
  cb(inst, FPM_CB_LOG, sum_buf,
     (live_warnings > 0 && st.live_mode == LIVE_WARN) ? FPM_LOG_WARN
                                                      : FPM_LOG_INFO);

  bool io_failed = false;
  std::string jpath = resolve_jsonl_path(st);
  if (!jpath.empty()) {
    std::string data;
    data.reserve(st.records.size() * 192 + 256);
    for (size_t i = 0; i < st.records.size(); i++) {
      const OneCRecord &r = st.records[i];
      char nb[128];
      data += "{\"path\":";
      append_json_str(data, r.path.c_str());
      data += ",\"kind\":";
      append_json_str(data, r.kind.c_str());
      data += ",\"status\":";
      append_json_str(data, r.status.c_str());
      if (!r.format.empty()) {
        data += ",\"format\":";
        append_json_str(data, r.format.c_str());
      }
      if (r.is_1cd && r.pagesize > 0) {
        snprintf(nb, sizeof(nb),
                 ",\"pagesize\":%u,\"pages\":%u,\"size_ok\":%s,\"size_aligned\":%s",
                 r.pagesize, r.pages, r.size_ok ? "true" : "false",
                 r.size_aligned ? "true" : "false");
        data += nb;
      } else if (r.pagesize > 0) {
        snprintf(nb, sizeof(nb), ",\"pagesize\":%u", r.pagesize);
        data += nb;
      }
      snprintf(nb, sizeof(nb), ",\"size\":%llu", (unsigned long long)r.size);
      data += nb;
      if (!r.live_hint.empty() && (r.kind == "ib" || r.kind == "config_store")) {
        data += ",\"live_hint\":";
        append_json_str(data, r.live_hint.c_str());
      }
      if (r.future_version)
        data += ",\"future_version\":true";
      if (!r.sha256.empty()) {
        data += ",\"sha256\":";
        append_json_str(data, r.sha256.c_str());
      }
      if (!r.error.empty()) {
        data += ",\"error\":";
        append_json_str(data, r.error.c_str());
      }
      data += "}\n";
    }
    char sb[256];
    snprintf(sb, sizeof(sb),
             "{\"record\":\"summary\",\"bases\":%llu,\"dumps\":%llu,"
             "\"configs\":%llu,\"temp_lock\":%llu,\"live_warnings\":%llu,"
             "\"no_source\":%llu,\"errors\":%llu,\"total_bytes\":%llu}\n",
             (unsigned long long)bases, (unsigned long long)dumps,
             (unsigned long long)configs, (unsigned long long)temp_items,
             (unsigned long long)live_warnings, (unsigned long long)no_source,
             (unsigned long long)errors, (unsigned long long)total_bytes);
    data += sb;
    if (!write_all_atomic(jpath, data)) {
      std::string err = "cannot write 1c JSONL: " + jpath;
      cb(inst, FPM_CB_LOG, (void *)err.c_str(),
         st.soft ? FPM_LOG_WARN : FPM_LOG_ERROR);
      io_failed = true;
    }
  }

  if (st.emit_lists && jpath != "") {
    std::string base = compute_base(st);
    if (!bases_lst.empty() && !write_all_atomic(base + ".1c.bases", bases_lst))
      io_failed = true;
    if (!dumps_lst.empty() && !write_all_atomic(base + ".1c.dumps", dumps_lst))
      io_failed = true;
    if (!skip_temp_lst.empty() &&
        !write_all_atomic(base + ".1c.skip-temp", skip_temp_lst))
      io_failed = true;
  }

  if (st.aborted_live)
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
    OneCState &st = states()[instance];
    st = OneCState();
    callback(instance, FPM_CB_SET_ID, (void *)"1c", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"1C:Enterprise backup inventory & cold-backup lock checker",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=1c[:opt1,opt2,...]\n  out=<path>          JSONL report path (default: <archive>.1c.jsonl)\n  lists=0|1           Emit @listfile splits\n  live=warn|fail|off  Detect live locks (.1CL, 1Cv8tmp.*)\n  hash=0|1            Compute streaming SHA-256\n  deep=0|1            Read deeper header metadata\n  dry_run=0|1         Stop cleanly before writing archive\n  stem=0|1, soft=0|1  Override --checksum-stem / soft-fail", 0);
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
    OneCState &st = states()[instance];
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
    OneCState &st = states()[instance];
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
    if (!(e->flags & FPM_ENTRY_IS_DIR) && !(e->flags & FPM_ENTRY_IS_SYMLINK)) {
      st.total_files++;
      const char *rel_c = e->rel_path ? e->rel_path : "";
      std::string base_l = base_name_lower(rel_c);
      std::string rel_dir = norm_rel_dir_lower(rel_c);
      uint32_t lf = live_flag_for_name(base_l);
      if (lf != 0)
        st.dir_live_flags[rel_dir] |= lf;

      std::string kind = classify_name(base_l);
      if (!kind.empty()) {
        OneCRecord rec;
        rec.path = rel_c;
        rec.rel_dir = rel_dir;
        rec.kind = kind;
        rec.size = e->size;

        bool is_db = (kind == "ib" || kind == "config_store");
        if (is_db && st.live_mode != LIVE_OFF && e->disk_path &&
            e->disk_path[0] != '\0') {
          uint32_t disk_flags = scan_disk_live_flags(e->disk_path);
          if (disk_flags != 0)
            st.dir_live_flags[rel_dir] |= disk_flags;
          uint32_t combined = st.dir_live_flags[rel_dir];
          rec.live_hint = live_hint_from_flags(combined);
          if (combined != 0 && st.live_mode == LIVE_FAIL &&
              e->stage == FPM_STAGE_PRE_ADD) {
            std::string msg = std::string(rel_c) +
                              ": live 1C lock/temp file detected (" +
                              rec.live_hint + "); aborting (live=fail)";
            callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_ERROR);
            st.aborted_live = true;
            st.records.push_back(rec);
            return FPM_ACTION_ABORT;
          }
          if (combined != 0 && st.live_mode == LIVE_WARN) {
            std::string msg = std::string(rel_c) +
                              ": probable live 1C base (" + rec.live_hint + ")";
            callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_WARN);
          }
        }

        if (!e->disk_path || e->disk_path[0] == '\0') {
          rec.status = "no_source";
        } else if (kind == "lock" || kind == "temp_lock") {
          rec.status = "ok";
        } else {
          FILE *fp = open_utf8(e->disk_path, "rb");
          if (!fp) {
            rec.status = "error";
            rec.error = "cannot open file";
          } else {
            uint64_t fsz = e->size;
            if (seek64(fp, 0, SEEK_END) == 0) {
              int64_t s = tell64(fp);
              if (s >= 0)
                fsz = (uint64_t)s;
            }
            rec.size = fsz;
            if (kind == "ib" || kind == "config_store" || kind == "temp_db" ||
                kind == "satellite_db") {
              inspect_1cd(fp, fsz, rec);
            } else if (kind == "dump") {
              inspect_dt(fp, fsz, rec);
            } else {
              inspect_v8_container(fp, fsz, rec);
            }
            if (st.do_hash && rec.status == "ok") {
              if (!compute_sha256_file(fp, rec.sha256)) {
                rec.status = "error";
                rec.error = "SHA-256 read error";
              }
            }
            fclose(fp);
          }
          if (rec.status == "error") {
            std::string w = std::string(rel_c) + ": " + rec.error;
            callback(instance, FPM_CB_LOG, (void *)w.c_str(), FPM_LOG_WARN);
          }
          if (rec.future_version) {
            std::string w = std::string(rel_c) +
                            ": unrecognized future .dt generation (" +
                            rec.format + ")";
            callback(instance, FPM_CB_LOG, (void *)w.c_str(), FPM_LOG_WARN);
          }
        }
        st.records.push_back(rec);
      }
    }

    if (e->stage == FPM_STAGE_PRE_ADD && st.dry_run &&
        st.expected_entries > 0 && st.seen_entries >= st.expected_entries) {
      return FPM_ACTION_STOP;
    }
    return FPM_ACTION_ALLOW;
  }

  case FPM_ARCHIVE_END: {
    OneCState &st = states()[instance];
    int rc = FPM_OK;
    if (st.seen_entries > 0)
      rc = emit_report(st, callback, instance);
    st.reset_run();
    return rc;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}
