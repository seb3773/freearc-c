/*
 * fpm-rinex - FreeArc Plugin Module (FPM) for GNSS RINEX / CRINEX metadata
 *
 * Autonomous text parser (zero external dependencies, zero RNXCMP linkage):
 *   - Detects plain RINEX v2/v3/v4 and Compact RINEX (CRINEX v1.0 / v3.0) via
 *     a fast 256-byte header probe (non-RINEX files are skipped immediately).
 *   - Parses headers up to END OF HEADER:
 *       CRINEX VERS   / TYPE, RINEX VERSION / TYPE, MARKER NAME, INTERVAL,
 *       TIME OF FIRST OBS, TIME OF LAST OBS,
 *       # / TYPES OF OBSERV (RINEX 2, multi-line),
 *       SYS / # / OBS TYPES (RINEX 3/4, multi-line, per constellation).
 *   - Optional body=1 scan (observation files 'O', plain RINEX & CRINEX):
 *       Reconstructs CRINEX differential epoch headers ('&' / '>'), skips
 *       CRINEX 3.0 leading '&' lines, honors event flags (0/1 = obs epoch,
 *       2..5 = special events with flag 4 observable updates, 6 = cycle slips),
 *       reports first/last body epoch, gaps, duplicates, truncation, and
 *       complete=yes|no|unknown (unknown whenever first, last, or interval is
 *       missing or invalid).
 *
 * Options (passed via --fpm=rinex:<opt1>,<opt2>...):
 *   fmt=jsonl|csv   Output format (default: jsonl)
 *   out=<path>      Sidecar output path, or "none"/"-" for log-only
 *                   (default: <archive>.rinex.jsonl or .rinex.csv honoring
 *                   --checksum-stem)
 *   body=0|1        Scan body epochs for completeness/gaps (default: 0)
 *   dry_run=0|1     Analyze before archiving and stop cleanly (rc=0)
 */
#include <ctype.h>
#include <math.h>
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
#include <windows.h>
#endif

#include "../common/fpm_util.h"
#include "../fpm.h"

namespace {

static const int kMaxHeaderLines = 50000;
static const int kMaxLineLen = 4096;
static const int kMaxSatsPerEpoch = 512;
static const int kMaxEventLines = 10000;
static const int kMaxObsTypes = 256;

struct EpochTime {
  bool valid;
  int year;
  int month;
  int day;
  int hour;
  int minute;
  double sec;
  double epoch_sec; /* continuous civil seconds since 1970-01-01T00:00:00 */
  EpochTime()
      : valid(false), year(0), month(0), day(0), hour(0), minute(0), sec(0.0),
        epoch_sec(0.0) {}
};

struct RinexRecord {
  std::string rel_path;
  std::string format; /* rnx2, rnx3, rnx4, crx1, crx3, etc. */
  bool is_crinex;
  std::string crinex_version;
  std::string rinex_version;
  int major_ver;
  int crinex_major;
  char file_type;
  char sat_sys;
  std::string marker;
  bool has_interval;
  double interval;
  std::string time_sys;
  EpochTime first_obs;
  EpochTime last_obs;
  bool has_end_of_header;
  std::set<char> systems;
  std::map<char, std::vector<std::string> > obs_types;
  int rnx2_num_obs;

  /* Body scan results */
  bool body_scanned;
  uint64_t epochs;
  bool has_expected;
  uint64_t expected_epochs;
  std::string complete; /* "yes", "no", "unknown" */
  EpochTime first_body_epoch;
  EpochTime last_body_epoch;
  uint64_t gaps;
  uint64_t duplicates;
  uint64_t power_failures;
  uint64_t special_events;
  uint64_t cycle_slips;
  uint64_t header_updates;
  uint64_t body_errors;
  bool truncated;
  std::string hint;

  RinexRecord()
      : is_crinex(false), major_ver(0), crinex_major(0), file_type('?'),
        sat_sys(' '), has_interval(false), interval(0.0),
        has_end_of_header(false), rnx2_num_obs(0), body_scanned(false),
        epochs(0), has_expected(false), expected_epochs(0),
        complete("unknown"), gaps(0), duplicates(0), power_failures(0),
        special_events(0), cycle_slips(0), header_updates(0), body_errors(0),
        truncated(false) {}
};

struct RinexState {
  std::string fmt; /* "jsonl" or "csv" */
  std::string out_path;
  bool out_disabled;
  bool scan_body;
  bool dry_run;
  bool pre_add_seen;
  uint64_t expected_entries;
  uint64_t seen_entries;
  uint64_t non_rinex_skipped;
  uint64_t crinex_files;
  uint64_t obs_files;
  uint64_t complete_yes;
  uint64_t complete_no;
  uint64_t complete_unknown;
  uint64_t total_epochs;
  std::vector<RinexRecord> records;

  RinexState()
      : fmt("jsonl"), out_disabled(false), scan_body(false), dry_run(false),
        pre_add_seen(false), expected_entries(0), seen_entries(0),
        non_rinex_skipped(0), crinex_files(0), obs_files(0), complete_yes(0),
        complete_no(0), complete_unknown(0), total_epochs(0) {}

