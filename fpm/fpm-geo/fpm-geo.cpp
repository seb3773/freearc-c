/*
 * fpm-geo - FreeArc Plugin Module (FPM) for TIFF / BigTIFF / GeoTIFF cataloging
 *
 * Internal zero-dependency parser (no libtiff / libgeotiff / GDAL). Reads only
 * IFDs and metadata tag payloads via fseeko/_fseeki64; never loads pixel strips
 * or tiles. Supports both classic TIFF (v42, II/MM) and BigTIFF (v43, II/MM,
 * 64-bit offsets/counts).
 *
 * Extracts per IFD:
 *   width, height, bands (SamplesPerPixel), bits (BitsPerSample),
 *   sample_format, compression (id + name), photometric, planar_config,
 *   tiled, tile_width, tile_height, rows_per_strip, strip_count, overview,
 *   geokeys (34735/34736/34737: model_type, raster_type, gt_citation,
 *   geog_epsg, geog_citation, proj_epsg, pcs_citation, vert_epsg, key_count),
 *   bbox + bbox_source (ModelTiepoint 33922 + ModelPixelScale 33550 or
 *   ModelTransformation 34264), nodata (GDAL_NODATA 42113), hint_cls.
 *
 * Plain TIFF files without GeoKeys are still cataloged (dims/bands/bits/codec).
 * cls-raw16 remains the codec for eligible uncompressed classic TIFF rasters.
 *
 * Output: .geocat.jsonl (one {"record":"geo",...} per TIFF file + summary).
 *
 * Options (passed via --fpm=geo:<opt1>,<opt2>...):
 *   out=<path>|none|-   Output JSONL path (default: <archive>.geocat.jsonl,
 *                       honoring --checksum-stem)
 *   max_ifds=<N>        Max IFDs walked per file (default: 64, range: 1..4096)
 *   dry_run=0|1         Analyze before archiving and stop cleanly (rc=0)
 */
#include <ctype.h>
#include <math.h>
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
#include <windows.h>
#endif

#include "../fpm.h"

namespace {

static const uint64_t kMaxEntriesPerIfd = 4096;
static const uint64_t kMaxTagPayloadBytes = 1024ULL * 1024ULL;
static const uint64_t kMaxRetainedBytesPerFile = 2ULL * 1024ULL * 1024ULL;
static const uint64_t kMaxRetainedBytesTotal = 64ULL * 1024ULL * 1024ULL;
static const uint32_t kDefaultMaxIfds = 64;
static const uint32_t kHardMaxIfds = 4096;

/* TIFF / BigTIFF field types */
static const uint16_t kTypeByte = 1;
static const uint16_t kTypeAscii = 2;
static const uint16_t kTypeShort = 3;
static const uint16_t kTypeLong = 4;
static const uint16_t kTypeRational = 5;
static const uint16_t kTypeSByte = 6;
static const uint16_t kTypeUndefined = 7;
static const uint16_t kTypeSShort = 8;
static const uint16_t kTypeSLong = 9;
static const uint16_t kTypeSRational = 10;
static const uint16_t kTypeFloat = 11;
static const uint16_t kTypeDouble = 12;
static const uint16_t kTypeIfd = 13;
static const uint16_t kTypeLong8 = 16;
static const uint16_t kTypeSLong8 = 17;
static const uint16_t kTypeIfd8 = 18;

struct GeoKeysInfo {
  bool present;
  uint32_t key_count;
  bool has_model_type;
  uint16_t model_type;
  bool has_raster_type;
  uint16_t raster_type;
  bool has_geog_epsg;
  uint16_t geog_epsg;
  bool has_proj_epsg;
  uint16_t proj_epsg;
  bool has_vert_epsg;
  uint16_t vert_epsg;
  std::string gt_citation;
  std::string geog_citation;
  std::string pcs_citation;
  uint32_t double_param_count;
  std::vector<std::pair<uint16_t, double> > double_keys;

  GeoKeysInfo()
      : present(false), key_count(0), has_model_type(false), model_type(0),
        has_raster_type(false), raster_type(0), has_geog_epsg(false),
        geog_epsg(0), has_proj_epsg(false), proj_epsg(0), has_vert_epsg(false),
        vert_epsg(0), double_param_count(0) {}
};

struct IfdRec {
  uint32_t index;
  uint64_t offset;
  bool overview;
  uint64_t width;
  uint64_t height;
  uint32_t bands;
  std::vector<uint32_t> bits;
  std::vector<uint32_t> sample_formats;
  uint32_t compression;
  bool has_photometric;
  uint32_t photometric;
  uint32_t planar_config;
  bool tiled;
  uint64_t tile_width;
  uint64_t tile_height;
  uint64_t rows_per_strip;
  uint64_t strip_count;
  bool has_bbox;
  double bbox[4]; /* min_x, min_y, max_x, max_y */
  std::string bbox_source;
  bool has_nodata;
  std::string nodata;
  GeoKeysInfo geokeys;
  std::string hint_cls;

  IfdRec()
      : index(0), offset(0), overview(false), width(0), height(0), bands(1),
        compression(1), has_photometric(false), photometric(0),
        planar_config(1), tiled(false), tile_width(0), tile_height(0),
        rows_per_strip(0), strip_count(0), has_bbox(false),
        bbox_source("none"), has_nodata(false) {
    bbox[0] = bbox[1] = bbox[2] = bbox[3] = 0.0;
  }
};

struct GeoFileRec {
  std::string path;
  uint64_t size;
  int bigtiff;   /* 1=true, 0=false, -1=null (LIST) */
  int is_be;     /* 1=BE, 0=LE, -1=null (LIST) */
  int geotiff;   /* 1=true, 0=false, -1=null (LIST) */
  bool truncated;
  std::vector<IfdRec> ifds;

