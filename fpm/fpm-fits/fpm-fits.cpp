/*
 * fpm-fits - FreeArc Plugin Module (FPM) for FITS astronomy header cataloging
 *
 * Internal zero-CFITSIO FITS parser (80-char cards, 2880-byte blocks, HDU by
 * HDU). Never loads pixel arrays: plain files skip HDU data via fseeko;
 * .fits.gz files inflate only HDU 0 header by default (gz_all=1 streams
 * through subsequent HDUs up to max_gz_mb using the shared gzip_stream.h
 * helper backed by vendored zlib inflate).
 *
 * Extracts per HDU:
 *   BITPIX, NAXIS, NAXIS1..k, PCOUNT, GCOUNT, XTENSION, data_bytes,
 *   OBJECT, DATE-OBS, INSTRUME, TELESCOP, EXPTIME, FILTER, EXTNAME, hint_cls.
 *
 * Output: .fitscat.jsonl (one {"record":"fits",...} per FITS file + summary).
 *
 * Options (passed via --fpm=fits:<opt1>,<opt2>...):
 *   out=<path>|none|-   Output JSONL path (default: <archive>.fitscat.jsonl,
 *                       honoring --checksum-stem)
 *   gz_all=0|1          On .fits.gz: 0=HDU 0 header only (default), 1=all HDUs
 *   max_gz_mb=<N>       Decompression cap per .fits.gz when gz_all=1 (default: 256)
 *   dry_run=0|1         Analyze before archiving and stop cleanly (rc=0)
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

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#endif

#include "../common/gzip_stream.h"
#include "../fpm.h"

namespace {

static const size_t kCardLen = 80;
static const size_t kBlockLen = 2880;
static const size_t kCardsPerBlock = kBlockLen / kCardLen;
static const int kMaxHdus = 4096;
static const int kMaxHeaderBlocks = 4096;

struct FitsHdu {
  int index;
  std::string xtension; /* "PRIMARY", "IMAGE", "BINTABLE", "TABLE", ... */
  int bitpix;
  bool has_bitpix;
  int naxis;
  std::vector<uint64_t> naxis_dims;
  uint64_t pcount;
  uint64_t gcount;
  uint64_t data_bytes;
  std::string object;
  std::string date_obs;
  std::string instrume;
  std::string telescop;
  std::string filter;
  std::string extname;
  bool has_exptime;
  double exptime;
  std::string hint_cls;
  FitsHdu()
      : index(0), bitpix(0), has_bitpix(false), naxis(0), pcount(0), gcount(1),
        data_bytes(0), has_exptime(false), exptime(0.0) {}
};

struct FitsFileRec {
  std::string path;
  uint64_t size;
  int gzip; /* 1=true, 0=false, -1=null (LIST) */
  bool truncated;
  bool gz_header_only;
  std::vector<FitsHdu> hdus;
  FitsFileRec()
      : size(0), gzip(-1), truncated(false), gz_header_only(false) {}
};

struct FitsState {
  std::string out_path;
  bool out_disabled;
  bool gz_all;
  uint64_t max_gz_bytes;
  bool dry_run;
  bool pre_add_seen;
  bool is_list_mode;
  uint64_t expected_entries;
  uint64_t seen_entries;
  uint64_t non_fits_skipped;
  uint64_t total_hdus;
  uint64_t gz_files;
  std::vector<FitsFileRec> records;

  FitsState()
      : out_disabled(false), gz_all(false),
        max_gz_bytes(256ULL * 1024ULL * 1024ULL), dry_run(false),
        pre_add_seen(false), is_list_mode(false), expected_entries(0),
        seen_entries(0), non_fits_skipped(0), total_hdus(0), gz_files(0) {}

  void reset_run() {
    pre_add_seen = false;
    is_list_mode = false;
    expected_entries = 0;
    seen_entries = 0;
    non_fits_skipped = 0;
    total_hdus = 0;
    gz_files = 0;
    records.clear();
  }
};

/* Heap-allocated per-instance state (no __cxa_atexit destructor). */
static std::map<void *, FitsState> *g_states = NULL;