  void reset_run() {
    pre_add_seen = false;
    expected_entries = 0;
    seen_entries = 0;
    non_rinex_skipped = 0;
    crinex_files = 0;
    obs_files = 0;
    complete_yes = 0;
    complete_no = 0;
    complete_unknown = 0;
    total_epochs = 0;
    records.clear();
  }
};

/* Per-instance heap-allocated state (no static C++ destructor): safe when the
 * host invokes FPM_ARCHIVE_END from atexit() after dlopen'd __cxa_atexit
 * handlers have run, and isolates repeated --fpm=rinex:... flags. */
static std::map<void *, RinexState> *g_states = NULL;

static std::map<void *, RinexState> &states() {
  if (!g_states)
    g_states = new std::map<void *, RinexState>();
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

static std::string trimmed_slice(const std::string &s, size_t off, size_t len) {
  if (off >= s.size())
    return "";
  std::string r = s.substr(off, len);
  trim_inplace(r);
  return r;
}

static std::string lower_ascii(const std::string &s) {
  std::string out = s;
  for (size_t i = 0; i < out.size(); i++)
    out[i] = (char)tolower((unsigned char)out[i]);
  return out;
}

static bool parse_bool(const std::string &v, bool fallback) {
  std::string lv = lower_ascii(v);
  if (lv == "1" || lv == "true" || lv == "yes" || lv == "on")
    return true;
  if (lv == "0" || lv == "false" || lv == "no" || lv == "off")
    return false;
  return fallback;
}

static bool parse_params(const char *params, RinexState &st) {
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
      if (lt == "body")
        st.scan_body = true;
      else if (lt == "dry_run" || lt == "dry-run" || lt == "dry")
        st.dry_run = true;
      else
        return false;
      continue;
    }
    std::string k = lower_ascii(tok.substr(0, eq));
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    if (k == "fmt" || k == "format") {
      std::string lv = lower_ascii(v);
      if (lv != "jsonl" && lv != "csv")
        return false;
      st.fmt = lv;
    } else if (k == "out") {
      if (v == "-" || lower_ascii(v) == "none") {
        st.out_disabled = true;
        st.out_path.clear();
      } else {
        st.out_disabled = false;
        st.out_path = v;
      }
    } else if (k == "body") {
      std::string lv = lower_ascii(v);
      if (lv != "0" && lv != "1" && lv != "true" && lv != "false" &&
          lv != "yes" && lv != "no" && lv != "on" && lv != "off")
        return false;
      st.scan_body = parse_bool(v, st.scan_body);
    } else if (k == "dry_run" || k == "dry-run" || k == "dry") {
      std::string lv = lower_ascii(v);
      if (lv != "0" && lv != "1" && lv != "true" && lv != "false" &&
          lv != "yes" && lv != "no" && lv != "on" && lv != "off")
        return false;
      st.dry_run = parse_bool(v, st.dry_run);
    } else {
      return false;
    }
  }
  return true;
}

static FILE *open_utf8(const char *path, const char *mode) {
  if (!path || !*path)
    return NULL;
  return fpm_util::open_utf8(path, mode);
}

static bool read_line_trimmed_eol(FILE *fp, std::string &out) {
  out.clear();
  bool got_any = false;
  int ch = 0;
  while ((ch = fgetc(fp)) != EOF) {
    got_any = true;
    if (ch == '\n')
      break;
    if (ch == '\0')
      continue;
    if (out.size() < (size_t)kMaxLineLen)
      out.push_back((char)ch);
  }
  if (!got_any)
    return false;
  while (!out.empty() &&
         (out[out.size() - 1] == '\n' || out[out.size() - 1] == '\r'))
    out.erase(out.size() - 1, 1);
  return true;
}

static bool header_label_eq(const std::string &line, const char *label,
                            size_t min_prefix) {
  if (line.size() < 60 + min_prefix)
    return false;
  return strncmp(line.c_str() + 60, label, min_prefix) == 0;
}

static bool parse_strict_int(const std::string &s, int &val) {
  std::string t = s;
  trim_inplace(t);
  if (t.empty())
    return false;
  char *end = NULL;
  long v = strtol(t.c_str(), &end, 10);
  if (!end || *end != '\0')
    return false;
  val = (int)v;
  return true;
}

static bool parse_strict_double(const std::string &s, double &val) {
  std::string t = s;
  trim_inplace(t);
  if (t.empty())
    return false;
  /* Support Fortran D/d exponent notation occasionally emitted in RINEX */
  for (size_t i = 0; i < t.size(); i++) {
    if (t[i] == 'D' || t[i] == 'd')
      t[i] = 'E';
  }
  char *end = NULL;
  double v = strtod(t.c_str(), &end);
  if (!end || *end != '\0' || !isfinite(v))
    return false;
  val = v;
  return true;
}

static bool is_leap_year(int y) {
  return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

static int days_in_month(int y, int m) {
  static const int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m < 1 || m > 12)
    return 0;
  if (m == 2 && is_leap_year(y))
    return 29;
  return kDays[m - 1];
}

/* Howard Hinnant's civil-to-days formula (days since 1970-01-01). */
static int64_t days_from_civil(int y, int m, int d) {
  y -= (m <= 2) ? 1 : 0;
  int64_t era = (y >= 0 ? y : y - 399) / 400;
  int64_t yoe = (int64_t)y - era * 400;
  int64_t mp = m + (m > 2 ? -3 : 9);
  int64_t doy = (153 * mp + 2) / 5 + d - 1;
  int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468;
}

static bool finalize_epoch(EpochTime &t, int y, int m, int d, int H, int M,
                           double S, bool two_digit_year) {
  if (two_digit_year) {
    if (y < 0 || y > 99)
      return false;
    y += (y >= 80) ? 1900 : 2000;
  }
  if (y < 1900 || y > 2999 || m < 1 || m > 12)
    return false;
  if (d < 1 || d > days_in_month(y, m))
    return false;
  if (H < 0 || H > 23 || M < 0 || M > 59 || !isfinite(S) || S < 0.0 ||
      S >= 61.0)
    return false;
  t.valid = true;
  t.year = y;
  t.month = m;
  t.day = d;
  t.hour = H;
  t.minute = M;
  t.sec = S;
  t.epoch_sec = (double)days_from_civil(y, m, d) * 86400.0 + (double)H * 3600.0 +
                (double)M * 60.0 + S;
  return true;
}