  GeoFileRec()
      : size(0), bigtiff(-1), is_be(-1), geotiff(-1), truncated(false) {}
};

struct GeoState {
  std::string out_path;
  bool out_disabled;
  uint32_t max_ifds;
  bool dry_run;
  bool pre_add_seen;
  bool is_list_mode;
  uint64_t expected_entries;
  uint64_t seen_entries;
  uint64_t non_tiff_skipped;
  uint64_t geotiff_files;
  uint64_t bigtiff_files;
  uint64_t total_ifds;
  uint64_t retained_bytes;
  bool retention_capped_logged;
  std::vector<GeoFileRec> records;

  GeoState()
      : out_disabled(false), max_ifds(kDefaultMaxIfds), dry_run(false),
        pre_add_seen(false), is_list_mode(false), expected_entries(0),
        seen_entries(0), non_tiff_skipped(0), geotiff_files(0),
        bigtiff_files(0), total_ifds(0), retained_bytes(0),
        retention_capped_logged(false) {}

  void reset_run() {
    pre_add_seen = false;
    is_list_mode = false;
    expected_entries = 0;
    seen_entries = 0;
    non_tiff_skipped = 0;
    geotiff_files = 0;
    bigtiff_files = 0;
    total_ifds = 0;
    retained_bytes = 0;
    retention_capped_logged = false;
    records.clear();
  }
};

/* Heap-allocated per-instance state (no __cxa_atexit destructor). */
static std::map<void *, GeoState> *g_states = NULL;

static std::map<void *, GeoState> &states() {
  if (!g_states)
    g_states = new std::map<void *, GeoState>();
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

static bool is_tiff_ext(const char *path) {
  if (!path)
    return false;
  std::string lp = lower_ascii(path);
  return ends_with(lp, ".tif") || ends_with(lp, ".tiff") ||
         ends_with(lp, ".geotiff") || ends_with(lp, ".gtiff") ||
         ends_with(lp, ".btf") || ends_with(lp, ".ovr");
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

static bool parse_params(const char *params, GeoState &st) {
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
    } else if (k == "max_ifds" || k == "max-ifds") {
      char *end = NULL;
      unsigned long long n = strtoull(v.c_str(), &end, 10);
      if (!end || *end != '\0' || n == 0 || n > kHardMaxIfds)
        return false;
      st.max_ifds = (uint32_t)n;
    } else if (k == "dry_run" || k == "dry-run" || k == "dry") {
      if (!parse_strict_bool(v, st.dry_run))
        return false;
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

static bool file_size64(FILE *fp, uint64_t &out) {
#ifdef _WIN32
  if (_fseeki64(fp, 0, SEEK_END) != 0)
    return false;
  __int64 end = _ftelli64(fp);
  if (end < 0)
    return false;
  out = (uint64_t)end;
  return _fseeki64(fp, 0, SEEK_SET) == 0;
#else
  if (fseeko(fp, 0, SEEK_END) != 0)
    return false;
  off_t end = ftello(fp);
  if (end < 0)
    return false;
  out = (uint64_t)end;
  return fseeko(fp, 0, SEEK_SET) == 0;
#endif
}

static bool read_at(FILE *fp, uint64_t fsz, uint64_t off, void *dst,
                    size_t len) {
  if (len == 0)
    return true;
  if (off > fsz || (uint64_t)len > fsz - off)
    return false;
  if (!seek64(fp, off))
    return false;
  return fread(dst, 1, len, fp) == len;
}

static uint16_t ld16(const uint8_t *p, bool be) {
  return be ? (uint16_t)(((uint16_t)p[0] << 8) | p[1])
            : (uint16_t)(((uint16_t)p[1] << 8) | p[0]);
}

static uint32_t ld32(const uint8_t *p, bool be) {
  return be ? (((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
               ((uint32_t)p[2] << 8) | p[3])
            : (((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) |
               ((uint32_t)p[1] << 8) | p[0]);
}

static uint64_t ld64(const uint8_t *p, bool be) {
  if (be) {
    return ((uint64_t)ld32(p, true) << 32) | ld32(p + 4, true);
  }
  return ((uint64_t)ld32(p + 4, false) << 32) | ld32(p, false);
}

static double ld_f64(const uint8_t *p, bool be) {
  uint64_t u = ld64(p, be);
  double d = 0.0;
  memcpy(&d, &u, sizeof(d));
  return d;
}

static size_t tiff_type_size(uint16_t type) {
  switch (type) {
  case kTypeByte:
  case kTypeAscii:
  case kTypeSByte:
  case kTypeUndefined:
    return 1;
  case kTypeShort:
  case kTypeSShort:
    return 2;
  case kTypeLong:
  case kTypeSLong:
  case kTypeFloat:
  case kTypeIfd:
    return 4;
  case kTypeRational:
  case kTypeSRational:
  case kTypeDouble:
  case kTypeLong8:
  case kTypeSLong8:
  case kTypeIfd8:
    return 8;
  default:
    return 0;
  }
}

struct TagEntry {
  uint16_t tag;
  uint16_t type;
  uint64_t count;
  uint8_t val_raw[8]; /* inline bytes (4 for classic, 8 for BigTIFF) */
};

static bool load_tag_bytes(FILE *fp, uint64_t fsz, bool bigtiff, bool be,
                           const TagEntry &e, std::vector<uint8_t> &out) {
  out.clear();
  size_t tsz = tiff_type_size(e.type);
  if (tsz == 0 || e.count == 0)
    return false;
  if (e.count > kMaxTagPayloadBytes / tsz)
    return false;
  size_t total = (size_t)(e.count * tsz);
  size_t inline_cap = bigtiff ? 8 : 4;
  if (total <= inline_cap) {
    out.assign(e.val_raw, e.val_raw + total);
    return true;
  }
  uint64_t off = bigtiff ? ld64(e.val_raw, be) : (uint64_t)ld32(e.val_raw, be);
  out.resize(total);
  return read_at(fp, fsz, off, &out[0], total);
}

static bool read_tag_u64s(FILE *fp, uint64_t fsz, bool bigtiff, bool be,
                          const TagEntry &e, std::vector<uint64_t> &out) {
  out.clear();
  std::vector<uint8_t> raw;
  if (!load_tag_bytes(fp, fsz, bigtiff, be, e, raw))
    return false;
  size_t tsz = tiff_type_size(e.type);
  if (tsz == 0 || raw.size() < e.count * tsz)
    return false;
  out.reserve((size_t)e.count);
  for (uint64_t i = 0; i < e.count; i++) {
    const uint8_t *p = &raw[(size_t)(i * tsz)];
    switch (e.type) {
    case kTypeByte:
      out.push_back((uint64_t)p[0]);
      break;
    case kTypeShort:
      out.push_back((uint64_t)ld16(p, be));
      break;
    case kTypeLong:
    case kTypeIfd:
      out.push_back((uint64_t)ld32(p, be));
      break;
    case kTypeLong8:
    case kTypeIfd8:
      out.push_back(ld64(p, be));
      break;
    default:
      return false;
    }
  }
  return true;
}

static bool read_tag_u64_first(FILE *fp, uint64_t fsz, bool bigtiff, bool be,
                               const TagEntry &e, uint64_t &out) {
  std::vector<uint64_t> vals;
  if (!read_tag_u64s(fp, fsz, bigtiff, be, e, vals) || vals.empty())
    return false;
  out = vals[0];
  return true;
}

static bool read_tag_doubles(FILE *fp, uint64_t fsz, bool bigtiff, bool be,
                             const TagEntry &e, std::vector<double> &out) {
  out.clear();
  if (e.type != kTypeDouble)
    return false;
  std::vector<uint8_t> raw;
  if (!load_tag_bytes(fp, fsz, bigtiff, be, e, raw))
    return false;
  out.reserve((size_t)e.count);
  for (uint64_t i = 0; i < e.count; i++) {
    double v = ld_f64(&raw[(size_t)(i * 8)], be);
    if (!isfinite(v))
      return false;
    out.push_back(v);
  }
  return true;
}

static bool read_tag_ascii(FILE *fp, uint64_t fsz, bool bigtiff, bool be,
                           const TagEntry &e, std::string &out) {
  out.clear();
  if (e.type != kTypeAscii && e.type != kTypeByte && e.type != kTypeUndefined)
    return false;
  std::vector<uint8_t> raw;
  if (!load_tag_bytes(fp, fsz, bigtiff, be, e, raw))
    return false;
  size_t len = raw.size();
  while (len > 0 && raw[len - 1] == '\0')
    len--;
  out.assign((const char *)raw.data(), len);
  trim_inplace(out);
  return true;
}

static const char *compression_name(uint32_t c) {
  switch (c) {
  case 1:
    return "none";
  case 2:
    return "ccitt_rle";
  case 3:
    return "ccitt_t4";
  case 4:
    return "ccitt_t6";
  case 5:
    return "lzw";
  case 6:
    return "jpeg_old";
  case 7:
    return "jpeg";
  case 8:
    return "deflate";
  case 32773:
    return "packbits";
  case 32946:
    return "deflate_pkzip";
  case 34712:
    return "jp2k";
  case 34887:
    return "lerc";
  case 50000:
    return "zstd";
  case 50001:
    return "webp";
  case 50002:
    return "jxl";
  default:
    return "other";
  }
}

static std::string extract_geo_ascii(const std::string &params, uint16_t count,
                                     uint16_t offset) {
  if (count == 0 || offset >= params.size())
    return "";
  size_t avail = params.size() - offset;
  size_t take = (size_t)count < avail ? (size_t)count : avail;
  std::string s = params.substr(offset, take);
  while (!s.empty() && (s[s.size() - 1] == '\0' || s[s.size() - 1] == '|'))
    s.erase(s.size() - 1, 1);
  trim_inplace(s);
  return s;
}

static void decode_geokeys(const std::vector<uint64_t> &dir,
                           const std::vector<double> &double_params,
                           const std::string &ascii_params, GeoKeysInfo &gk) {
  if (dir.size() < 4)
    return;
  uint64_t version = dir[0];
  uint64_t num_keys = dir[3];
  if (version != 1)
    return;
  gk.present = true;
  gk.double_param_count = (uint32_t)double_params.size();
  uint64_t max_keys = (uint64_t)((dir.size() - 4) / 4);
  if (num_keys > max_keys)
    num_keys = max_keys;
  gk.key_count = (uint32_t)num_keys;

  for (uint64_t i = 0; i < num_keys; i++) {
    size_t base = (size_t)(4 + i * 4);
    uint16_t key_id = (uint16_t)dir[base];
    uint16_t loc = (uint16_t)dir[base + 1];
    uint16_t count = (uint16_t)dir[base + 2];
    uint16_t val_off = (uint16_t)dir[base + 3];

    if (loc == 0 && count == 1) {
      switch (key_id) {
      case 1024:
        gk.has_model_type = true;
        gk.model_type = val_off;
        break;
      case 1025:
        gk.has_raster_type = true;
        gk.raster_type = val_off;
        break;
      case 2048:
        gk.has_geog_epsg = true;
        gk.geog_epsg = val_off;
        break;
      case 3072:
        gk.has_proj_epsg = true;
        gk.proj_epsg = val_off;
        break;
      case 4096:
        gk.has_vert_epsg = true;
        gk.vert_epsg = val_off;
        break;
      default:
        break;
      }
    } else if (loc == 34736 && count >= 1 &&
               (size_t)val_off < double_params.size()) {
      bool replaced = false;
      for (size_t dk = 0; dk < gk.double_keys.size(); dk++) {
        if (gk.double_keys[dk].first == key_id) {
          gk.double_keys[dk].second = double_params[val_off];
          replaced = true;
          break;
        }
      }
      if (!replaced) {
        gk.double_keys.push_back(
            std::make_pair(key_id, double_params[val_off]));
      }
    } else if (loc == 34737) {
      std::string s = extract_geo_ascii(ascii_params, count, val_off);
      if (key_id == 1026)
        gk.gt_citation = s;
      else if (key_id == 2049)
        gk.geog_citation = s;
      else if (key_id == 3073)
        gk.pcs_citation = s;
    }
  }
}

static void compute_bbox(const std::vector<double> &tiepoints,
                         const std::vector<double> &scales,
                         const std::vector<double> &transform, IfdRec &ifd) {
  if (ifd.width == 0 || ifd.height == 0)
    return;
  bool is_point = (ifd.geokeys.has_raster_type && ifd.geokeys.raster_type == 2);
  double max_i = is_point ? (double)(ifd.width - 1) : (double)ifd.width;
  double max_j = is_point ? (double)(ifd.height - 1) : (double)ifd.height;

  if (tiepoints.size() == 6 && scales.size() >= 2 && scales[0] != 0.0 &&
      scales[1] != 0.0) {
    double ti = tiepoints[0], tj = tiepoints[1];
    double tx = tiepoints[3], ty = tiepoints[4];
    double sx = scales[0], sy = scales[1];
    double x0 = tx + (0.0 - ti) * sx;
    double x1 = tx + (max_i - ti) * sx;
    double y0 = ty - (0.0 - tj) * sy;
    double y1 = ty - (max_j - tj) * sy;
    if (isfinite(x0) && isfinite(x1) && isfinite(y0) && isfinite(y1)) {
      ifd.bbox[0] = std::min(x0, x1);
      ifd.bbox[1] = std::min(y0, y1);
      ifd.bbox[2] = std::max(x0, x1);
      ifd.bbox[3] = std::max(y0, y1);
      ifd.has_bbox = true;
      ifd.bbox_source = "tiepoint+scale";
      return;
    }
  }

  if (transform.size() == 16) {
    double xs[4], ys[4];
    double ci[4] = {0.0, max_i, 0.0, max_i};
    double cj[4] = {0.0, 0.0, max_j, max_j};
    bool ok = true;
    for (int k = 0; k < 4; k++) {
      xs[k] = transform[0] * ci[k] + transform[1] * cj[k] + transform[3];
      ys[k] = transform[4] * ci[k] + transform[5] * cj[k] + transform[7];
      if (!isfinite(xs[k]) || !isfinite(ys[k])) {
        ok = false;
        break;
      }
    }
    if (ok) {
      ifd.bbox[0] = std::min(std::min(xs[0], xs[1]), std::min(xs[2], xs[3]));
      ifd.bbox[1] = std::min(std::min(ys[0], ys[1]), std::min(ys[2], ys[3]));
      ifd.bbox[2] = std::max(std::max(xs[0], xs[1]), std::max(xs[2], xs[3]));
      ifd.bbox[3] = std::max(std::max(ys[0], ys[1]), std::max(ys[2], ys[3]));
      ifd.has_bbox = true;
      ifd.bbox_source = "transform";
      return;
    }
  }

  if (tiepoints.size() >= 12 && (tiepoints.size() % 6) == 0) {
    ifd.bbox_source = "multi_tiepoint";
  }
}

static std::string classify_ifd_hint(const IfdRec &ifd, bool bigtiff) {
  if (ifd.width == 0 || ifd.height == 0)
    return "none (empty)";
  if (ifd.compression != 1)
    return std::string("already compressed (") +
           compression_name(ifd.compression) + ")";

  uint32_t fmt = ifd.sample_formats.empty() ? 1 : ifd.sample_formats[0];
  bool uniform_fmt = true;
  for (size_t i = 1; i < ifd.sample_formats.size(); i++) {
    if (ifd.sample_formats[i] != fmt) {
      uniform_fmt = false;
      break;
    }
  }
  uint32_t b0 = ifd.bits.empty() ? 0 : ifd.bits[0];
  bool uniform_bits = !ifd.bits.empty();
  for (size_t i = 1; i < ifd.bits.size(); i++) {
    if (ifd.bits[i] != b0) {
      uniform_bits = false;
      break;
    }
  }

  if (uniform_fmt && fmt == 3)
    return "bitshuffle / pco (float raster)";
  if (bigtiff)
    return "bitshuffle / zstd (BigTIFF; cls-raw16 supports classic TIFF only)";
  if (!ifd.tiled && ifd.strip_count == 1 && uniform_bits &&
      (b0 == 8 || b0 == 16) && (ifd.bands == 1 || ifd.bands == 3) &&
      uniform_fmt && (fmt == 1 || fmt == 2) && ifd.planar_config == 1) {
    return "raw16 (cls-raw16)";
  }
  if (uniform_bits && (b0 == 8 || b0 == 16) &&
      (ifd.tiled || ifd.strip_count > 1)) {
    return "bitshuffle / zstd (multi-strip or tiled TIFF; cls-raw16 wants single strip)";
  }
  return "lzma / zstd";
}

static uint64_t estimate_ifd_bytes(const IfdRec &d) {
  uint64_t n = sizeof(IfdRec);
  n += (uint64_t)d.bits.capacity() * sizeof(uint32_t);
  n += (uint64_t)d.sample_formats.capacity() * sizeof(uint32_t);
  n += (uint64_t)d.bbox_source.size();
  n += (uint64_t)d.nodata.size();
  n += (uint64_t)d.geokeys.gt_citation.size();
  n += (uint64_t)d.geokeys.geog_citation.size();
  n += (uint64_t)d.geokeys.pcs_citation.size();
  n += (uint64_t)d.geokeys.double_keys.capacity() *
       sizeof(std::pair<uint16_t, double>);
  n += (uint64_t)d.hint_cls.size();
  return n;
}

static uint64_t estimate_rec_bytes(const GeoFileRec &r) {
  uint64_t n = sizeof(GeoFileRec) + (uint64_t)r.path.size();
  for (size_t i = 0; i < r.ifds.size(); i++)
    n += estimate_ifd_bytes(r.ifds[i]);
  return n;
}

static bool inspect_tiff(const char *disk_path, const char *rel_path,
                         uint64_t reported_size, uint32_t max_ifds,
                         uint64_t max_retain_bytes, GeoFileRec &rec,
                         uint64_t &retained_out) {
  retained_out = 0;
  if (max_ifds > kHardMaxIfds)
    max_ifds = kHardMaxIfds;
  FILE *fp = open_utf8(disk_path, "rb");
  if (!fp)
    return false;

  uint64_t fsz = 0;
  if (!file_size64(fp, fsz) || fsz < 8) {
    fclose(fp);
    return false;
  }

  uint8_t hdr[16];
  if (!read_at(fp, fsz, 0, hdr, 8)) {
    fclose(fp);
    return false;
  }

  bool be = false;
  if (hdr[0] == 'I' && hdr[1] == 'I')
    be = false;
  else if (hdr[0] == 'M' && hdr[1] == 'M')
    be = true;
  else {
    fclose(fp);
    return false;
  }

  uint16_t version = ld16(hdr + 2, be);
  bool bigtiff = false;
  uint64_t ifd_off = 0;
  if (version == 42) {
    bigtiff = false;
    ifd_off = (uint64_t)ld32(hdr + 4, be);
  } else if (version == 43) {
    bigtiff = true;
    if (fsz < 16 || !read_at(fp, fsz, 4, hdr + 4, 12)) {
      fclose(fp);
      return false;
    }
    uint16_t off_sz = ld16(hdr + 4, be);
    uint16_t reserved = ld16(hdr + 6, be);
    if (off_sz != 8 || reserved != 0) {
      fclose(fp);
      return false;
    }
    ifd_off = ld64(hdr + 8, be);
  } else {
    fclose(fp);
    return false;
  }

  rec = GeoFileRec();
  rec.path = rel_path ? rel_path : "";
  rec.size = reported_size > 0 ? reported_size : fsz;
  rec.bigtiff = bigtiff ? 1 : 0;
  rec.is_be = be ? 1 : 0;
  rec.geotiff = 0;

  std::set<uint64_t> visited;
  size_t entry_sz = bigtiff ? 20 : 12;
  uint64_t file_retained = sizeof(GeoFileRec) + (uint64_t)rec.path.size();
  uint64_t cap = kMaxRetainedBytesPerFile;
  if (max_retain_bytes < cap)
    cap = max_retain_bytes;

  for (uint32_t idx = 0; ifd_off != 0 && idx < max_ifds; idx++) {
    if (visited.count(ifd_off) != 0) {
      rec.truncated = true;
      break;
    }
    visited.insert(ifd_off);

    uint64_t entry_count = 0;
    uint64_t entries_off = 0;
    if (bigtiff) {
      uint8_t cb[8];
      if (!read_at(fp, fsz, ifd_off, cb, 8)) {
        rec.truncated = true;
        break;
      }
      entry_count = ld64(cb, be);
      entries_off = ifd_off + 8;
    } else {
      uint8_t cb[2];
      if (!read_at(fp, fsz, ifd_off, cb, 2)) {
        rec.truncated = true;
        break;
      }
      entry_count = (uint64_t)ld16(cb, be);
      entries_off = ifd_off + 2;
    }

    if (entry_count > kMaxEntriesPerIfd) {
      rec.truncated = true;
      break;
    }
    uint64_t table_bytes = entry_count * entry_sz;
    uint64_t next_ptr_off = entries_off + table_bytes;
    uint64_t next_ptr_sz = bigtiff ? 8 : 4;
    if (entries_off > fsz || table_bytes > fsz - entries_off ||
        next_ptr_off > fsz || next_ptr_sz > fsz - next_ptr_off) {
      rec.truncated = true;
      break;
    }

    std::vector<uint8_t> table((size_t)table_bytes);
    if (table_bytes > 0 && !read_at(fp, fsz, entries_off, &table[0],
                                    (size_t)table_bytes)) {
      rec.truncated = true;
      break;
    }

    IfdRec ifd;
    ifd.index = idx;
    ifd.offset = ifd_off;

    std::vector<uint64_t> geokey_dir;
    std::vector<double> geo_doubles;
    std::string geo_ascii;
    std::vector<double> tiepoints;
    std::vector<double> scales;
    std::vector<double> transform;

    for (uint64_t i = 0; i < entry_count; i++) {
      const uint8_t *raw = &table[(size_t)(i * entry_sz)];
      TagEntry e;
      memset(&e, 0, sizeof(e));
      e.tag = ld16(raw, be);
      e.type = ld16(raw + 2, be);
      if (bigtiff) {
        e.count = ld64(raw + 4, be);
        memcpy(e.val_raw, raw + 12, 8);
      } else {
        e.count = (uint64_t)ld32(raw + 4, be);
        memcpy(e.val_raw, raw + 8, 4);
      }

      uint64_t u = 0;
      switch (e.tag) {
      case 254: /* NewSubfileType */
        if (read_tag_u64_first(fp, fsz, bigtiff, be, e, u))
          ifd.overview = (u & 1ULL) != 0;
        break;
      case 256: /* ImageWidth */
        if (read_tag_u64_first(fp, fsz, bigtiff, be, e, u))
          ifd.width = u;
        break;
      case 257: /* ImageLength */
        if (read_tag_u64_first(fp, fsz, bigtiff, be, e, u))
          ifd.height = u;
        break;
      case 258: { /* BitsPerSample */
        std::vector<uint64_t> vals;
        if (read_tag_u64s(fp, fsz, bigtiff, be, e, vals)) {
          ifd.bits.clear();
          for (size_t k = 0; k < vals.size(); k++)
            ifd.bits.push_back((uint32_t)vals[k]);
        }
        break;
      }
      case 259: /* Compression */
        if (read_tag_u64_first(fp, fsz, bigtiff, be, e, u))
          ifd.compression = (uint32_t)u;
        break;
      case 262: /* PhotometricInterpretation */
        if (read_tag_u64_first(fp, fsz, bigtiff, be, e, u)) {
          ifd.has_photometric = true;
          ifd.photometric = (uint32_t)u;
        }
        break;
      case 273: /* StripOffsets (count only; never reads pixel strips) */
        ifd.strip_count = e.count;
        break;
      case 277: /* SamplesPerPixel */
        if (read_tag_u64_first(fp, fsz, bigtiff, be, e, u) && u > 0)
          ifd.bands = (uint32_t)u;
        break;
      case 278: /* RowsPerStrip */
        if (read_tag_u64_first(fp, fsz, bigtiff, be, e, u))
          ifd.rows_per_strip = u;
        break;
      case 284: /* PlanarConfiguration */
        if (read_tag_u64_first(fp, fsz, bigtiff, be, e, u))
          ifd.planar_config = (uint32_t)u;
        break;
      case 322: /* TileWidth */
        if (read_tag_u64_first(fp, fsz, bigtiff, be, e, u) && u > 0) {
          ifd.tiled = true;
          ifd.tile_width = u;
        }
        break;
      case 323: /* TileLength */
        if (read_tag_u64_first(fp, fsz, bigtiff, be, e, u) && u > 0) {
          ifd.tiled = true;
          ifd.tile_height = u;
        }
        break;
      case 339: { /* SampleFormat */
        std::vector<uint64_t> vals;
        if (read_tag_u64s(fp, fsz, bigtiff, be, e, vals)) {
          ifd.sample_formats.clear();
          for (size_t k = 0; k < vals.size(); k++)
            ifd.sample_formats.push_back((uint32_t)vals[k]);
        }
        break;
      }
      case 33550: /* ModelPixelScaleTag */
        read_tag_doubles(fp, fsz, bigtiff, be, e, scales);
        break;
      case 33922: /* ModelTiepointTag */
        read_tag_doubles(fp, fsz, bigtiff, be, e, tiepoints);
        break;
      case 34264: /* ModelTransformationTag */
        read_tag_doubles(fp, fsz, bigtiff, be, e, transform);
        break;
      case 34735: /* GeoKeyDirectoryTag */
        read_tag_u64s(fp, fsz, bigtiff, be, e, geokey_dir);
        break;
      case 34736: /* GeoDoubleParamsTag */
        read_tag_doubles(fp, fsz, bigtiff, be, e, geo_doubles);
        break;
      case 34737: /* GeoAsciiParamsTag */
        read_tag_ascii(fp, fsz, bigtiff, be, e, geo_ascii);
        break;
      case 42113: /* GDAL_NODATA */
        if (read_tag_ascii(fp, fsz, bigtiff, be, e, ifd.nodata))
          ifd.has_nodata = true;
        break;
      default:
        break;
      }
    }

    if (!geokey_dir.empty()) {
      decode_geokeys(geokey_dir, geo_doubles, geo_ascii, ifd.geokeys);
      if (ifd.geokeys.present)
        rec.geotiff = 1;
    }
    compute_bbox(tiepoints, scales, transform, ifd);
    ifd.hint_cls = classify_ifd_hint(ifd, bigtiff);
    uint64_t ifd_bytes = estimate_ifd_bytes(ifd);
    if (file_retained > cap || ifd_bytes > cap - file_retained) {
      rec.truncated = true;
      break;
    }
    file_retained += ifd_bytes;
    rec.ifds.push_back(ifd);

    uint8_t nb[8];
    if (!read_at(fp, fsz, next_ptr_off, nb, (size_t)next_ptr_sz)) {
      rec.truncated = true;
      break;
    }
    ifd_off = bigtiff ? ld64(nb, be) : (uint64_t)ld32(nb, be);
  }

  fclose(fp);
  retained_out = estimate_rec_bytes(rec);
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

static std::string resolve_out_path(const GeoState &st, FPM_CALLBACK cb,
                                    void *inst) {
  if (st.out_disabled)
    return "";
  if (!st.out_path.empty())
    return st.out_path;
  char buf[4096];
  strncpy(buf, ".geocat.jsonl", sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';
  int n = cb(inst, FPM_CB_GET_SIDECAR_PATH, buf, (int64_t)sizeof(buf));
  if (n > 0 && buf[0] != '\0')
    return std::string(buf);
  return "";
}

static void emit_report(const GeoState &st, FPM_CALLBACK cb, void *inst) {
  char msg[256];
  snprintf(msg, sizeof(msg),
           "geo: %llu TIFF file(s) (%llu GeoTIFF, %llu BigTIFF, %llu IFD(s)), "
           "%llu non-TIFF skipped",
           (unsigned long long)st.records.size(),
           (unsigned long long)st.geotiff_files,
           (unsigned long long)st.bigtiff_files,
           (unsigned long long)st.total_ifds,
           (unsigned long long)st.non_tiff_skipped);
  cb(inst, FPM_CB_LOG, msg, FPM_LOG_INFO);

  std::string out = resolve_out_path(st, cb, inst);
  if (out.empty())
    return;
  FILE *fp = open_utf8(out.c_str(), "wb");
  if (!fp) {
    char err[512];
    snprintf(err, sizeof(err), "geo: cannot write sidecar '%s'", out.c_str());
    cb(inst, FPM_CB_LOG, err, FPM_LOG_ERROR);
    return;
  }

  for (size_t i = 0; i < st.records.size(); i++) {
    const GeoFileRec &r = st.records[i];
    fputs("{\"record\":\"geo\",\"path\":", fp);
    write_json_str(fp, r.path.c_str());
    fprintf(fp, ",\"size\":%llu,\"bigtiff\":", (unsigned long long)r.size);
    if (r.bigtiff < 0)
      fputs("null", fp);
    else
      fputs(r.bigtiff ? "true" : "false", fp);
    fputs(",\"endian\":", fp);
    if (r.is_be < 0)
      fputs("null", fp);
    else
      write_json_str(fp, r.is_be ? "BE" : "LE");
    fputs(",\"geotiff\":", fp);
    if (r.geotiff < 0)
      fputs("null", fp);
    else
      fputs(r.geotiff ? "true" : "false", fp);
    fprintf(fp, ",\"truncated\":%s,\"ifds\":[", r.truncated ? "true" : "false");

    for (size_t j = 0; j < r.ifds.size(); j++) {
      const IfdRec &d = r.ifds[j];
      if (j > 0)
        fputc(',', fp);
      fprintf(fp,
              "{\"index\":%u,\"overview\":%s,\"width\":%llu,\"height\":%llu,"
              "\"bands\":%u,\"bits\":[",
              d.index, d.overview ? "true" : "false",
              (unsigned long long)d.width, (unsigned long long)d.height,
              d.bands);
      for (size_t k = 0; k < d.bits.size(); k++) {
        if (k > 0)
          fputc(',', fp);
        fprintf(fp, "%u", d.bits[k]);
      }
      fputs("],\"sample_format\":[", fp);
      for (size_t k = 0; k < d.sample_formats.size(); k++) {
        if (k > 0)
          fputc(',', fp);
        fprintf(fp, "%u", d.sample_formats[k]);
      }
      fprintf(fp, "],\"compression\":%u,\"compression_name\":", d.compression);
      write_json_str(fp, compression_name(d.compression));
      fputs(",\"photometric\":", fp);
      if (d.has_photometric)
        fprintf(fp, "%u", d.photometric);
      else
        fputs("null", fp);
      fprintf(fp,
              ",\"planar_config\":%u,\"tiled\":%s,\"tile_width\":%llu,"
              "\"tile_height\":%llu,\"rows_per_strip\":%llu,"
              "\"strip_count\":%llu,\"bbox\":",
              d.planar_config, d.tiled ? "true" : "false",
              (unsigned long long)d.tile_width,
              (unsigned long long)d.tile_height,
              (unsigned long long)d.rows_per_strip,
              (unsigned long long)d.strip_count);
      if (d.has_bbox) {
        fprintf(fp, "[%.10g,%.10g,%.10g,%.10g]", d.bbox[0], d.bbox[1],
                d.bbox[2], d.bbox[3]);
      } else {
        fputs("null", fp);
      }
      fputs(",\"bbox_source\":", fp);
      write_json_str(fp, d.bbox_source.c_str());
      fputs(",\"nodata\":", fp);
      if (d.has_nodata)
        write_json_str(fp, d.nodata.c_str());
      else
        fputs("null", fp);

      fputs(",\"geokeys\":", fp);
      if (!d.geokeys.present) {
        fputs("null", fp);
      } else {
        const GeoKeysInfo &g = d.geokeys;
        fprintf(fp, "{\"count\":%u,\"model_type\":", g.key_count);
        if (g.has_model_type)
          fprintf(fp, "%u", (unsigned)g.model_type);
        else
          fputs("null", fp);
        fputs(",\"raster_type\":", fp);
        if (g.has_raster_type)
          fprintf(fp, "%u", (unsigned)g.raster_type);
        else
          fputs("null", fp);
        fputs(",\"geog_epsg\":", fp);
        if (g.has_geog_epsg)
          fprintf(fp, "%u", (unsigned)g.geog_epsg);
        else
          fputs("null", fp);
        fputs(",\"proj_epsg\":", fp);
        if (g.has_proj_epsg)
          fprintf(fp, "%u", (unsigned)g.proj_epsg);
        else
          fputs("null", fp);
        fputs(",\"vert_epsg\":", fp);
        if (g.has_vert_epsg)
          fprintf(fp, "%u", (unsigned)g.vert_epsg);
        else
          fputs("null", fp);
        fputs(",\"gt_citation\":", fp);
        write_json_str(fp, g.gt_citation.c_str());
        fputs(",\"geog_citation\":", fp);
        write_json_str(fp, g.geog_citation.c_str());
        fputs(",\"pcs_citation\":", fp);
        write_json_str(fp, g.pcs_citation.c_str());
        fprintf(fp, ",\"double_param_count\":%u,\"double_keys\":{",
                g.double_param_count);
        for (size_t dk = 0; dk < g.double_keys.size(); dk++) {
          if (dk > 0)
            fputc(',', fp);
          fprintf(fp, "\"%u\":%.10g", (unsigned)g.double_keys[dk].first,
                  g.double_keys[dk].second);
        }
        fputs("}}", fp);
      }

      fputs(",\"hint_cls\":", fp);
      write_json_str(fp, d.hint_cls.c_str());
      fputc('}', fp);
    }
    fputs("]}\n", fp);
  }

  fprintf(fp,
          "{\"record\":\"summary\",\"tiff_files\":%llu,\"geotiff_files\":%llu,"
          "\"bigtiff_files\":%llu,\"total_ifds\":%llu,"
          "\"non_tiff_skipped\":%llu,\"list_mode\":%s}\n",
          (unsigned long long)st.records.size(),
          (unsigned long long)st.geotiff_files,
          (unsigned long long)st.bigtiff_files,
          (unsigned long long)st.total_ifds,
          (unsigned long long)st.non_tiff_skipped,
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
    GeoState &st = states()[instance];
    st = GeoState();
    callback(instance, FPM_CB_SET_ID, (void *)"geo", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"TIFF/BigTIFF/GeoTIFF IFD & GeoKeys cataloger (zero pixel loading)",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=geo[:opt1,opt2,...]\n  out=<path>          JSONL catalog path (default: <archive>.geocat.jsonl)\n  max_ifds=<n>        Max IFDs inspected per TIFF/GeoTIFF\n  dry_run=0|1         Stop cleanly before writing archive (alias: dry)", 0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK | FPM_CAP_PRE_ADD);
    char params[1024];
    params[0] = '\0';
    int n = callback(instance, FPM_CB_GET_PARAMSTR, params,
                     (int64_t)sizeof(params));
    if (n < 0 || n >= (int)sizeof(params)) {
      callback(instance, FPM_CB_LOG,
               (void *)"geo: parameter string exceeds maximum supported length",
               FPM_LOG_ERROR);
      erase_state(instance);
      return FPM_ERROR_INVALID_PARAM;
    }
    if (n > 0 && !parse_params(params, st)) {
      callback(instance, FPM_CB_LOG,
               (void *)"invalid option (expected out=<path|none>, "
                       "max_ifds=N, dry_run=0|1)",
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
    GeoState &st = states()[instance];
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
    GeoState &st = states()[instance];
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
        if (is_tiff_ext(e->rel_path)) {
          GeoFileRec rec;
          rec.path = e->rel_path ? e->rel_path : "";
          rec.size = e->size;
          uint64_t rbytes = estimate_rec_bytes(rec);
          if (st.retained_bytes <= kMaxRetainedBytesTotal &&
              rbytes <= kMaxRetainedBytesTotal - st.retained_bytes) {
            st.retained_bytes += rbytes;
            st.records.push_back(rec);
          } else if (!st.retention_capped_logged) {
            st.retention_capped_logged = true;
            callback(instance, FPM_CB_LOG,
                     (void *)"geo: retained metadata budget (64 MiB) reached; "
                             "remaining records omitted from sidecar",
                     FPM_LOG_WARN);
          }
        } else {
          st.non_tiff_skipped++;
        }
      } else if (e->disk_path && e->disk_path[0] != '\0' &&
                 is_tiff_ext(e->rel_path) && e->size >= 8) {
        uint64_t avail = (st.retained_bytes < kMaxRetainedBytesTotal)
                             ? (kMaxRetainedBytesTotal - st.retained_bytes)
                             : 0;
        GeoFileRec rec;
        uint64_t rbytes = 0;
        if (inspect_tiff(e->disk_path, e->rel_path, e->size, st.max_ifds,
                         avail, rec, rbytes)) {
          if (rec.geotiff == 1)
            st.geotiff_files++;
          if (rec.bigtiff == 1)
            st.bigtiff_files++;
          st.total_ifds += (uint64_t)rec.ifds.size();
          if (avail > 0 && rbytes <= avail) {
            st.retained_bytes += rbytes;
            st.records.push_back(rec);
          } else if (!st.retention_capped_logged) {
            st.retention_capped_logged = true;
            callback(instance, FPM_CB_LOG,
                     (void *)"geo: retained metadata budget (64 MiB) reached; "
                             "remaining records omitted from sidecar",
                     FPM_LOG_WARN);
          }
        } else {
          st.non_tiff_skipped++;
        }
      } else {
        st.non_tiff_skipped++;
      }
    }

    if (e->stage == FPM_STAGE_PRE_ADD && st.dry_run &&
        st.expected_entries > 0 && st.seen_entries >= st.expected_entries) {
      return FPM_ACTION_STOP;
    }
    return FPM_ACTION_ALLOW;
  }

  case FPM_ARCHIVE_END: {
    GeoState &st = states()[instance];
    if (st.seen_entries > 0)
      emit_report(st, callback, instance);
    st.reset_run();
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}