static std::map<void *, FitsState> &states() {
  if (!g_states)
    g_states = new std::map<void *, FitsState>();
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

static bool is_fits_ext(const char *path) {
  if (!path)
    return false;
  std::string lp = lower_ascii(path);
  return ends_with(lp, ".fits") || ends_with(lp, ".fit") ||
         ends_with(lp, ".fts") || ends_with(lp, ".fits.gz") ||
         ends_with(lp, ".fit.gz") || ends_with(lp, ".fts.gz") ||
         ends_with(lp, ".fz");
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

static bool parse_params(const char *params, FitsState &st) {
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
      else if (lt == "gz_all" || lt == "gz-all")
        st.gz_all = true;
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
    } else if (k == "gz_all" || k == "gz-all") {
      if (!parse_strict_bool(v, st.gz_all))
        return false;
    } else if (k == "max_gz_mb") {
      char *end = NULL;
      unsigned long long mb = strtoull(v.c_str(), &end, 10);
      if (!end || *end != '\0' || mb == 0 || mb > 65536ULL)
        return false;
      st.max_gz_bytes = (uint64_t)mb * 1024ULL * 1024ULL;
    } else if (k == "dry_run" || k == "dry-run" || k == "dry") {
      if (!parse_strict_bool(v, st.dry_run))
        return false;
    } else {
      return false;
    }
  }
  return true;
}

/* Parse FITS card value (offset 10..79), honoring quoted strings with ''
 * escapes and '/' inline comments outside quotes. */
static std::string parse_fits_value(const char card[80]) {
  size_t i = 10;
  while (i < kCardLen && card[i] == ' ')
    i++;
  if (i >= kCardLen)
    return "";
  if (card[i] == '\'') {
    std::string out;
    i++;
    while (i < kCardLen) {
      if (card[i] == '\'') {
        if (i + 1 < kCardLen && card[i + 1] == '\'') {
          out.push_back('\'');
          i += 2;
          continue;
        }
        break;
      }
      out.push_back(card[i++]);
    }
    while (!out.empty() && out[out.size() - 1] == ' ')
      out.erase(out.size() - 1, 1);
    return out;
  }
  size_t end = i;
  while (end < kCardLen && card[end] != '/')
    end++;
  std::string out(card + i, end - i);
  trim_inplace(out);
  return out;
}

static bool parse_i64(const std::string &s, int64_t &out) {
  if (s.empty())
    return false;
  char *end = NULL;
  long long v = strtoll(s.c_str(), &end, 10);
  if (!end || *end != '\0')
    return false;
  out = (int64_t)v;
  return true;
}

static bool parse_f64(const std::string &s, double &out) {
  if (s.empty())
    return false;
  std::string t = s;
  for (size_t i = 0; i < t.size(); i++) {
    if (t[i] == 'D' || t[i] == 'd')
      t[i] = 'E';
  }
  char *end = NULL;
  double v = strtod(t.c_str(), &end);
  if (!end || *end != '\0' || !isfinite(v))
    return false;
  out = v;
  return true;
}

static uint64_t compute_hdu_data_bytes(const FitsHdu &hdu, bool &overflow) {
  overflow = false;
  if (!hdu.has_bitpix || hdu.naxis <= 0)
    return 0;
  int abs_bp = hdu.bitpix < 0 ? -hdu.bitpix : hdu.bitpix;
  if (abs_bp != 8 && abs_bp != 16 && abs_bp != 32 && abs_bp != 64)
    return 0;
  uint64_t bpe = (uint64_t)(abs_bp / 8);

  uint64_t prod = 1;
  for (size_t i = 0; i < hdu.naxis_dims.size(); i++) {
    uint64_t d = hdu.naxis_dims[i];
    if (d == 0) {
      prod = 0;
      break;
    }
    if (prod > UINT64_MAX / d) {
      overflow = true;
      return 0;
    }
    prod *= d;
  }
  if (hdu.pcount > UINT64_MAX - prod) {
    overflow = true;
    return 0;
  }
  uint64_t elems = prod + hdu.pcount;
  uint64_t gc = hdu.gcount > 0 ? hdu.gcount : 1;
  if (elems > 0 && gc > UINT64_MAX / elems) {
    overflow = true;
    return 0;
  }
  uint64_t total_el = elems * gc;
  if (total_el > 0 && bpe > UINT64_MAX / total_el) {
    overflow = true;
    return 0;
  }
  return total_el * bpe;
}