/* RINEX 3/4 header TIME OF FIRST/LAST OBS: "YYYY MM DD HH MM SS.sssssss" */
static bool parse_header_time(const std::string &line, EpochTime &t) {
  int y = 0, m = 0, d = 0, H = 0, M = 0;
  double S = 0.0;
  if (!parse_strict_int(trimmed_slice(line, 0, 6), y) ||
      !parse_strict_int(trimmed_slice(line, 6, 6), m) ||
      !parse_strict_int(trimmed_slice(line, 12, 6), d) ||
      !parse_strict_int(trimmed_slice(line, 18, 6), H) ||
      !parse_strict_int(trimmed_slice(line, 24, 6), M) ||
      !parse_strict_double(trimmed_slice(line, 30, 13), S))
    return false;
  return finalize_epoch(t, y, m, d, H, M, S, false);
}

/* RINEX 3/4 & CRX3 epoch header: "> YYYY MM DD HH MM SS.sssssss  F NN" */
static bool parse_epoch_time_v3(const std::string &line, EpochTime &t) {
  if (line.size() < 32 || line[0] != '>')
    return false;
  int y = 0, m = 0, d = 0, H = 0, M = 0;
  double S = 0.0;
  if (!parse_strict_int(trimmed_slice(line, 2, 4), y) ||
      !parse_strict_int(trimmed_slice(line, 7, 2), m) ||
      !parse_strict_int(trimmed_slice(line, 10, 2), d) ||
      !parse_strict_int(trimmed_slice(line, 13, 2), H) ||
      !parse_strict_int(trimmed_slice(line, 16, 2), M) ||
      !parse_strict_double(trimmed_slice(line, 19, 10), S))
    return false;
  return finalize_epoch(t, y, m, d, H, M, S, false);
}

/* RINEX 2 & CRX1 epoch header: " YY MM DD HH MM SS.sssssss  F NN" */
static bool parse_epoch_time_v2(const std::string &line, EpochTime &t) {
  if (line.size() < 29)
    return false;
  int y = 0, m = 0, d = 0, H = 0, M = 0;
  double S = 0.0;
  if (!parse_strict_int(trimmed_slice(line, 1, 2), y) ||
      !parse_strict_int(trimmed_slice(line, 4, 2), m) ||
      !parse_strict_int(trimmed_slice(line, 7, 2), d) ||
      !parse_strict_int(trimmed_slice(line, 10, 2), H) ||
      !parse_strict_int(trimmed_slice(line, 13, 2), M) ||
      !parse_strict_double(trimmed_slice(line, 16, 10), S))
    return false;
  return finalize_epoch(t, y, m, d, H, M, S, true);
}

static std::string format_epoch(const EpochTime &t) {
  if (!t.valid)
    return "";
  int isec = (int)floor(t.sec + 1e-9);
  double frac = t.sec - (double)isec;
  if (frac < 0.0)
    frac = 0.0;
  char base[64];
  snprintf(base, sizeof(base), "%04d-%02d-%02dT%02d:%02d:%02d", t.year,
           t.month, t.day, t.hour, t.minute, isec);
  if (frac >= 1e-6) {
    char fb[32];
    snprintf(fb, sizeof(fb), "%.7f", frac);
    size_t flen = strlen(fb);
    while (flen > 2 && fb[flen - 1] == '0')
      fb[--flen] = '\0';
    if (flen > 2 && fb[0] == '0' && fb[1] == '.') {
      std::string res(base);
      res.append(fb + 1, flen - 1);
      return res;
    }
  }
  return std::string(base);
}

/* Parse RINEX 2 "# / TYPES OF OBSERV" line (initial or continuation). */
static void parse_rnx2_obs_line(const std::string &line, RinexRecord &rec,
                                bool is_update, int &pending_count) {
  char sys_key = (rec.sat_sys != ' ' && rec.sat_sys != '\0') ? rec.sat_sys : 'M';
  std::string cnt_str = trimmed_slice(line, 0, 6);
  if (!cnt_str.empty()) {
    int n = 0;
    if (!parse_strict_int(cnt_str, n) || n < 0 || n > kMaxObsTypes)
      return;
    rec.obs_types[sys_key].clear();
    rec.rnx2_num_obs = n;
    pending_count = n;
    if (is_update)
      rec.header_updates++;
    rec.systems.insert(sys_key);
  }
  if (pending_count <= 0)
    return;
  std::vector<std::string> &vec = rec.obs_types[sys_key];
  for (int i = 0; i < 9 && pending_count > 0; i++) {
    std::string code = trimmed_slice(line, 10 + (size_t)i * 6, 2);
    if (!code.empty())
      vec.push_back(code);
    pending_count--;
  }
}

/* Parse RINEX 3/4 "SYS / # / OBS TYPES" line (initial or continuation). */
static void parse_rnx3_obs_line(const std::string &line, RinexRecord &rec,
                                bool is_update, char &active_sys,
                                int &pending_count) {
  if (line.empty())
    return;
  if (line[0] != ' ') {
    char sc = (char)toupper((unsigned char)line[0]);
    int n = 0;
    if (!parse_strict_int(trimmed_slice(line, 3, 3), n) || n < 0 ||
        n > kMaxObsTypes)
      return;
    active_sys = sc;
    pending_count = n;
    rec.obs_types[sc].clear();
    rec.systems.insert(sc);
    if (is_update)
      rec.header_updates++;
  }
  if (active_sys == '\0' || pending_count <= 0)
    return;
  std::vector<std::string> &vec = rec.obs_types[active_sys];
  for (int i = 0; i < 13 && pending_count > 0; i++) {
    std::string code = trimmed_slice(line, 7 + (size_t)i * 4, 3);
    if (!code.empty())
      vec.push_back(code);
    pending_count--;
  }
}

/* Fast 256-byte magic check before full header scan. */
static bool probe_is_rinex(FILE *fp) {
  unsigned char buf[256];
  size_t n = fread(buf, 1, sizeof(buf), fp);
  fseek(fp, 0, SEEK_SET);
  if (n < 78)
    return false;
  /* Find end of first line */
  size_t eol = 0;
  while (eol < n && buf[eol] != '\n' && buf[eol] != '\r')
    eol++;
  if (eol < 78)
    return false;
  const char *lbl = (const char *)(buf + 60);
  if (eol >= 80 && strncmp(lbl, "RINEX VERSION / TYPE", 20) == 0)
    return true;
  if (eol >= 79 && strncmp(lbl, "CRINEX VERS   / TYPE", 19) == 0)
    return true;
  return false;
}

static bool parse_header(FILE *fp, RinexRecord &rec) {
  std::string line;
  if (!read_line_trimmed_eol(fp, line))
    return false;

  bool found_rnx_ver = false;
  if (header_label_eq(line, "CRINEX VERS   / TYPE", 19)) {
    rec.is_crinex = true;
    rec.crinex_version = trimmed_slice(line, 0, 20);
    rec.crinex_major = atoi(rec.crinex_version.c_str());
    if (rec.crinex_major <= 0)
      return false;
    /* Advance until RINEX VERSION / TYPE (normally line 3) */
    for (int i = 0; i < 16; i++) {
      if (!read_line_trimmed_eol(fp, line))
        return false;
      if (header_label_eq(line, "RINEX VERSION / TYPE", 20)) {
        found_rnx_ver = true;
        break;
      }
    }
    if (!found_rnx_ver)
      return false;
  } else if (header_label_eq(line, "RINEX VERSION / TYPE", 20)) {
    found_rnx_ver = true;
  } else {
    return false;
  }

  rec.rinex_version = trimmed_slice(line, 0, 9);
  rec.major_ver = atoi(rec.rinex_version.c_str());
  if (rec.major_ver < 1 || rec.major_ver > 9)
    return false;
  if (line.size() > 20 && line[20] != ' ')
    rec.file_type = (char)toupper((unsigned char)line[20]);
  if (line.size() > 40 && line[40] != ' ')
    rec.sat_sys = (char)toupper((unsigned char)line[40]);

  char ver_buf[32];
  if (rec.is_crinex)
    snprintf(ver_buf, sizeof(ver_buf), "crx%d", rec.crinex_major);
  else
    snprintf(ver_buf, sizeof(ver_buf), "rnx%d", rec.major_ver);
  rec.format = ver_buf;

  char active_sys = '\0';
  int pending_obs3 = 0;
  int pending_obs2 = 0;

  for (int lno = 0; lno < kMaxHeaderLines; lno++) {
    if (!read_line_trimmed_eol(fp, line))
      break;
    if (header_label_eq(line, "END OF HEADER", 13)) {
      rec.has_end_of_header = true;
      break;
    } else if (header_label_eq(line, "MARKER NAME", 11)) {
      rec.marker = trimmed_slice(line, 0, 60);
    } else if (header_label_eq(line, "INTERVAL", 8)) {
      double iv = 0.0;
      if (parse_strict_double(trimmed_slice(line, 0, 10), iv) && iv > 0.0) {
        rec.has_interval = true;
        rec.interval = iv;
      }
    } else if (header_label_eq(line, "TIME OF FIRST OBS", 17)) {
      parse_header_time(line, rec.first_obs);
      std::string ts = trimmed_slice(line, 48, 3);
      if (!ts.empty())
        rec.time_sys = ts;
    } else if (header_label_eq(line, "TIME OF LAST OBS", 16)) {
      parse_header_time(line, rec.last_obs);
      if (rec.time_sys.empty()) {
        std::string ts = trimmed_slice(line, 48, 3);
        if (!ts.empty())
          rec.time_sys = ts;
      }
    } else if (header_label_eq(line, "SYS / # / OBS TYPES", 19)) {
      parse_rnx3_obs_line(line, rec, false, active_sys, pending_obs3);
    } else if (header_label_eq(line, "# / TYPES OF OBSERV", 19)) {
      parse_rnx2_obs_line(line, rec, false, pending_obs2);
    }
  }

  if (rec.systems.empty() && rec.sat_sys != ' ' && rec.sat_sys != '\0')
    rec.systems.insert(rec.sat_sys);

  if (rec.file_type == 'O') {
    rec.hint = rec.is_crinex ? "lzma" : "hatanaka+lzma";
  } else {
    rec.hint = "ppmd / lzma:max";
  }
  return true;
}

static void record_body_epoch(RinexRecord &rec, const EpochTime &t,
                              char event_flag) {
  rec.epochs++;
  if (event_flag == '1')
    rec.power_failures++;
  if (!rec.first_body_epoch.valid)
    rec.first_body_epoch = t;
  if (rec.last_body_epoch.valid && t.valid) {
    double dt = t.epoch_sec - rec.last_body_epoch.epoch_sec;
    if (dt < 1e-6) {
      rec.duplicates++;
    } else if (rec.has_interval && dt > rec.interval * 1.5 + 1e-6) {
      rec.gaps++;
    }
  }
  if (t.valid)
    rec.last_body_epoch = t;
}

static bool consume_event_lines(FILE *fp, int n, RinexRecord &rec,
                                char event_flag) {
  if (n < 0 || n > kMaxEventLines) {
    rec.body_errors++;
    return false;
  }
  if (event_flag == '6')
    rec.cycle_slips++;
  else
    rec.special_events++;

  std::string line;
  char active_sys = '\0';
  int pending_obs3 = 0;
  int pending_obs2 = 0;
  for (int i = 0; i < n; i++) {
    if (!read_line_trimmed_eol(fp, line)) {
      rec.truncated = true;
      return false;
    }
    if (event_flag == '4') {
      if (header_label_eq(line, "SYS / # / OBS TYPES", 19))
        parse_rnx3_obs_line(line, rec, true, active_sys, pending_obs3);
      else if (header_label_eq(line, "# / TYPES OF OBSERV", 19))
        parse_rnx2_obs_line(line, rec, true, pending_obs2);
    }
  }
  return true;
}

static void crx_repair_line(std::string &prev, const std::string &ds) {
  size_t i = 0;
  for (; i < prev.size() && i < ds.size(); i++) {
    if (ds[i] == ' ')
      continue;
    prev[i] = (ds[i] == '&') ? ' ' : ds[i];
  }
  for (; i < ds.size(); i++)
    prev.push_back((ds[i] == '&') ? ' ' : ds[i]);
}