static std::string classify_hdu_hint(const FitsHdu &hdu) {
  if (hdu.data_bytes == 0)
    return "none (header only)";
  if (hdu.xtension == "BINTABLE" || hdu.xtension == "TABLE")
    return "lzma / zstd (table)";
  if (hdu.naxis == 2 && (hdu.bitpix == 8 || hdu.bitpix == 16))
    return "raw16 (cls-raw16)";
  if (hdu.bitpix == -32 || hdu.bitpix == -64)
    return "bitshuffle / pco (float raster)";
  return "lzma / bitshuffle";
}

static bool inspect_fits(const char *disk_path, const char *rel_path,
                         uint64_t size, bool gz_all, uint64_t max_gz_bytes,
                         FitsFileRec &rec) {
  fpm_gz::GzStream gs;
  if (!gs.open(disk_path))
    return false;

  unsigned char blk[kBlockLen];
  if (!gs.read_exact(blk, kCardLen))
    return false;
  if (memcmp(blk, "SIMPLE  =", 9) != 0)
    return false;

  /* Read remainder of first 2880-byte block */
  if (!gs.read_exact(blk + kCardLen, kBlockLen - kCardLen))
    return false;

  rec = FitsFileRec();
  rec.path = rel_path ? rel_path : "";
  rec.size = size;
  rec.gzip = gs.is_gzip() ? 1 : 0;

  for (int hidx = 0; hidx < kMaxHdus; hidx++) {
    FitsHdu hdu;
    hdu.index = hidx;
    if (hidx == 0)
      hdu.xtension = "PRIMARY";
    else {
      if (!gs.read_exact(blk, kBlockLen))
        break; /* clean EOF after previous HDU */
      if (memcmp(blk, "XTENSION=", 9) != 0) {
        rec.truncated = true;
        break;
      }
    }

    bool saw_end = false;
    for (int b = 0; b < kMaxHeaderBlocks && !saw_end; b++) {
      if (b > 0) {
        if (!gs.read_exact(blk, kBlockLen)) {
          rec.truncated = true;
          break;
        }
      }
      for (size_t c = 0; c < kCardsPerBlock; c++) {
        const char *card = (const char *)(blk + c * kCardLen);
        if (memcmp(card, "END     ", 8) == 0) {
          saw_end = true;
          break;
        }
        if (card[8] != '=' || card[9] != ' ')
          continue;
        std::string key(card, 8);
        trim_inplace(key);
        if (key == "XTENSION") {
          hdu.xtension = parse_fits_value(card);
        } else if (key == "BITPIX") {
          int64_t v = 0;
          if (parse_i64(parse_fits_value(card), v)) {
            hdu.bitpix = (int)v;
            hdu.has_bitpix = true;
          }
        } else if (key == "NAXIS") {
          int64_t v = 0;
          if (parse_i64(parse_fits_value(card), v) && v >= 0 && v <= 999) {
            hdu.naxis = (int)v;
            hdu.naxis_dims.assign((size_t)v, 0);
          }
        } else if (key.size() > 5 && memcmp(key.data(), "NAXIS", 5) == 0) {
          int64_t idx = 0, v = 0;
          if (parse_i64(key.substr(5), idx) && idx >= 1 &&
              idx <= (int64_t)hdu.naxis_dims.size() &&
              parse_i64(parse_fits_value(card), v) && v >= 0) {
            hdu.naxis_dims[(size_t)(idx - 1)] = (uint64_t)v;
          }
        } else if (key == "PCOUNT") {
          int64_t v = 0;
          if (parse_i64(parse_fits_value(card), v) && v >= 0)
            hdu.pcount = (uint64_t)v;
        } else if (key == "GCOUNT") {
          int64_t v = 0;
          if (parse_i64(parse_fits_value(card), v) && v >= 1)
            hdu.gcount = (uint64_t)v;
        } else if (key == "OBJECT") {
          hdu.object = parse_fits_value(card);
        } else if (key == "DATE-OBS") {
          hdu.date_obs = parse_fits_value(card);
        } else if (key == "INSTRUME") {
          hdu.instrume = parse_fits_value(card);
        } else if (key == "TELESCOP") {
          hdu.telescop = parse_fits_value(card);
        } else if (key == "FILTER") {
          hdu.filter = parse_fits_value(card);
        } else if (key == "EXTNAME") {
          hdu.extname = parse_fits_value(card);
        } else if (key == "EXPTIME") {
          double v = 0.0;
          if (parse_f64(parse_fits_value(card), v)) {
            hdu.exptime = v;
            hdu.has_exptime = true;
          }
        }
      }
    }

    if (!saw_end) {
      rec.truncated = true;
      hdu.hint_cls = classify_hdu_hint(hdu);
      rec.hdus.push_back(hdu);
      break;
    }

    bool overflow = false;
    hdu.data_bytes = compute_hdu_data_bytes(hdu, overflow);
    hdu.hint_cls = classify_hdu_hint(hdu);
    rec.hdus.push_back(hdu);

    if (overflow) {
      rec.truncated = true;
      break;
    }
    if (gs.is_gzip() && !gz_all) {
      rec.gz_header_only = true;
      break;
    }

    uint64_t padded =
        (hdu.data_bytes == 0)
            ? 0
            : (((hdu.data_bytes + kBlockLen - 1) / kBlockLen) * kBlockLen);
    if (gs.is_gzip() && gs.bytes_out() + padded > max_gz_bytes) {
      rec.gz_header_only = true;
      break;
    }
    if (!gs.skip(padded)) {
      if (padded > 0)
        rec.truncated = true;
      break;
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

static std::string resolve_out_path(const FitsState &st, FPM_CALLBACK cb,
                                    void *inst) {
  if (st.out_disabled)
    return "";
  if (!st.out_path.empty())
    return st.out_path;
  char buf[4096];
  strncpy(buf, ".fitscat.jsonl", sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';
  int n = cb(inst, FPM_CB_GET_SIDECAR_PATH, buf, (int64_t)sizeof(buf));
  if (n > 0 && buf[0] != '\0')
    return std::string(buf);
  return "";
}

static void emit_report(const FitsState &st, FPM_CALLBACK cb, void *inst) {
  char msg[256];
  snprintf(msg, sizeof(msg),
           "fits: %llu FITS file(s) (%llu HDU(s), %llu gzipped), %llu non-FITS skipped",
           (unsigned long long)st.records.size(),
           (unsigned long long)st.total_hdus, (unsigned long long)st.gz_files,
           (unsigned long long)st.non_fits_skipped);
  cb(inst, FPM_CB_LOG, msg, FPM_LOG_INFO);

  std::string out = resolve_out_path(st, cb, inst);
  if (out.empty())
    return;
  FILE *fp = open_utf8(out.c_str(), "wb");
  if (!fp) {
    char err[512];
    snprintf(err, sizeof(err), "fits: cannot write sidecar '%s'", out.c_str());
    cb(inst, FPM_CB_LOG, err, FPM_LOG_ERROR);
    return;
  }

  for (size_t i = 0; i < st.records.size(); i++) {
    const FitsFileRec &r = st.records[i];
    fputs("{\"record\":\"fits\",\"path\":", fp);
    write_json_str(fp, r.path.c_str());
    fprintf(fp, ",\"size\":%llu,\"gzip\":", (unsigned long long)r.size);
    if (r.gzip < 0)
      fputs("null", fp);
    else
      fputs(r.gzip ? "true" : "false", fp);
    fprintf(fp, ",\"gz_header_only\":%s,\"truncated\":%s,\"hdus\":[",
            r.gz_header_only ? "true" : "false",
            r.truncated ? "true" : "false");
    for (size_t j = 0; j < r.hdus.size(); j++) {
      const FitsHdu &h = r.hdus[j];
      if (j > 0)
        fputc(',', fp);
      fprintf(fp, "{\"index\":%d,\"xtension\":", h.index);
      write_json_str(fp, h.xtension.c_str());
      if (h.has_bitpix)
        fprintf(fp, ",\"bitpix\":%d", h.bitpix);
      else
        fputs(",\"bitpix\":null", fp);
      fprintf(fp, ",\"naxis\":%d,\"dims\":[", h.naxis);
      for (size_t d = 0; d < h.naxis_dims.size(); d++) {
        if (d > 0)
          fputc(',', fp);
        fprintf(fp, "%llu", (unsigned long long)h.naxis_dims[d]);
      }
      fprintf(fp, "],\"data_bytes\":%llu,\"object\":",
              (unsigned long long)h.data_bytes);
      write_json_str(fp, h.object.c_str());
      fputs(",\"date_obs\":", fp);
      write_json_str(fp, h.date_obs.c_str());
      fputs(",\"instrume\":", fp);
      write_json_str(fp, h.instrume.c_str());
      fputs(",\"telescop\":", fp);
      write_json_str(fp, h.telescop.c_str());
      if (h.has_exptime)
        fprintf(fp, ",\"exptime\":%.6g", h.exptime);
      else
        fputs(",\"exptime\":null", fp);
      fputs(",\"filter\":", fp);
      write_json_str(fp, h.filter.c_str());
      fputs(",\"extname\":", fp);
      write_json_str(fp, h.extname.c_str());
      fputs(",\"hint_cls\":", fp);
      write_json_str(fp, h.hint_cls.c_str());
      fputc('}', fp);
    }
    fputs("]}\n", fp);
  }
  fprintf(fp,
          "{\"record\":\"summary\",\"fits_files\":%llu,\"total_hdus\":%llu,"
          "\"gz_files\":%llu,\"non_fits_skipped\":%llu,\"list_mode\":%s}\n",
          (unsigned long long)st.records.size(),
          (unsigned long long)st.total_hdus, (unsigned long long)st.gz_files,
          (unsigned long long)st.non_fits_skipped,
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
    FitsState &st = states()[instance];
    st = FitsState();
    callback(instance, FPM_CB_SET_ID, (void *)"fits", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"FITS/FITS.GZ header & HDU cataloger (zero pixel loading)",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=fits[:opt1,opt2,...]\n  out=<path>          JSONL catalog path (default: <archive>.fitscat.jsonl)\n  gz_all=0|1          Scan full .fits.gz streams for all HDUs\n  max_gz_mb=<n>       Decompression cap for .fits.gz\n  dry_run=0|1         Stop cleanly before writing archive (alias: dry)", 0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK | FPM_CAP_PRE_ADD);
    char params[1024];
    params[0] = '\0';
    int n = callback(instance, FPM_CB_GET_PARAMSTR, params,
                     (int64_t)sizeof(params));
    if (n > 0 && !parse_params(params, st)) {
      callback(instance, FPM_CB_LOG,
               (void *)"invalid option (expected out=<path|none>, gz_all=0|1, "
                       "max_gz_mb=N, dry_run=0|1)",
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
    FitsState &st = states()[instance];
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
    FitsState &st = states()[instance];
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
        if (is_fits_ext(e->rel_path)) {
          FitsFileRec rec;
          rec.path = e->rel_path ? e->rel_path : "";
          rec.size = e->size;
          rec.gzip = -1;
          st.records.push_back(rec);
        } else {
          st.non_fits_skipped++;
        }
      } else if (e->disk_path && e->disk_path[0] != '\0' && e->size >= 80) {
        FitsFileRec rec;
        if (inspect_fits(e->disk_path, e->rel_path, e->size, st.gz_all,
                         st.max_gz_bytes, rec)) {
          if (rec.gzip == 1)
            st.gz_files++;
          st.total_hdus += (uint64_t)rec.hdus.size();
          st.records.push_back(rec);
        } else {
          st.non_fits_skipped++;
        }
      } else {
        st.non_fits_skipped++;
      }
    }

    if (e->stage == FPM_STAGE_PRE_ADD && st.dry_run &&
        st.expected_entries > 0 && st.seen_entries >= st.expected_entries) {
      return FPM_ACTION_STOP;
    }
    return FPM_ACTION_ALLOW;
  }

  case FPM_ARCHIVE_END: {
    FitsState &st = states()[instance];
    if (st.seen_entries > 0)
      emit_report(st, callback, instance);
    st.reset_run();
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}