static void scan_crinex_body(FILE *fp, RinexRecord &rec) {
  const bool is_v2 = (rec.major_ver == 2);
  const char ep_top_from = is_v2 ? '&' : '>';
  const char ep_top_to = is_v2 ? ' ' : '>';
  const size_t event_pos = is_v2 ? 28 : 31;
  const size_t nsat_pos = is_v2 ? 29 : 32;

  std::string dline;
  std::string prev;
  while (read_line_trimmed_eol(fp, dline)) {
    if (dline.empty())
      continue;
    if (rec.crinex_major >= 3) {
      while (!dline.empty() && dline[0] == '&') {
        if (!read_line_trimmed_eol(fp, dline))
          return;
      }
      if (dline.empty())
        continue;
    }
    if (dline[0] == '\032')
      return; /* DOS EOF marker */

    if (dline[0] == ep_top_from) {
      char ev = (dline.size() > event_pos) ? dline[event_pos] : '\0';
      if (ev != '0' && ev != '1') {
        if (ev < '2' || ev > '6') {
          rec.body_errors++;
          return;
        }
        int n = 0;
        if (dline.size() > event_pos + 1)
          parse_strict_int(trimmed_slice(dline, event_pos + 1, 3), n);
        if (!consume_event_lines(fp, n, rec, ev))
          return;
        continue;
      }
      prev = dline;
      prev[0] = ep_top_to;
      for (size_t i = 1; i < prev.size(); i++) {
        if (prev[i] == '&')
          prev[i] = ' ';
      }
    } else {
      if (prev.empty()) {
        rec.body_errors++;
        return;
      }
      crx_repair_line(prev, dline);
    }

    if (prev.size() <= event_pos || prev[0] != ep_top_to) {
      rec.body_errors++;
      return;
    }
    char ev = prev[event_pos];
    if (ev != '0' && ev != '1') {
      rec.body_errors++;
      return;
    }
    EpochTime t;
    bool ok = is_v2 ? parse_epoch_time_v2(prev, t)
                    : parse_epoch_time_v3(prev, t);
    if (!ok) {
      rec.body_errors++;
      return;
    }
    int nsat = 0;
    if (!parse_strict_int(trimmed_slice(prev, nsat_pos, 3), nsat) || nsat < 0 ||
        nsat > kMaxSatsPerEpoch) {
      rec.body_errors++;
      return;
    }
    record_body_epoch(rec, t, ev);

    /* CRINEX body always stores 1 clock line + nsat satellite lines */
    std::string skip;
    if (!read_line_trimmed_eol(fp, skip)) {
      if (nsat > 0)
        rec.truncated = true;
      return;
    }
    for (int i = 0; i < nsat; i++) {
      if (!read_line_trimmed_eol(fp, skip)) {
        rec.truncated = true;
        return;
      }
    }
  }
}

static void scan_rnx3_body(FILE *fp, RinexRecord &rec) {
  std::string line;
  while (read_line_trimmed_eol(fp, line)) {
    if (line.empty())
      continue;
    if (line[0] == '\032')
      return;
    if (line[0] != '>') {
      rec.body_errors++;
      return;
    }
    if (line.size() < 33) {
      rec.body_errors++;
      return;
    }
    char ev = line[31];
    if (ev < '0' || ev > '6') {
      rec.body_errors++;
      return;
    }
    int n = 0;
    if (!parse_strict_int(trimmed_slice(line, 32, 3), n) || n < 0) {
      rec.body_errors++;
      return;
    }
    if (ev >= '2') {
      if (!consume_event_lines(fp, n, rec, ev))
        return;
      continue;
    }
    if (n > kMaxSatsPerEpoch) {
      rec.body_errors++;
      return;
    }
    EpochTime t;
    if (!parse_epoch_time_v3(line, t)) {
      rec.body_errors++;
      return;
    }
    record_body_epoch(rec, t, ev);

    std::string skip;
    for (int i = 0; i < n; i++) {
      if (!read_line_trimmed_eol(fp, skip)) {
        rec.truncated = true;
        return;
      }
    }
  }
}

static void scan_rnx2_body(FILE *fp, RinexRecord &rec) {
  std::string line;
  while (read_line_trimmed_eol(fp, line)) {
    if (line.empty())
      continue;
    if (line[0] == '\032')
      return;
    if (line.size() < 32) {
      rec.body_errors++;
      return;
    }
    char ev = line[28];
    if (ev < '0' || ev > '6') {
      rec.body_errors++;
      return;
    }
    int n = 0;
    if (!parse_strict_int(trimmed_slice(line, 29, 3), n) || n < 0) {
      rec.body_errors++;
      return;
    }
    if (ev >= '2' && ev <= '5') {
      if (!consume_event_lines(fp, n, rec, ev))
        return;
      continue;
    }
    if (n > kMaxSatsPerEpoch) {
      rec.body_errors++;
      return;
    }
    if (ev == '6') {
      rec.cycle_slips++;
    } else {
      EpochTime t;
      if (!parse_epoch_time_v2(line, t)) {
        rec.body_errors++;
        return;
      }
      record_body_epoch(rec, t, ev);
    }

    int sat_cont = (n > 12) ? ((n - 1) / 12) : 0;
    int obs_lines_per_sat =
        (rec.rnx2_num_obs > 0) ? ((rec.rnx2_num_obs + 4) / 5) : 0;
    int skip_lines = sat_cont + n * obs_lines_per_sat;
    std::string skip;
    for (int i = 0; i < skip_lines; i++) {
      if (!read_line_trimmed_eol(fp, skip)) {
        rec.truncated = true;
        return;
      }
    }
    /* If header omitted # / TYPES OF OBSERV, advance until next epoch header */
    if (obs_lines_per_sat == 0 && n > 0) {
      while (read_line_trimmed_eol(fp, skip)) {
        if (skip.size() >= 32 && skip[0] == ' ' && skip[28] >= '0' &&
            skip[28] <= '6') {
          EpochTime probe_t;
          if (parse_epoch_time_v2(skip, probe_t)) {
            int nn = 0;
            if (parse_strict_int(trimmed_slice(skip, 29, 3), nn) && nn >= 0) {
              if (skip[28] >= '2' && skip[28] <= '5') {
                if (!consume_event_lines(fp, nn, rec, skip[28]))
                  return;
              } else if (skip[28] == '6') {
                rec.cycle_slips++;
              } else {
                record_body_epoch(rec, probe_t, skip[28]);
              }
            }
          }
        }
      }
      return;
    }
  }
}

static void compute_completeness(RinexRecord &rec) {
  if (!rec.body_scanned || rec.file_type != 'O') {
    rec.complete = "unknown";
    return;
  }
  if (!rec.first_obs.valid || !rec.last_obs.valid || !rec.has_interval ||
      rec.interval <= 0.0) {
    rec.complete = "unknown";
    return;
  }
  double span = rec.last_obs.epoch_sec - rec.first_obs.epoch_sec;
  if (span < -1e-6) {
    rec.complete = "unknown";
    return;
  }
  double exp_f = floor(span / rec.interval + 1e-6) + 1.0;
  if (!isfinite(exp_f) || exp_f < 1.0 || exp_f > 1e10) {
    rec.complete = "unknown";
    return;
  }
  rec.has_expected = true;
  rec.expected_epochs = (uint64_t)exp_f;
  if (rec.body_errors > 0) {
    rec.complete = "unknown";
  } else if (rec.epochs == rec.expected_epochs && !rec.truncated &&
             rec.gaps == 0 && rec.duplicates == 0) {
    rec.complete = "yes";
  } else {
    rec.complete = "no";
  }
}

static bool inspect_file(const char *disk_path, const char *rel_path,
                         bool scan_body, RinexRecord &rec) {
  FILE *fp = open_utf8(disk_path, "rb");
  if (!fp)
    return false;
  if (!probe_is_rinex(fp)) {
    fclose(fp);
    return false;
  }
  if (!parse_header(fp, rec)) {
    fclose(fp);
    return false;
  }
  rec.rel_path = rel_path ? rel_path : "";
  if (scan_body && rec.file_type == 'O' && rec.has_end_of_header) {
    rec.body_scanned = true;
    if (rec.is_crinex)
      scan_crinex_body(fp, rec);
    else if (rec.major_ver >= 3)
      scan_rnx3_body(fp, rec);
    else if (rec.major_ver == 2)
      scan_rnx2_body(fp, rec);
    else
      rec.body_scanned = false;
  }
  fclose(fp);
  compute_completeness(rec);
  return true;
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

static void write_csv_cell(FILE *fp, const std::string &s) {
  bool need_quote = false;
  for (size_t i = 0; i < s.size(); i++) {
    char c = s[i];
    if (c == ',' || c == '"' || c == '\n' || c == '\r') {
      need_quote = true;
      break;
    }
  }
  if (!need_quote) {
    fwrite(s.data(), 1, s.size(), fp);
    return;
  }
  fputc('"', fp);
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '"')
      fputc('"', fp);
    fputc(s[i], fp);
  }
  fputc('"', fp);
}

static std::string systems_compact(const RinexRecord &rec) {
  std::string out;
  for (std::set<char>::const_iterator it = rec.systems.begin();
       it != rec.systems.end(); ++it)
    out.push_back(*it);
  return out;
}

static std::string obs_compact(const RinexRecord &rec) {
  std::string out;
  bool first_sys = true;
  for (std::map<char, std::vector<std::string> >::const_iterator it =
           rec.obs_types.begin();
       it != rec.obs_types.end(); ++it) {
    if (!first_sys)
      out.push_back(';');
    first_sys = false;
    out.push_back(it->first);
    out.push_back(':');
    for (size_t i = 0; i < it->second.size(); i++) {
      if (i > 0)
        out.push_back('/');
      out += it->second[i];
    }
  }
  return out;
}

static std::string resolve_out_path(const RinexState &st, FPM_CALLBACK cb,
                                    void *inst) {
  if (st.out_disabled)
    return "";
  if (!st.out_path.empty())
    return st.out_path;
  char buf[4096];
  const char *suffix = (st.fmt == "csv") ? ".rinex.csv" : ".rinex.jsonl";
  strncpy(buf, suffix, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';
  int n = cb(inst, FPM_CB_GET_SIDECAR_PATH, buf, (int64_t)sizeof(buf));
  if (n > 0 && buf[0] != '\0')
    return std::string(buf);
  return "";
}

static void emit_report(const RinexState &st, FPM_CALLBACK cb, void *inst) {
  char msg[512];
  snprintf(msg, sizeof(msg),
           "rinex: %llu RINEX file(s) (%llu obs, %llu CRINEX), %llu non-RINEX skipped; "
           "body=%d complete(yes=%llu no=%llu unknown=%llu) epochs=%llu",
           (unsigned long long)st.records.size(),
           (unsigned long long)st.obs_files,
           (unsigned long long)st.crinex_files,
           (unsigned long long)st.non_rinex_skipped, st.scan_body ? 1 : 0,
           (unsigned long long)st.complete_yes,
           (unsigned long long)st.complete_no,
           (unsigned long long)st.complete_unknown,
           (unsigned long long)st.total_epochs);
  cb(inst, FPM_CB_LOG, msg, FPM_LOG_INFO);

  std::string out = resolve_out_path(st, cb, inst);
  if (out.empty())
    return;
  fpm_util::AtomicFile af;
  if (!af.open_temp(out, false)) {
    char err[512];
    snprintf(err, sizeof(err), "rinex: cannot write sidecar '%s'", out.c_str());
    cb(inst, FPM_CB_LOG, err, FPM_LOG_ERROR);
    return;
  }
  FILE *fp = af.fp();

  if (st.fmt == "csv") {
    fputs("rel_path,format,crinex,crinex_version,rinex_version,file_type,"
          "sat_sys,marker,interval,time_sys,first_obs,last_obs,systems,"
          "obs_types,has_end_of_header,body_scanned,epochs,expected_epochs,"
          "complete,first_body_epoch,last_body_epoch,gaps,duplicates,"
          "power_failures,special_events,cycle_slips,header_updates,"
          "body_errors,truncated,hint\n",
          fp);
    for (size_t i = 0; i < st.records.size(); i++) {
      const RinexRecord &r = st.records[i];
      write_csv_cell(fp, r.rel_path);
      fputc(',', fp);
      write_csv_cell(fp, r.format);
      fprintf(fp, ",%d,", r.is_crinex ? 1 : 0);
      write_csv_cell(fp, r.crinex_version);
      fputc(',', fp);
      write_csv_cell(fp, r.rinex_version);
      fputc(',', fp);
      {
        char ft_s[2] = {r.file_type, '\0'};
        write_csv_cell(fp, ft_s);
      }
      fputc(',', fp);
      if (r.sat_sys != ' ' && r.sat_sys != '\0') {
        char ss_s[2] = {r.sat_sys, '\0'};
        write_csv_cell(fp, ss_s);
      }
      fputc(',', fp);
      write_csv_cell(fp, r.marker);
      fputc(',', fp);
      if (r.has_interval)
        fprintf(fp, "%.6g", r.interval);
      fputc(',', fp);
      write_csv_cell(fp, r.time_sys);
      fputc(',', fp);
      write_csv_cell(fp, format_epoch(r.first_obs));
      fputc(',', fp);
      write_csv_cell(fp, format_epoch(r.last_obs));
      fputc(',', fp);
      write_csv_cell(fp, systems_compact(r));
      fputc(',', fp);
      write_csv_cell(fp, obs_compact(r));
      fprintf(fp, ",%d,%d,%llu,", r.has_end_of_header ? 1 : 0,
              r.body_scanned ? 1 : 0, (unsigned long long)r.epochs);
      if (r.has_expected)
        fprintf(fp, "%llu", (unsigned long long)r.expected_epochs);
      fputc(',', fp);
      write_csv_cell(fp, r.complete);
      fputc(',', fp);
      write_csv_cell(fp, format_epoch(r.first_body_epoch));
      fputc(',', fp);
      write_csv_cell(fp, format_epoch(r.last_body_epoch));
      fprintf(fp, ",%llu,%llu,%llu,%llu,%llu,%llu,%llu,%d,",
              (unsigned long long)r.gaps, (unsigned long long)r.duplicates,
              (unsigned long long)r.power_failures,
              (unsigned long long)r.special_events,
              (unsigned long long)r.cycle_slips,
              (unsigned long long)r.header_updates,
              (unsigned long long)r.body_errors, r.truncated ? 1 : 0);
      write_csv_cell(fp, r.hint);
      fputc('\n', fp);
    }
  } else {
    for (size_t i = 0; i < st.records.size(); i++) {
      const RinexRecord &r = st.records[i];
      fputs("{\"type\":\"rinex\",\"rel_path\":", fp);
      write_json_str(fp, r.rel_path.c_str());
      fputs(",\"format\":", fp);
      write_json_str(fp, r.format.c_str());
      fprintf(fp, ",\"crinex\":%s,\"crinex_version\":",
              r.is_crinex ? "true" : "false");
      write_json_str(fp, r.crinex_version.c_str());
      fputs(",\"rinex_version\":", fp);
      write_json_str(fp, r.rinex_version.c_str());
      char ft[2] = {r.file_type, '\0'};
      char ss[2] = {(r.sat_sys == ' ') ? '\0' : r.sat_sys, '\0'};
      fputs(",\"file_type\":", fp);
      write_json_str(fp, ft);
      fputs(",\"sat_sys\":", fp);
      write_json_str(fp, ss);
      fputs(",\"marker\":", fp);
      write_json_str(fp, r.marker.c_str());
      if (r.has_interval)
        fprintf(fp, ",\"interval\":%.6g", r.interval);
      else
        fputs(",\"interval\":null", fp);
      fputs(",\"time_sys\":", fp);
      write_json_str(fp, r.time_sys.c_str());
      fputs(",\"first_obs\":", fp);
      write_json_str(fp, format_epoch(r.first_obs).c_str());
      fputs(",\"last_obs\":", fp);
      write_json_str(fp, format_epoch(r.last_obs).c_str());

      fputs(",\"systems\":[", fp);
      bool first = true;
      for (std::set<char>::const_iterator it = r.systems.begin();
           it != r.systems.end(); ++it) {
        if (!first)
          fputc(',', fp);
        first = false;
        char sc[2] = {*it, '\0'};
        write_json_str(fp, sc);
      }
      fputs("],\"obs_types\":{", fp);
      first = true;
      for (std::map<char, std::vector<std::string> >::const_iterator it =
               r.obs_types.begin();
           it != r.obs_types.end(); ++it) {
        if (!first)
          fputc(',', fp);
        first = false;
        char sc[2] = {it->first, '\0'};
        write_json_str(fp, sc);
        fputs(":[", fp);
        for (size_t j = 0; j < it->second.size(); j++) {
          if (j > 0)
            fputc(',', fp);
          write_json_str(fp, it->second[j].c_str());
        }
        fputc(']', fp);
      }
      fprintf(fp, "},\"has_end_of_header\":%s,\"body_scanned\":%s,\"epochs\":%llu",
              r.has_end_of_header ? "true" : "false",
              r.body_scanned ? "true" : "false",
              (unsigned long long)r.epochs);
      if (r.has_expected)
        fprintf(fp, ",\"expected_epochs\":%llu",
                (unsigned long long)r.expected_epochs);
      else
        fputs(",\"expected_epochs\":null", fp);
      fputs(",\"complete\":", fp);
      write_json_str(fp, r.complete.c_str());
      fputs(",\"first_body_epoch\":", fp);
      write_json_str(fp, format_epoch(r.first_body_epoch).c_str());
      fputs(",\"last_body_epoch\":", fp);
      write_json_str(fp, format_epoch(r.last_body_epoch).c_str());
      fprintf(fp,
              ",\"gaps\":%llu,\"duplicates\":%llu,\"power_failures\":%llu,"
              "\"special_events\":%llu,\"cycle_slips\":%llu,"
              "\"header_updates\":%llu,\"body_errors\":%llu,\"truncated\":%s,"
              "\"hint\":",
              (unsigned long long)r.gaps, (unsigned long long)r.duplicates,
              (unsigned long long)r.power_failures,
              (unsigned long long)r.special_events,
              (unsigned long long)r.cycle_slips,
              (unsigned long long)r.header_updates,
              (unsigned long long)r.body_errors,
              r.truncated ? "true" : "false");
      write_json_str(fp, r.hint.c_str());
      fputs("}\n", fp);
    }
    fprintf(fp,
            "{\"type\":\"summary\",\"rinex_files\":%llu,\"crinex_files\":%llu,"
            "\"obs_files\":%llu,\"non_rinex_skipped\":%llu,"
            "\"complete_yes\":%llu,\"complete_no\":%llu,"
            "\"complete_unknown\":%llu,\"body_scanned\":%s,"
            "\"total_epochs\":%llu}\n",
            (unsigned long long)st.records.size(),
            (unsigned long long)st.crinex_files,
            (unsigned long long)st.obs_files,
            (unsigned long long)st.non_rinex_skipped,
            (unsigned long long)st.complete_yes,
            (unsigned long long)st.complete_no,
            (unsigned long long)st.complete_unknown,
            st.scan_body ? "true" : "false",
            (unsigned long long)st.total_epochs);
  }
  if (!af.commit()) {
    char err[512];
    snprintf(err, sizeof(err), "rinex: cannot commit sidecar '%s'", out.c_str());
    cb(inst, FPM_CB_LOG, err, FPM_LOG_ERROR);
  }
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    RinexState &g_st = states()[instance];
    g_st = RinexState();
    callback(instance, FPM_CB_SET_ID, (void *)"rinex", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"GNSS RINEX/CRINEX metadata & epoch completeness inspector",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=rinex[:opt1,opt2,...]\n  fmt=jsonl|csv       Output format (alias: format)\n  out=<path>          Report path\n  body=0|1            Scan epochs for completeness, gaps & flags\n  dry_run=0|1         Stop cleanly before writing archive (alias: dry)", 0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK | FPM_CAP_PRE_ADD);
    std::string param_str, perr;
    if (!fpm_util::get_param_str(callback, instance, 4096, param_str, perr) ||
        (!param_str.empty() && !parse_params(param_str.c_str(), g_st))) {
      callback(instance, FPM_CB_LOG,
               (void *)(!perr.empty()
                            ? perr.c_str()
                            : "invalid option (expected fmt=jsonl|csv, out=<path|none>, "
                              "body=0|1, dry_run=0|1)"),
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
    RinexState &g_st = states()[instance];
    /* On arc with PRE_ADD, the host calls FPM_ARCHIVE_BEGIN twice: once before
     * PRE_ADD and again inside emit_fpm_after_write. Keep PRE_ADD results. */
    if (!g_st.pre_add_seen) {
      g_st.reset_run();
      const FpmArchiveInfo *info = NULL;
      int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &info, 0);
      if (sz >= (int)sizeof(FpmArchiveInfo) && info) {
        g_st.expected_entries = info->entry_count;
        if (g_st.dry_run && info->entry_count == 0)
          return FPM_ACTION_STOP;
      }
    }
    return FPM_OK;
  }

  case FPM_ENTRY: {
    RinexState &g_st = states()[instance];
    const FpmEntryInfo *e = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz < (int)sizeof(FpmEntryInfo) || !e)
      return FPM_ERROR_INVALID_PARAM;

    if (e->stage == FPM_STAGE_PRE_ADD) {
      g_st.pre_add_seen = true;
      g_st.seen_entries++;
    } else if (e->stage == FPM_STAGE_EXTRACT) {
      if (e->status == FPM_STATUS_SKIPPED || e->status == FPM_STATUS_ERROR)
        return FPM_OK;
      g_st.seen_entries++;
    } else {
      return FPM_OK;
    }

    if (!(e->flags & (FPM_ENTRY_IS_DIR | FPM_ENTRY_IS_SYMLINK)) &&
        e->disk_path && e->disk_path[0] != '\0' && e->size >= 78) {
      RinexRecord rec;
      if (inspect_file(e->disk_path, e->rel_path, g_st.scan_body, rec)) {
        if (rec.is_crinex)
          g_st.crinex_files++;
        if (rec.file_type == 'O')
          g_st.obs_files++;
        if (rec.complete == "yes")
          g_st.complete_yes++;
        else if (rec.complete == "no")
          g_st.complete_no++;
        else
          g_st.complete_unknown++;
        g_st.total_epochs += rec.epochs;
        g_st.records.push_back(rec);
      } else {
        g_st.non_rinex_skipped++;
      }
    } else if (!(e->flags & FPM_ENTRY_IS_DIR)) {
      g_st.non_rinex_skipped++;
    }

    if (e->stage == FPM_STAGE_PRE_ADD && g_st.dry_run &&
        g_st.expected_entries > 0 &&
        g_st.seen_entries >= g_st.expected_entries) {
      return FPM_ACTION_STOP;
    }
    return FPM_ACTION_ALLOW;
  }

  case FPM_ARCHIVE_END: {
    RinexState &g_st = states()[instance];
    if (g_st.seen_entries > 0)
      emit_report(g_st, callback, instance);
    g_st.reset_run();
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}
