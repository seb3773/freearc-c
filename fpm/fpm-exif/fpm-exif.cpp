/*
 * fpm-exif - FreeArc Plugin Module (FPM) for JPEG/PNG/TIFF/WebP/GIF metadata auditing
 *
 * Zero-dependency metadata parser (no libexif, no pixel decoding):
 *   - JPEG: SOF0/SOF1/SOF2 dimensions + first APP1 "Exif\0\0" TIFF block +
 *     XMP/ICC/COM/APP metadata audit (skips APP0/APP14/RST/SOS via 64-bit seek).
 *   - PNG: IHDR dimensions + eXIf chunk (raw TIFF block without "Exif\0\0") +
 *     iCCP/tEXt/zTXt/iTXt(XMP)/tIME audit, skipping IDAT via 64-bit seek.
 *   - TIFF: direct II (LE) / MM (BE) classic TIFF v42 via bounded 64-bit
 *     positional seeks (handles IFD0 placed at EOF after tens of MiB of pixels).
 *   - WebP: RIFF/WEBP VP8X/VP8/VP8L dimensions + EXIF (with optional "Exif\0\0"
 *     prefix) + XMP / ICCP / animation flag audit via 64-bit seeks.
 *   - GIF: GIF87a/89a dimensions + Comment Extension (0xFE) + animation loop
 *     detection (NETSCAPE2.0/ANIMEXTS1.0) + non-loop Application Extensions.
 *
 * Privacy defaults:
 *   - gps=0 by default: emits gps_present=true when GPSInfoIFDPointer exists,
 *     without coordinates. Coordinates are decoded only with explicit gps=1.
 *   - IFD1 thumbnails are only flagged via the 4-byte next-IFD pointer
 *     (has_thumb=true) and NEVER read or exported. Camera serial numbers, owner
 *     names, and MakerNote are never read or exported.
 *   - Strictly read-only: never modifies source files.
 *
 * Stages:
 *   - PRE_ADD (supports dry_run=1 and fail=gps|meta before writing any archive)
 *   - ADD (deduped after PRE_ADD; on m/M host emits FPM before unlink)
 *   - LIST (disk_path empty -> emits path, size, status="no_source")
 *
 * Options (via --fpm=exif:<opt1>,<opt2>... or ';' separated):
 *   gps=0|1            Include decoded GPS coordinates/altitude (default: 0)
 *   out=<path>         Explicit output path, or none/- for log-only
 *   list=<path>        Optional @listfile of images with removable metadata
 *   fail=off|gps|meta  Abort PRE_ADD if GPS or any removable metadata is found
 *   stem=1|0           Override --checksum-stem for default sidecar name
 *   maxread=<size>     Max metadata bytes read per file (default: 256k, max 16m)
 *   fmt=jsonl|csv      Output format (default: jsonl)
 *   thumb=0            Documentary no-op (thumbnails are never exported)
 *   dry_run=0|1        Stop cleanly in PRE_ADD before archiving (default: 0)
 *   soft=1|0           Warn instead of failing on corrupt images/I/O (default: 1)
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
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "../fpm.h"

namespace {

static const uint64_t kDefaultMaxRead = 256ULL * 1024ULL;
static const uint64_t kMinMaxRead = 1024ULL;
static const uint64_t kHardMaxRead = 16ULL * 1024ULL * 1024ULL;
static const uint32_t kMaxIfdEntries = 256;
static const int kMaxIfdDepth = 4;
static const size_t kMaxAsciiLen = 128;
static const size_t kMaxJpegApp1 = 65533;
static const uint32_t kMaxPngExif = 1024U * 1024U;
static const uint32_t kMaxGifBlocks = 65536U;

enum FailMode { FAIL_OFF = 0, FAIL_GPS = 1, FAIL_META = 2 };

/* TIFF field types */
static const uint16_t kTypeByte = 1;
static const uint16_t kTypeAscii = 2;
static const uint16_t kTypeShort = 3;
static const uint16_t kTypeLong = 4;
static const uint16_t kTypeRational = 5;
static const uint16_t kTypeSRational = 10;

struct ExifRecord {
  std::string path;
  uint64_t size;
  std::string fmt;    /* "jpeg", "png", "tiff", "webp", "gif", "" (no_source) */
  std::string status; /* "ok", "no_exif", "no_source", "error" */
  std::string error;

  std::string date_original;  /* 0x9003 */
  std::string date_digitized; /* 0x9004 */
  std::string date_file;      /* 0x0132 */
  std::string make;           /* 0x010F */
  std::string model;          /* 0x0110 */
  int orientation;            /* 0..8 (0 = absent) */
  bool has_stream_dims;
  uint32_t width;
  uint32_t height;
  bool has_exif_dims;
  uint32_t exif_width;
  uint32_t exif_height;

  bool has_exif;
  bool has_xmp;
  bool has_icc;
  bool has_comment;
  bool has_thumb;
  bool has_anim;
  uint64_t metadata_bytes;

  bool gps_present;
  bool has_gps_lat;
  double gps_lat;
  bool has_gps_lon;
  double gps_lon;
  bool has_gps_alt;
  double gps_alt;
  std::string gps_date;
  std::string gps_time;

  ExifRecord()
      : size(0), orientation(0), has_stream_dims(false), width(0), height(0),
        has_exif_dims(false), exif_width(0), exif_height(0), has_exif(false),
        has_xmp(false), has_icc(false), has_comment(false), has_thumb(false),
        has_anim(false), metadata_bytes(0), gps_present(false),
        has_gps_lat(false), gps_lat(0.0), has_gps_lon(false), gps_lon(0.0),
        has_gps_alt(false), gps_alt(0.0) {}

  bool has_meta() const {
    return has_exif || has_xmp || has_icc || has_comment || has_thumb ||
           gps_present;
  }

  const std::string &best_date() const {
    if (!date_original.empty())
      return date_original;
    if (!date_digitized.empty())
      return date_digitized;
    return date_file;
  }
};

struct ExifState {
  bool gps;
  bool dry_run;
  bool soft;
  bool fmt_csv;
  FailMode fail_mode;
  int stem_override; /* -1 inherit FPM_ARC_FLAG_STEM_NAME, 0 off, 1 on */
  uint64_t max_read;
  std::string out_path;  /* empty = auto, "none"/"-" = disable file output */
  std::string list_path; /* optional @listfile path of images with removable meta */

  /* Per-run state */
  std::string archive_path;
  bool archive_stem_flag;
  uint64_t expected_entries;
  uint64_t seen_entries;
  bool seen_pre_add;
  bool policy_failed;
  uint64_t total_files;
  uint64_t images_seen;
  uint64_t with_exif;
  uint64_t no_exif;
  uint64_t no_source;
  uint64_t errors;
  uint64_t with_gps;
  uint64_t with_xmp;
  uint64_t with_icc;
  uint64_t with_comment;
  uint64_t with_thumb;
  uint64_t with_anim;
  uint64_t total_meta_bytes;
  std::vector<ExifRecord> records;

  ExifState()
      : gps(false), dry_run(false), soft(true), fmt_csv(false),
        fail_mode(FAIL_OFF), stem_override(-1), max_read(kDefaultMaxRead),
        archive_stem_flag(false), expected_entries(0), seen_entries(0),
        seen_pre_add(false), policy_failed(false), total_files(0),
        images_seen(0), with_exif(0), no_exif(0), no_source(0), errors(0),
        with_gps(0), with_xmp(0), with_icc(0), with_comment(0), with_thumb(0),
        with_anim(0), total_meta_bytes(0) {}

  void reset_run() {
    archive_path.clear();
    archive_stem_flag = false;
    expected_entries = 0;
    seen_entries = 0;
    seen_pre_add = false;
    policy_failed = false;
    total_files = 0;
    images_seen = 0;
    with_exif = 0;
    no_exif = 0;
    no_source = 0;
    errors = 0;
    with_gps = 0;
    with_xmp = 0;
    with_icc = 0;
    with_comment = 0;
    with_thumb = 0;
    with_anim = 0;
    total_meta_bytes = 0;
    records.clear();
  }
};

/* Heap-allocated per-instance state (no static destructors; safe with dlopen). */
static std::map<void *, ExifState> *g_states = NULL;

static std::map<void *, ExifState> &states() {
  if (!g_states)
    g_states = new std::map<void *, ExifState>();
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

static bool is_image_ext(const std::string &rel_l) {
  return has_suffix(rel_l, ".jpg") || has_suffix(rel_l, ".jpeg") ||
         has_suffix(rel_l, ".jpe") || has_suffix(rel_l, ".jfif") ||
         has_suffix(rel_l, ".png") || has_suffix(rel_l, ".tif") ||
         has_suffix(rel_l, ".tiff") || has_suffix(rel_l, ".webp") ||
         has_suffix(rel_l, ".gif");
}

static std::string ext_fmt_hint(const std::string &rel_l) {
  if (has_suffix(rel_l, ".jpg") || has_suffix(rel_l, ".jpeg") ||
      has_suffix(rel_l, ".jpe") || has_suffix(rel_l, ".jfif"))
    return "jpeg";
  if (has_suffix(rel_l, ".png"))
    return "png";
  if (has_suffix(rel_l, ".tif") || has_suffix(rel_l, ".tiff"))
    return "tiff";
  if (has_suffix(rel_l, ".webp"))
    return "webp";
  if (has_suffix(rel_l, ".gif"))
    return "gif";
  return "";
}

static uint16_t u16_be(const uint8_t *p) {
  return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t u32_be(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | p[3];
}

static uint16_t u16_en(const uint8_t *p, bool le) {
  return le ? (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)) : u16_be(p);
}

static uint32_t u32_en(const uint8_t *p, bool le) {
  return le ? ((uint32_t)p[0] | ((uint32_t)p[1] << 8) |
               ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24))
            : u32_be(p);
}

static uint32_t tiff_type_size(uint16_t t) {
  switch (t) {
  case kTypeByte:
  case kTypeAscii:
  case 6:
  case 7:
    return 1;
  case kTypeShort:
  case 8:
    return 2;
  case kTypeLong:
  case 9:
  case 11:
  case 13:
    return 4;
  case kTypeRational:
  case kTypeSRational:
  case 12:
    return 8;
  default:
    return 0;
  }
}

/* Abstract bounded byte reader over either a memory buffer (JPEG APP1, PNG eXIf)
 * or a 64-bit FILE* (direct TIFF), enforcing a cumulative max_read budget. */
struct TiffReader {
  const uint8_t *buf;
  size_t buf_len;
  FILE *fp;
  uint64_t file_size;
  uint64_t *budget_used;
  uint64_t budget_max;
  bool le;

  TiffReader(const uint8_t *b, size_t bl)
      : buf(b), buf_len(bl), fp(NULL), file_size(bl), budget_used(NULL),
        budget_max(0), le(true) {}

  TiffReader(FILE *f, uint64_t fsz, uint64_t *used, uint64_t bmax)
      : buf(NULL), buf_len(0), fp(f), file_size(fsz), budget_used(used),
        budget_max(bmax), le(true) {}

  bool read_at(uint64_t off, uint8_t *dst, size_t len) const {
    if (len == 0)
      return true;
    if (off > file_size || len > file_size - off)
      return false;
    if (buf) {
      memcpy(dst, buf + off, len);
      return true;
    }
    if (budget_used) {
      if (*budget_used > budget_max || len > budget_max - *budget_used)
        return false;
      *budget_used += len;
    }
    if (seek64(fp, (int64_t)off, SEEK_SET) != 0)
      return false;
    return fread(dst, 1, len, fp) == len;
  }
};

static std::string clean_ascii(const uint8_t *raw, size_t n) {
  std::string out;
  out.reserve(n < kMaxAsciiLen ? n : kMaxAsciiLen);
  for (size_t i = 0; i < n && out.size() < kMaxAsciiLen; i++) {
    uint8_t c = raw[i];
    if (c == 0)
      break;
    if (c >= 0x20 && c <= 0x7e)
      out.push_back((char)c);
  }
  trim_inplace(out);
  return out;
}

static bool is_valid_exif_date(const std::string &s) {
  if (s.size() < 10)
    return false;
  bool any_nonzero = false;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] >= '1' && s[i] <= '9') {
      any_nonzero = true;
      break;
    }
  }
  return any_nonzero;
}

static bool read_entry_ascii(const TiffReader &r, uint16_t type, uint32_t count,
                             const uint8_t *val4, std::string &out) {
  if (type != kTypeAscii || count == 0)
    return false;
  size_t n = (count > kMaxAsciiLen) ? kMaxAsciiLen : (size_t)count;
  uint8_t tmp[kMaxAsciiLen];
  if (count <= 4) {
    memcpy(tmp, val4, n);
  } else {
    uint32_t off = u32_en(val4, r.le);
    if (!r.read_at(off, tmp, n))
      return false;
  }
  out = clean_ascii(tmp, n);
  return !out.empty();
}

static bool read_entry_u32(const TiffReader &r, uint16_t type, uint32_t count,
                           const uint8_t *val4, uint32_t &out) {
  if (count < 1)
    return false;
  if (type == kTypeShort) {
    out = u16_en(val4, r.le);
    return true;
  }
  if (type == kTypeLong) {
    out = u32_en(val4, r.le);
    return true;
  }
  return false;
}

static bool read_entry_rational(const TiffReader &r, uint16_t type,
                                uint32_t count, const uint8_t *val4,
                                size_t want, double *out_vals) {
  if ((type != kTypeRational && type != kTypeSRational) || count < want ||
      want == 0 || want > 3)
    return false;
  uint32_t off = u32_en(val4, r.le);
  uint8_t raw[24];
  size_t need = want * 8;
  if (!r.read_at(off, raw, need))
    return false;
  for (size_t i = 0; i < want; i++) {
    double v;
    if (type == kTypeRational) {
      uint32_t num = u32_en(raw + i * 8, r.le);
      uint32_t den = u32_en(raw + i * 8 + 4, r.le);
      if (den == 0)
        return false;
      v = (double)num / (double)den;
    } else {
      int32_t num = (int32_t)u32_en(raw + i * 8, r.le);
      int32_t den = (int32_t)u32_en(raw + i * 8 + 4, r.le);
      if (den == 0)
        return false;
      v = (double)num / (double)den;
    }
    if (!isfinite(v))
      return false;
    out_vals[i] = v;
  }
  return true;
}

enum IfdKind { IFD_ROOT = 0, IFD_EXIF = 1, IFD_GPS = 2 };

struct GpsScratch {
  char lat_ref;
  char lon_ref;
  bool has_lat_dms;
  double lat_dms[3];
  bool has_lon_dms;
  double lon_dms[3];
  bool has_alt_ref;
  uint8_t alt_ref;
  bool has_alt;
  double alt;
  GpsScratch()
      : lat_ref(0), lon_ref(0), has_lat_dms(false), has_lon_dms(false),
        has_alt_ref(false), alt_ref(0), has_alt(false), alt(0.0) {
    lat_dms[0] = lat_dms[1] = lat_dms[2] = 0.0;
    lon_dms[0] = lon_dms[1] = lon_dms[2] = 0.0;
  }
};

static bool parse_ifd(const TiffReader &r, uint64_t ifd_off, IfdKind kind,
                      int depth, bool decode_gps,
                      std::set<uint64_t> &visited, ExifRecord &rec,
                      GpsScratch &gps, bool &found_any_tag) {
  if (depth >= kMaxIfdDepth || ifd_off < 8 || ifd_off >= r.file_size)
    return false;
  if (visited.find(ifd_off) != visited.end())
    return false; /* cycle detected */
  visited.insert(ifd_off);

  uint8_t cnt_buf[2];
  if (!r.read_at(ifd_off, cnt_buf, 2))
    return false;
  uint16_t count = u16_en(cnt_buf, r.le);
  if (count > kMaxIfdEntries)
    return false;
  uint64_t entries_bytes = (uint64_t)count * 12ULL;
  if (entries_bytes > r.file_size - (ifd_off + 2))
    return false;

  std::vector<uint8_t> table((size_t)entries_bytes);
  if (entries_bytes > 0 && !r.read_at(ifd_off + 2, &table[0], (size_t)entries_bytes))
    return false;

  uint32_t exif_ptr = 0;
  uint32_t gps_ptr = 0;

  for (uint16_t i = 0; i < count; i++) {
    const uint8_t *ent = &table[(size_t)i * 12];
    uint16_t tag = u16_en(ent, r.le);
    uint16_t type = u16_en(ent + 2, r.le);
    uint32_t cnt = u32_en(ent + 4, r.le);
    const uint8_t *val4 = ent + 8;

    uint32_t elem_sz = tiff_type_size(type);
    if (elem_sz == 0)
      continue;
    if ((uint64_t)cnt > r.file_size / elem_sz)
      continue; /* out-of-bounds value count */

    if (kind == IFD_ROOT) {
      switch (tag) {
      case 0x0100: {
        uint32_t v = 0;
        if (read_entry_u32(r, type, cnt, val4, v) && v > 0) {
          rec.exif_width = v;
          rec.has_exif_dims = true;
          found_any_tag = true;
        }
        break;
      }
      case 0x0101: {
        uint32_t v = 0;
        if (read_entry_u32(r, type, cnt, val4, v) && v > 0) {
          rec.exif_height = v;
          rec.has_exif_dims = true;
          found_any_tag = true;
        }
        break;
      }
      case 0x010F:
        if (read_entry_ascii(r, type, cnt, val4, rec.make))
          found_any_tag = true;
        break;
      case 0x0110:
        if (read_entry_ascii(r, type, cnt, val4, rec.model))
          found_any_tag = true;
        break;
      case 0x0112: {
        uint32_t v = 0;
        if (read_entry_u32(r, type, cnt, val4, v) && v >= 1 && v <= 8) {
          rec.orientation = (int)v;
          found_any_tag = true;
        }
        break;
      }
      case 0x0132: {
        std::string s;
        if (read_entry_ascii(r, type, cnt, val4, s) && is_valid_exif_date(s)) {
          rec.date_file = s;
          found_any_tag = true;
        }
        break;
      }
      case 0x8769: {
        uint32_t v = 0;
        if (read_entry_u32(r, type, cnt, val4, v))
          exif_ptr = v;
        break;
      }
      case 0x8825: {
        uint32_t v = 0;
        if (read_entry_u32(r, type, cnt, val4, v) && v >= 8 && v < r.file_size) {
          rec.gps_present = true;
          found_any_tag = true;
          gps_ptr = v;
        }
        break;
      }
      default:
        break;
      }
    } else if (kind == IFD_EXIF) {
      switch (tag) {
      case 0x9003: {
        std::string s;
        if (read_entry_ascii(r, type, cnt, val4, s) && is_valid_exif_date(s)) {
          rec.date_original = s;
          found_any_tag = true;
        }
        break;
      }
      case 0x9004: {
        std::string s;
        if (read_entry_ascii(r, type, cnt, val4, s) && is_valid_exif_date(s)) {
          rec.date_digitized = s;
          found_any_tag = true;
        }
        break;
      }
      case 0xA002: {
        uint32_t v = 0;
        if (read_entry_u32(r, type, cnt, val4, v) && v > 0) {
          rec.exif_width = v;
          rec.has_exif_dims = true;
          found_any_tag = true;
        }
        break;
      }
      case 0xA003: {
        uint32_t v = 0;
        if (read_entry_u32(r, type, cnt, val4, v) && v > 0) {
          rec.exif_height = v;
          rec.has_exif_dims = true;
          found_any_tag = true;
        }
        break;
      }
      default:
        break;
      }
    } else if (kind == IFD_GPS && decode_gps) {
      switch (tag) {
      case 0x0001: {
        std::string s;
        if (read_entry_ascii(r, type, cnt, val4, s) && !s.empty()) {
          char c = (char)toupper((unsigned char)s[0]);
          if (c == 'N' || c == 'S')
            gps.lat_ref = c;
        }
        break;
      }
      case 0x0002:
        if (read_entry_rational(r, type, cnt, val4, 3, gps.lat_dms))
          gps.has_lat_dms = true;
        break;
      case 0x0003: {
        std::string s;
        if (read_entry_ascii(r, type, cnt, val4, s) && !s.empty()) {
          char c = (char)toupper((unsigned char)s[0]);
          if (c == 'E' || c == 'W')
            gps.lon_ref = c;
        }
        break;
      }
      case 0x0004:
        if (read_entry_rational(r, type, cnt, val4, 3, gps.lon_dms))
          gps.has_lon_dms = true;
        break;
      case 0x0005:
        if (type == kTypeByte && cnt >= 1 && (val4[0] == 0 || val4[0] == 1)) {
          gps.has_alt_ref = true;
          gps.alt_ref = val4[0];
        }
        break;
      case 0x0006:
        if (read_entry_rational(r, type, cnt, val4, 1, &gps.alt))
          gps.has_alt = true;
        break;
      case 0x0007: {
        double hms[3];
        if (read_entry_rational(r, type, cnt, val4, 3, hms) &&
            hms[0] >= 0.0 && hms[0] < 24.0 && hms[1] >= 0.0 && hms[1] < 60.0 &&
            hms[2] >= 0.0 && hms[2] < 60.0) {
          char tb[32];
          snprintf(tb, sizeof(tb), "%02d:%02d:%02d", (int)hms[0], (int)hms[1],
                   (int)hms[2]);
          rec.gps_time = tb;
        }
        break;
      }
      case 0x001D: {
        std::string s;
        if (read_entry_ascii(r, type, cnt, val4, s) && is_valid_exif_date(s))
          rec.gps_date = s;
        break;
      }
      default:
        break;
      }
    }
  }

  /* Follow ExifIFD and (when gps=1) GPSInfoIFD; flag IFD1 presence via the
   * 4-byte next-IFD pointer without ever following or reading IFD1 pixels. */
  if (kind == IFD_ROOT) {
    uint8_t next_buf[4];
    if (r.read_at(ifd_off + 2 + entries_bytes, next_buf, 4)) {
      uint32_t next_ifd = u32_en(next_buf, r.le);
      if (next_ifd >= 8 && next_ifd < r.file_size)
        rec.has_thumb = true;
    }
    if (exif_ptr >= 8 && exif_ptr < r.file_size) {
      if (!parse_ifd(r, exif_ptr, IFD_EXIF, depth + 1, decode_gps, visited, rec,
                     gps, found_any_tag))
        return false;
    }
    if (decode_gps && gps_ptr >= 8 && gps_ptr < r.file_size) {
      if (!parse_ifd(r, gps_ptr, IFD_GPS, depth + 1, decode_gps, visited, rec,
                     gps, found_any_tag))
        return false;
    }
  }
  return true;
}

static void finalize_gps(const GpsScratch &gps, ExifRecord &rec) {
  if (gps.has_lat_dms && (gps.lat_ref == 'N' || gps.lat_ref == 'S')) {
    double v = gps.lat_dms[0] + gps.lat_dms[1] / 60.0 + gps.lat_dms[2] / 3600.0;
    if (gps.lat_ref == 'S')
      v = -v;
    if (isfinite(v) && v >= -90.0 && v <= 90.0) {
      rec.has_gps_lat = true;
      rec.gps_lat = v;
    }
  }
  if (gps.has_lon_dms && (gps.lon_ref == 'E' || gps.lon_ref == 'W')) {
    double v = gps.lon_dms[0] + gps.lon_dms[1] / 60.0 + gps.lon_dms[2] / 3600.0;
    if (gps.lon_ref == 'W')
      v = -v;
    if (isfinite(v) && v >= -180.0 && v <= 180.0) {
      rec.has_gps_lon = true;
      rec.gps_lon = v;
    }
  }
  if (gps.has_alt) {
    double a = gps.alt;
    if (gps.has_alt_ref && gps.alt_ref == 1)
      a = -a;
    if (isfinite(a)) {
      rec.has_gps_alt = true;
      rec.gps_alt = a;
    }
  }
}

static bool parse_tiff_stream(TiffReader &r, bool decode_gps, ExifRecord &rec,
                              bool &found_any_tag, std::string &err) {
  uint8_t hdr[8];
  if (!r.read_at(0, hdr, 8)) {
    err = "truncated TIFF header";
    return false;
  }
  if (hdr[0] == 'I' && hdr[1] == 'I' && hdr[2] == 0x2A && hdr[3] == 0x00)
    r.le = true;
  else if (hdr[0] == 'M' && hdr[1] == 'M' && hdr[2] == 0x00 && hdr[3] == 0x2A)
    r.le = false;
  else {
    err = "invalid TIFF header";
    return false;
  }
  uint32_t ifd0 = u32_en(hdr + 4, r.le);
  if (ifd0 < 8 || ifd0 >= r.file_size) {
    err = "IFD0 offset out of bounds";
    return false;
  }
  std::set<uint64_t> visited;
  GpsScratch gps;
  if (!parse_ifd(r, ifd0, IFD_ROOT, 0, decode_gps, visited, rec, gps,
                 found_any_tag)) {
    err = "invalid or cyclic TIFF IFD";
    return false;
  }
  if (decode_gps)
    finalize_gps(gps, rec);
  return true;
}

static bool read_budget(FILE *fp, uint8_t *dst, size_t n, uint64_t &used,
                        uint64_t bmax) {
  if (n == 0)
    return true;
  if (used > bmax || n > bmax - used)
    return false;
  used += n;
  return fread(dst, 1, n, fp) == n;
}

static bool parse_jpeg(FILE *fp, uint64_t fsz, uint64_t max_read,
                       bool decode_gps, ExifRecord &rec) {
  rec.fmt = "jpeg";
  uint64_t used = 0;
  uint8_t soi[2];
  if (!read_budget(fp, soi, 2, used, max_read) || soi[0] != 0xFF || soi[1] != 0xD8) {
    rec.status = "error";
    rec.error = "truncated or invalid JPEG SOI";
    return false;
  }

  bool got_exif_block = false;
  bool found_any_tag = false;
  std::string exif_err;

  for (;;) {
    int64_t cur = tell64(fp);
    if (cur < 0 || (uint64_t)cur >= fsz)
      break;
    /* Find 0xFF marker prefix and skip repeated fill 0xFF bytes. */
    uint8_t b = 0;
    if (!read_budget(fp, &b, 1, used, max_read))
      break;
    if (b != 0xFF)
      break;
    do {
      if (!read_budget(fp, &b, 1, used, max_read)) {
        b = 0xD9;
        break;
      }
    } while (b == 0xFF);

    if (b == 0x00 || b == 0xD9 || b == 0xDA) /* stuffed / EOI / SOS */
      break;
    if (b == 0x01 || (b >= 0xD0 && b <= 0xD8)) /* TEM / RSTn / SOI: no length */
      continue;

    uint8_t len_buf[2];
    if (!read_budget(fp, len_buf, 2, used, max_read)) {
      rec.status = "error";
      rec.error = "truncated JPEG marker length";
      return false;
    }
    uint16_t seg_len = u16_be(len_buf);
    if (seg_len < 2) {
      rec.status = "error";
      rec.error = "invalid JPEG segment length";
      return false;
    }
    uint16_t payload_len = (uint16_t)(seg_len - 2);
    int64_t payload_off = tell64(fp);
    if (payload_off < 0 || (uint64_t)payload_off + payload_len > fsz) {
      rec.status = "error";
      rec.error = "truncated JPEG segment";
      return false;
    }

    if ((b == 0xC0 || b == 0xC1 || b == 0xC2) && !rec.has_stream_dims &&
        payload_len >= 5) {
      uint8_t sof[5];
      if (!read_budget(fp, sof, 5, used, max_read)) {
        rec.status = "error";
        rec.error = "truncated JPEG SOF";
        return false;
      }
      uint32_t h = u16_be(sof + 1);
      uint32_t w = u16_be(sof + 3);
      if (w > 0 && h > 0) {
        rec.width = w;
        rec.height = h;
        rec.has_stream_dims = true;
      }
      if (seek64(fp, payload_off + payload_len, SEEK_SET) != 0)
        break;
    } else if (b == 0xE1 && payload_len >= 6) {
      rec.metadata_bytes += (uint64_t)seg_len + 2ULL;
      uint8_t sig[35];
      size_t peek = (payload_len < sizeof(sig)) ? (size_t)payload_len : sizeof(sig);
      if (!read_budget(fp, sig, peek, used, max_read)) {
        rec.status = "error";
        rec.error = "truncated JPEG APP1";
        return false;
      }
      if (!got_exif_block && payload_len <= kMaxJpegApp1 &&
          memcmp(sig, "Exif\0\0", 6) == 0 && payload_len > 6) {
        size_t tlen = (size_t)(payload_len - 6);
        std::vector<uint8_t> tbuf(tlen);
        if (peek > 6)
          memcpy(&tbuf[0], sig + 6, peek - 6);
        if (tlen > peek - 6 &&
            !read_budget(fp, &tbuf[peek - 6], tlen - (peek - 6), used, max_read)) {
          rec.status = "error";
          rec.error = "truncated JPEG EXIF payload";
          return false;
        }
        rec.has_exif = true;
        got_exif_block = true;
        TiffReader tr(&tbuf[0], tlen);
        if (!parse_tiff_stream(tr, decode_gps, rec, found_any_tag, exif_err)) {
          rec.status = "error";
          rec.error = exif_err;
          return false;
        }
      } else if ((peek >= 29 &&
                  memcmp(sig, "http://ns.adobe.com/xap/1.0/\0", 29) == 0) ||
                 (peek >= 35 &&
                  memcmp(sig, "http://ns.adobe.com/xmp/extension/\0", 35) == 0)) {
        rec.has_xmp = true;
        if (seek64(fp, payload_off + payload_len, SEEK_SET) != 0)
          break;
      } else {
        if (memcmp(sig, "Exif\0\0", 6) == 0)
          rec.has_exif = true;
        if (seek64(fp, payload_off + payload_len, SEEK_SET) != 0)
          break;
      }
    } else if (b == 0xE2) {
      rec.metadata_bytes += (uint64_t)seg_len + 2ULL;
      if (payload_len >= 12) {
        uint8_t sig[12];
        if (read_budget(fp, sig, 12, used, max_read) &&
            memcmp(sig, "ICC_PROFILE\0", 12) == 0)
          rec.has_icc = true;
      }
      if (seek64(fp, payload_off + payload_len, SEEK_SET) != 0)
        break;
    } else if (b == 0xFE) {
      rec.has_comment = true;
      rec.metadata_bytes += (uint64_t)seg_len + 2ULL;
      if (seek64(fp, payload_off + payload_len, SEEK_SET) != 0)
        break;
    } else {
      /* Count APP1..APP13 and APP15; leave APP0 (JFIF) and APP14 (Adobe CMYK) untouched. */
      if ((b >= 0xE1 && b <= 0xED) || b == 0xEF)
        rec.metadata_bytes += (uint64_t)seg_len + 2ULL;
      if (seek64(fp, payload_off + payload_len, SEEK_SET) != 0)
        break;
    }
  }

  if (!rec.has_stream_dims && rec.has_exif_dims) {
    rec.width = rec.exif_width;
    rec.height = rec.exif_height;
  }
  rec.status = (got_exif_block && found_any_tag) ? "ok" : "no_exif";
  return true;
}

static bool parse_png(FILE *fp, uint64_t fsz, uint64_t max_read,
                      bool decode_gps, ExifRecord &rec) {
  rec.fmt = "png";
  uint64_t used = 0;
  static const uint8_t kPngSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
  uint8_t sig[8];
  if (!read_budget(fp, sig, 8, used, max_read) || memcmp(sig, kPngSig, 8) != 0) {
    rec.status = "error";
    rec.error = "invalid PNG signature";
    return false;
  }

  bool got_exif_block = false;
  bool found_any_tag = false;
  std::string exif_err;

  for (;;) {
    int64_t cur = tell64(fp);
    if (cur < 0 || (uint64_t)cur + 8 > fsz)
      break;
    uint8_t ch[8];
    if (!read_budget(fp, ch, 8, used, max_read))
      break;
    uint32_t clen = u32_be(ch);
    const char *ctype = (const char *)(ch + 4);
    int64_t data_off = tell64(fp);
    if (data_off < 0 || (uint64_t)data_off + (uint64_t)clen + 4ULL > fsz) {
      rec.status = "error";
      rec.error = "truncated PNG chunk";
      return false;
    }

    if (memcmp(ctype, "IHDR", 4) == 0 && clen >= 8 && !rec.has_stream_dims) {
      uint8_t ihdr[8];
      if (!read_budget(fp, ihdr, 8, used, max_read)) {
        rec.status = "error";
        rec.error = "truncated PNG IHDR";
        return false;
      }
      uint32_t w = u32_be(ihdr);
      uint32_t h = u32_be(ihdr + 4);
      if (w > 0 && h > 0) {
        rec.width = w;
        rec.height = h;
        rec.has_stream_dims = true;
      }
    } else if (memcmp(ctype, "eXIf", 4) == 0) {
      rec.has_exif = true;
      rec.metadata_bytes += (uint64_t)clen + 12ULL;
      if (!got_exif_block && clen >= 8 && clen <= kMaxPngExif) {
        std::vector<uint8_t> tbuf(clen);
        if (!read_budget(fp, &tbuf[0], clen, used, max_read)) {
          rec.status = "error";
          rec.error = "truncated PNG eXIf payload";
          return false;
        }
        got_exif_block = true;
        TiffReader tr(&tbuf[0], clen);
        if (!parse_tiff_stream(tr, decode_gps, rec, found_any_tag, exif_err)) {
          rec.status = "error";
          rec.error = exif_err;
          return false;
        }
      }
    } else if (memcmp(ctype, "iCCP", 4) == 0) {
      rec.has_icc = true;
      rec.metadata_bytes += (uint64_t)clen + 12ULL;
    } else if (memcmp(ctype, "tEXt", 4) == 0 || memcmp(ctype, "zTXt", 4) == 0) {
      rec.has_comment = true;
      rec.metadata_bytes += (uint64_t)clen + 12ULL;
    } else if (memcmp(ctype, "iTXt", 4) == 0) {
      rec.metadata_bytes += (uint64_t)clen + 12ULL;
      if (clen >= 18) {
        uint8_t kw[18];
        if (read_budget(fp, kw, 18, used, max_read) &&
            memcmp(kw, "XML:com.adobe.xmp\0", 18) == 0)
          rec.has_xmp = true;
        else
          rec.has_comment = true;
      } else {
        rec.has_comment = true;
      }
    } else if (memcmp(ctype, "tIME", 4) == 0) {
      rec.metadata_bytes += (uint64_t)clen + 12ULL;
    } else if (memcmp(ctype, "IEND", 4) == 0) {
      break;
    }

    /* Skip remaining chunk payload (including IDAT) + 4-byte CRC via seek. */
    if (seek64(fp, data_off + (int64_t)clen + 4, SEEK_SET) != 0)
      break;
  }

  if (!rec.has_stream_dims && rec.has_exif_dims) {
    rec.width = rec.exif_width;
    rec.height = rec.exif_height;
  }
  rec.status = (got_exif_block && found_any_tag) ? "ok" : "no_exif";
  return true;
}

static bool parse_tiff_file(FILE *fp, uint64_t fsz, uint64_t max_read,
                            bool decode_gps, ExifRecord &rec) {
  rec.fmt = "tiff";
  uint64_t used = 0;
  TiffReader tr(fp, fsz, &used, max_read);
  bool found_any_tag = false;
  std::string err;
  if (!parse_tiff_stream(tr, decode_gps, rec, found_any_tag, err)) {
    rec.status = "error";
    rec.error = err;
    return false;
  }
  if (rec.has_exif_dims) {
    rec.width = rec.exif_width;
    rec.height = rec.exif_height;
  }
  if (found_any_tag)
    rec.has_exif = true;
  rec.status = found_any_tag ? "ok" : "no_exif";
  return true;
}

static bool parse_webp(FILE *fp, uint64_t fsz, uint64_t max_read,
                       bool decode_gps, ExifRecord &rec) {
  rec.fmt = "webp";
  uint64_t used = 0;
  uint8_t rh[12];
  if (!read_budget(fp, rh, 12, used, max_read) ||
      memcmp(rh, "RIFF", 4) != 0 || memcmp(rh + 8, "WEBP", 4) != 0) {
    rec.status = "error";
    rec.error = "invalid WebP RIFF header";
    return false;
  }
  uint64_t riff_sz = (uint64_t)u32_en(rh + 4, true);
  uint64_t riff_end = (riff_sz > fsz - 8ULL) ? fsz : (8ULL + riff_sz);
  if (riff_end < 12ULL) {
    rec.status = "error";
    rec.error = "truncated WebP RIFF size";
    return false;
  }

  bool got_exif_block = false;
  bool found_any_tag = false;
  std::string exif_err;

  for (;;) {
    int64_t cur = tell64(fp);
    if (cur < 0 || (uint64_t)cur + 8ULL > riff_end)
      break;
    uint8_t ch[8];
    if (!read_budget(fp, ch, 8, used, max_read))
      break;
    uint32_t clen = u32_en(ch + 4, true);
    int64_t data_off = tell64(fp);
    if (data_off < 0 || (uint64_t)clen > riff_end - (uint64_t)data_off) {
      rec.status = "error";
      rec.error = "truncated WebP chunk";
      return false;
    }
    uint64_t padded = (uint64_t)clen + ((uint64_t)clen & 1ULL);
    uint64_t next_off = (padded > riff_end - (uint64_t)data_off)
                            ? riff_end
                            : ((uint64_t)data_off + padded);

    if (memcmp(ch, "VP8X", 4) == 0 && clen >= 10) {
      uint8_t vx[10];
      if (!read_budget(fp, vx, 10, used, max_read)) {
        rec.status = "error";
        rec.error = "truncated WebP VP8X";
        return false;
      }
      if (vx[0] & 0x20)
        rec.has_icc = true;
      if (vx[0] & 0x08)
        rec.has_exif = true;
      if (vx[0] & 0x04)
        rec.has_xmp = true;
      if (vx[0] & 0x02)
        rec.has_anim = true;
      uint32_t w = 1U + ((uint32_t)vx[4] | ((uint32_t)vx[5] << 8) | ((uint32_t)vx[6] << 16));
      uint32_t h = 1U + ((uint32_t)vx[7] | ((uint32_t)vx[8] << 8) | ((uint32_t)vx[9] << 16));
      if (w > 0 && h > 0) {
        rec.width = w;
        rec.height = h;
        rec.has_stream_dims = true;
      }
    } else if (memcmp(ch, "VP8 ", 4) == 0 && clen >= 10 && !rec.has_stream_dims) {
      uint8_t b[10];
      if (read_budget(fp, b, 10, used, max_read) &&
          b[3] == 0x9D && b[4] == 0x01 && b[5] == 0x2A) {
        uint32_t w = ((uint32_t)b[6] | ((uint32_t)b[7] << 8)) & 0x3FFFU;
        uint32_t h = ((uint32_t)b[8] | ((uint32_t)b[9] << 8)) & 0x3FFFU;
        if (w > 0 && h > 0) {
          rec.width = w;
          rec.height = h;
          rec.has_stream_dims = true;
        }
      }
    } else if (memcmp(ch, "VP8L", 4) == 0 && clen >= 5 && !rec.has_stream_dims) {
      uint8_t b[5];
      if (read_budget(fp, b, 5, used, max_read) && b[0] == 0x2F) {
        uint32_t bits = u32_en(b + 1, true);
        rec.width = (bits & 0x3FFFU) + 1U;
        rec.height = ((bits >> 14) & 0x3FFFU) + 1U;
        rec.has_stream_dims = true;
      }
    } else if (memcmp(ch, "EXIF", 4) == 0) {
      rec.has_exif = true;
      rec.metadata_bytes += 8ULL + padded;
      if (!got_exif_block && clen >= 8 && clen <= kMaxPngExif) {
        std::vector<uint8_t> tbuf(clen);
        if (!read_budget(fp, &tbuf[0], clen, used, max_read)) {
          rec.status = "error";
          rec.error = "truncated WebP EXIF payload";
          return false;
        }
        size_t off = (clen > 6 && memcmp(&tbuf[0], "Exif\0\0", 6) == 0) ? 6 : 0;
        got_exif_block = true;
        TiffReader tr(&tbuf[off], clen - off);
        if (!parse_tiff_stream(tr, decode_gps, rec, found_any_tag, exif_err)) {
          rec.status = "error";
          rec.error = exif_err;
          return false;
        }
      }
    } else if (memcmp(ch, "XMP ", 4) == 0) {
      rec.has_xmp = true;
      rec.metadata_bytes += 8ULL + padded;
    } else if (memcmp(ch, "ICCP", 4) == 0) {
      rec.has_icc = true;
      rec.metadata_bytes += 8ULL + padded;
    } else if (memcmp(ch, "ANIM", 4) == 0) {
      rec.has_anim = true;
    }

    if (seek64(fp, (int64_t)next_off, SEEK_SET) != 0)
      break;
  }

  if (!rec.has_stream_dims && rec.has_exif_dims) {
    rec.width = rec.exif_width;
    rec.height = rec.exif_height;
  }
  rec.status = (got_exif_block && found_any_tag) ? "ok" : "no_exif";
  return true;
}

static bool gif_skip_subblocks(FILE *fp, uint64_t fsz, uint64_t &used,
                               uint64_t max_read, uint64_t &total_bytes) {
  total_bytes = 0;
  for (uint32_t i = 0; i < kMaxGifBlocks; i++) {
    uint8_t slen = 0;
    if (!read_budget(fp, &slen, 1, used, max_read))
      return false;
    total_bytes += 1ULL;
    if (slen == 0)
      return true;
    int64_t cur = tell64(fp);
    if (cur < 0 || (uint64_t)cur + slen > fsz)
      return false;
    total_bytes += slen;
    if (seek64(fp, cur + (int64_t)slen, SEEK_SET) != 0)
      return false;
  }
  return false;
}

static bool parse_gif(FILE *fp, uint64_t fsz, uint64_t max_read,
                      ExifRecord &rec) {
  rec.fmt = "gif";
  uint64_t used = 0;
  uint8_t gh[13];
  if (!read_budget(fp, gh, 13, used, max_read) ||
      (memcmp(gh, "GIF87a", 6) != 0 && memcmp(gh, "GIF89a", 6) != 0)) {
    rec.status = "error";
    rec.error = "invalid GIF header";
    return false;
  }
  uint32_t w = u16_en(gh + 6, true);
  uint32_t h = u16_en(gh + 8, true);
  if (w > 0 && h > 0) {
    rec.width = w;
    rec.height = h;
    rec.has_stream_dims = true;
  }
  if (gh[10] & 0x80) {
    uint64_t gct = 3ULL << ((gh[10] & 7U) + 1U);
    if (13ULL + gct > fsz || seek64(fp, (int64_t)(13ULL + gct), SEEK_SET) != 0) {
      rec.status = "error";
      rec.error = "truncated GIF global color table";
      return false;
    }
  }

  for (uint32_t blk = 0; blk < kMaxGifBlocks; blk++) {
    uint8_t intro = 0;
    if (used >= max_read)
      break;
    if (!read_budget(fp, &intro, 1, used, max_read))
      break;
    if (intro == 0x3B) /* Trailer */
      break;
    if (intro == 0x2C) { /* Image Descriptor */
      uint8_t desc[9];
      if (!read_budget(fp, desc, 9, used, max_read)) {
        rec.status = "error";
        rec.error = "truncated GIF image descriptor";
        return false;
      }
      if (desc[8] & 0x80) {
        uint64_t lct = 3ULL << ((desc[8] & 7U) + 1U);
        int64_t cur = tell64(fp);
        if (cur < 0 || (uint64_t)cur + lct > fsz ||
            seek64(fp, cur + (int64_t)lct, SEEK_SET) != 0) {
          rec.status = "error";
          rec.error = "truncated GIF local color table";
          return false;
        }
      }
      uint8_t lzw_min = 0;
      uint64_t sub_bytes = 0;
      if (!read_budget(fp, &lzw_min, 1, used, max_read) ||
          !gif_skip_subblocks(fp, fsz, used, max_read, sub_bytes)) {
        if (used >= max_read)
          break;
        rec.status = "error";
        rec.error = "truncated GIF image data";
        return false;
      }
    } else if (intro == 0x21) { /* Extension */
      uint8_t label = 0;
      if (!read_budget(fp, &label, 1, used, max_read))
        break;
      if (label == 0xFE) { /* Comment Extension */
        uint64_t sub_bytes = 0;
        if (!gif_skip_subblocks(fp, fsz, used, max_read, sub_bytes)) {
          if (used >= max_read)
            break;
          rec.status = "error";
          rec.error = "truncated GIF comment extension";
          return false;
        }
        rec.has_comment = true;
        rec.metadata_bytes += 2ULL + sub_bytes;
      } else if (label == 0xFF) { /* Application Extension */
        uint8_t bsz = 0;
        bool is_loop = false;
        if (!read_budget(fp, &bsz, 1, used, max_read))
          break;
        if (bsz == 11) {
          uint8_t appid[11];
          if (!read_budget(fp, appid, 11, used, max_read))
            break;
          if (memcmp(appid, "NETSCAPE2.0", 11) == 0 ||
              memcmp(appid, "ANIMEXTS1.0", 11) == 0) {
            rec.has_anim = true;
            is_loop = true;
          }
        } else if (bsz > 0) {
          int64_t cur = tell64(fp);
          if (cur < 0 || (uint64_t)cur + bsz > fsz ||
              seek64(fp, cur + (int64_t)bsz, SEEK_SET) != 0)
            break;
        }
        uint64_t sub_bytes = 0;
        if (!gif_skip_subblocks(fp, fsz, used, max_read, sub_bytes)) {
          if (used >= max_read)
            break;
          rec.status = "error";
          rec.error = "truncated GIF application extension";
          return false;
        }
        if (!is_loop)
          rec.metadata_bytes += 3ULL + bsz + sub_bytes;
      } else {
        uint64_t sub_bytes = 0;
        if (!gif_skip_subblocks(fp, fsz, used, max_read, sub_bytes)) {
          if (used >= max_read)
            break;
          rec.status = "error";
          rec.error = "truncated GIF extension";
          return false;
        }
      }
    } else {
      rec.status = "error";
      rec.error = "invalid GIF block introducer";
      return false;
    }
  }

  rec.status = "no_exif";
  return true;
}

static bool inspect_file(const ExifState &st, const char *disk_path,
                         const char *rel_c, const std::string &rel_l,
                         uint64_t size, ExifRecord &rec) {
  rec = ExifRecord();
  rec.path = rel_c ? rel_c : "";
  rec.size = size;

  FILE *fp = open_utf8(disk_path, "rb");
  if (!fp) {
    if (!is_image_ext(rel_l))
      return false;
    rec.fmt = ext_fmt_hint(rel_l);
    rec.status = "error";
    rec.error = "cannot open file";
    return true;
  }

  if (seek64(fp, 0, SEEK_END) != 0) {
    fclose(fp);
    if (!is_image_ext(rel_l))
      return false;
    rec.fmt = ext_fmt_hint(rel_l);
    rec.status = "error";
    rec.error = "cannot stat file size";
    return true;
  }
  int64_t fsz_s = tell64(fp);
  uint64_t fsz = (fsz_s > 0) ? (uint64_t)fsz_s : 0;
  seek64(fp, 0, SEEK_SET);

  uint8_t magic[12];
  size_t mlen = fread(magic, 1, sizeof(magic), fp);
  seek64(fp, 0, SEEK_SET);

  static const uint8_t kPngSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
  bool is_jpeg = (mlen >= 2 && magic[0] == 0xFF && magic[1] == 0xD8);
  bool is_png = (mlen >= 8 && memcmp(magic, kPngSig, 8) == 0);
  bool is_tiff = (mlen >= 4 &&
                  ((magic[0] == 'I' && magic[1] == 'I' && magic[2] == 0x2A && magic[3] == 0x00) ||
                   (magic[0] == 'M' && magic[1] == 'M' && magic[2] == 0x00 && magic[3] == 0x2A)));
  bool is_webp = (mlen >= 12 && memcmp(magic, "RIFF", 4) == 0 &&
                  memcmp(magic + 8, "WEBP", 4) == 0);
  bool is_gif = (mlen >= 6 && (memcmp(magic, "GIF87a", 6) == 0 ||
                               memcmp(magic, "GIF89a", 6) == 0));

  if (!is_jpeg && !is_png && !is_tiff && !is_webp && !is_gif) {
    fclose(fp);
    if (!is_image_ext(rel_l))
      return false;
    rec.fmt = ext_fmt_hint(rel_l);
    rec.status = "error";
    rec.error = (mlen < 2) ? "truncated image header" : "unrecognized image magic";
    return true;
  }

  if (is_jpeg)
    parse_jpeg(fp, fsz, st.max_read, st.gps, rec);
  else if (is_png)
    parse_png(fp, fsz, st.max_read, st.gps, rec);
  else if (is_tiff)
    parse_tiff_file(fp, fsz, st.max_read, st.gps, rec);
  else if (is_webp)
    parse_webp(fp, fsz, st.max_read, st.gps, rec);
  else
    parse_gif(fp, fsz, st.max_read, rec);

  fclose(fp);
  return true;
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

static bool parse_params(const char *params, ExifState &st, std::string &err) {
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
      if (tok == "gps") {
        st.gps = true;
        continue;
      }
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
    bool b = false;
    if (k == "gps") {
      if (!parse_bool(v, st.gps)) {
        err = "invalid gps value (expected 0|1)";
        return false;
      }
    } else if (k == "out") {
      st.out_path = v;
    } else if (k == "list") {
      st.list_path = v;
    } else if (k == "fail") {
      std::string fl = lower_ascii(v.c_str());
      if (fl == "off" || fl == "0" || fl == "none")
        st.fail_mode = FAIL_OFF;
      else if (fl == "gps")
        st.fail_mode = FAIL_GPS;
      else if (fl == "meta")
        st.fail_mode = FAIL_META;
      else {
        err = "invalid fail value (expected off|gps|meta)";
        return false;
      }
    } else if (k == "stem") {
      if (!parse_bool(v, b)) {
        err = "invalid stem value (expected 0|1)";
        return false;
      }
      st.stem_override = b ? 1 : 0;
    } else if (k == "maxread") {
      if (!parse_size(v, st.max_read)) {
        err = "invalid maxread value (expected 1k..16m)";
        return false;
      }
    } else if (k == "fmt") {
      std::string fl = lower_ascii(v.c_str());
      if (fl == "jsonl")
        st.fmt_csv = false;
      else if (fl == "csv")
        st.fmt_csv = true;
      else {
        err = "invalid fmt value (expected jsonl|csv)";
        return false;
      }
    } else if (k == "thumb") {
      if (!parse_bool(v, b) || b) {
        err = "thumbnails are excluded in v1 (only thumb=0 supported)";
        return false;
      }
    } else if (k == "dry_run") {
      if (!parse_bool(v, st.dry_run)) {
        err = "invalid dry_run value (expected 0|1)";
        return false;
      }
    } else if (k == "soft") {
      if (!parse_bool(v, st.soft)) {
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

static std::string resolve_out_path(const ExifState &st) {
  if (st.out_path == "none" || st.out_path == "-")
    return "";
  if (!st.out_path.empty())
    return st.out_path;
  bool use_stem = (st.stem_override >= 0) ? (st.stem_override != 0)
                                          : st.archive_stem_flag;
  std::string base = st.archive_path.empty() ? "archive" : st.archive_path;
  if (use_stem)
    base = strip_arc_ext(base);
  return base + (st.fmt_csv ? ".exif.csv" : ".exif.jsonl");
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

static void append_csv_field(std::string &out, const char *s) {
  bool need_quote = false;
  if (s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
      if (*p == ',' || *p == '"' || *p == '\n' || *p == '\r') {
        need_quote = true;
        break;
      }
    }
  }
  if (!need_quote) {
    if (s)
      out += s;
    return;
  }
  out.push_back('"');
  if (s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
      if (*p == '"')
        out += "\"\"";
      else
        out.push_back((char)*p);
    }
  }
  out.push_back('"');
}

static int emit_report(const ExifState &st, FPM_CALLBACK cb, void *inst) {
  char sum_buf[320];
  snprintf(sum_buf, sizeof(sum_buf),
           "exif: %llu images (exif=%llu, no_exif=%llu, gps=%llu, xmp=%llu, "
           "icc=%llu, comment=%llu, thumb=%llu, anim=%llu, meta_bytes=%llu, "
           "no_source=%llu, errors=%llu)",
           (unsigned long long)st.images_seen, (unsigned long long)st.with_exif,
           (unsigned long long)st.no_exif, (unsigned long long)st.with_gps,
           (unsigned long long)st.with_xmp, (unsigned long long)st.with_icc,
           (unsigned long long)st.with_comment, (unsigned long long)st.with_thumb,
           (unsigned long long)st.with_anim,
           (unsigned long long)st.total_meta_bytes,
           (unsigned long long)st.no_source, (unsigned long long)st.errors);
  cb(inst, FPM_CB_LOG, sum_buf, FPM_LOG_INFO);

  int rc = FPM_OK;
  if (!st.list_path.empty()) {
    std::string ldata;
    for (size_t i = 0; i < st.records.size(); i++) {
      if (st.records[i].has_meta()) {
        ldata += st.records[i].path;
        ldata.push_back('\n');
      }
    }
    if (!write_all_atomic(st.list_path, ldata)) {
      std::string err = "cannot write exif listfile: " + st.list_path;
      cb(inst, FPM_CB_LOG, (void *)err.c_str(), st.soft ? FPM_LOG_WARN : FPM_LOG_ERROR);
      rc = st.soft ? FPM_ERROR_SOFT : FPM_ERROR_IO;
    }
  }

  std::string dst = resolve_out_path(st);
  if (dst.empty())
    return rc;

  std::string data;
  data.reserve(st.records.size() * 192 + 320);

  if (st.fmt_csv) {
    data += "path,size,fmt,status,date,make,model,orientation,width,height,gps_present";
    if (st.gps)
      data += ",gps_lat,gps_lon,gps_alt,gps_date,gps_time";
    data += ",has_xmp,has_icc,has_comment,has_thumb,has_anim,metadata_bytes";
    data.push_back('\n');
    for (size_t i = 0; i < st.records.size(); i++) {
      const ExifRecord &r = st.records[i];
      char nb[64];
      append_csv_field(data, r.path.c_str());
      snprintf(nb, sizeof(nb), ",%llu,", (unsigned long long)r.size);
      data += nb;
      append_csv_field(data, r.fmt.c_str());
      data.push_back(',');
      append_csv_field(data, r.status.c_str());
      data.push_back(',');
      append_csv_field(data, r.best_date().c_str());
      data.push_back(',');
      append_csv_field(data, r.make.c_str());
      data.push_back(',');
      append_csv_field(data, r.model.c_str());
      data.push_back(',');
      if (r.orientation > 0) {
        snprintf(nb, sizeof(nb), "%d", r.orientation);
        data += nb;
      }
      data.push_back(',');
      if (r.width > 0) {
        snprintf(nb, sizeof(nb), "%u", r.width);
        data += nb;
      }
      data.push_back(',');
      if (r.height > 0) {
        snprintf(nb, sizeof(nb), "%u", r.height);
        data += nb;
      }
      data.push_back(',');
      data += r.gps_present ? "true" : "false";
      if (st.gps) {
        data.push_back(',');
        if (r.has_gps_lat) {
          snprintf(nb, sizeof(nb), "%.6f", r.gps_lat);
          data += nb;
        }
        data.push_back(',');
        if (r.has_gps_lon) {
          snprintf(nb, sizeof(nb), "%.6f", r.gps_lon);
          data += nb;
        }
        data.push_back(',');
        if (r.has_gps_alt) {
          snprintf(nb, sizeof(nb), "%.2f", r.gps_alt);
          data += nb;
        }
        data.push_back(',');
        append_csv_field(data, r.gps_date.c_str());
        data.push_back(',');
        append_csv_field(data, r.gps_time.c_str());
      }
      snprintf(nb, sizeof(nb), ",%s,%s,%s,%s,%s,%llu",
               r.has_xmp ? "true" : "false",
               r.has_icc ? "true" : "false",
               r.has_comment ? "true" : "false",
               r.has_thumb ? "true" : "false",
               r.has_anim ? "true" : "false",
               (unsigned long long)r.metadata_bytes);
      data += nb;
      data.push_back('\n');
    }
  } else {
    for (size_t i = 0; i < st.records.size(); i++) {
      const ExifRecord &r = st.records[i];
      char nb[64];
      data += "{\"path\":";
      append_json_str(data, r.path.c_str());
      snprintf(nb, sizeof(nb), ",\"size\":%llu", (unsigned long long)r.size);
      data += nb;
      if (!r.fmt.empty()) {
        data += ",\"fmt\":";
        append_json_str(data, r.fmt.c_str());
      }
      data += ",\"status\":";
      append_json_str(data, r.status.c_str());
      if (!r.date_original.empty()) {
        data += ",\"date_original\":";
        append_json_str(data, r.date_original.c_str());
      }
      if (!r.date_digitized.empty()) {
        data += ",\"date_digitized\":";
        append_json_str(data, r.date_digitized.c_str());
      }
      if (!r.date_file.empty()) {
        data += ",\"date_file\":";
        append_json_str(data, r.date_file.c_str());
      }
      if (!r.make.empty()) {
        data += ",\"make\":";
        append_json_str(data, r.make.c_str());
      }
      if (!r.model.empty()) {
        data += ",\"model\":";
        append_json_str(data, r.model.c_str());
      }
      if (r.orientation > 0) {
        snprintf(nb, sizeof(nb), ",\"orientation\":%d", r.orientation);
        data += nb;
      }
      if (r.width > 0) {
        snprintf(nb, sizeof(nb), ",\"width\":%u", r.width);
        data += nb;
      }
      if (r.height > 0) {
        snprintf(nb, sizeof(nb), ",\"height\":%u", r.height);
        data += nb;
      }
      if (r.has_stream_dims && r.has_exif_dims &&
          (r.exif_width != r.width || r.exif_height != r.height)) {
        snprintf(nb, sizeof(nb), ",\"exif_width\":%u,\"exif_height\":%u",
                 r.exif_width, r.exif_height);
        data += nb;
      }
      if (r.status != "no_source") {
        data += r.gps_present ? ",\"gps_present\":true" : ",\"gps_present\":false";
        if (r.has_xmp)
          data += ",\"has_xmp\":true";
        if (r.has_icc)
          data += ",\"has_icc\":true";
        if (r.has_comment)
          data += ",\"has_comment\":true";
        if (r.has_thumb)
          data += ",\"has_thumb\":true";
        if (r.has_anim)
          data += ",\"has_anim\":true";
        if (r.metadata_bytes > 0) {
          snprintf(nb, sizeof(nb), ",\"metadata_bytes\":%llu",
                   (unsigned long long)r.metadata_bytes);
          data += nb;
        }
        if (st.gps && r.gps_present) {
          if (r.has_gps_lat) {
            snprintf(nb, sizeof(nb), ",\"gps_lat\":%.6f", r.gps_lat);
            data += nb;
          }
          if (r.has_gps_lon) {
            snprintf(nb, sizeof(nb), ",\"gps_lon\":%.6f", r.gps_lon);
            data += nb;
          }
          if (r.has_gps_alt) {
            snprintf(nb, sizeof(nb), ",\"gps_alt\":%.2f", r.gps_alt);
            data += nb;
          }
          if (!r.gps_date.empty()) {
            data += ",\"gps_date\":";
            append_json_str(data, r.gps_date.c_str());
          }
          if (!r.gps_time.empty()) {
            data += ",\"gps_time\":";
            append_json_str(data, r.gps_time.c_str());
          }
        }
      }
      if (!r.error.empty()) {
        data += ",\"error\":";
        append_json_str(data, r.error.c_str());
      }
      data += "}\n";
    }
    char sb[384];
    snprintf(sb, sizeof(sb),
             "{\"record\":\"summary\",\"files\":%llu,\"images\":%llu,"
             "\"with_exif\":%llu,\"no_exif\":%llu,\"no_source\":%llu,"
             "\"errors\":%llu,\"with_gps\":%llu,\"with_xmp\":%llu,"
             "\"with_icc\":%llu,\"with_comment\":%llu,\"with_thumb\":%llu,"
             "\"with_anim\":%llu,\"metadata_bytes\":%llu,\"gps_enabled\":%s}\n",
             (unsigned long long)st.total_files,
             (unsigned long long)st.images_seen,
             (unsigned long long)st.with_exif, (unsigned long long)st.no_exif,
             (unsigned long long)st.no_source, (unsigned long long)st.errors,
             (unsigned long long)st.with_gps, (unsigned long long)st.with_xmp,
             (unsigned long long)st.with_icc, (unsigned long long)st.with_comment,
             (unsigned long long)st.with_thumb, (unsigned long long)st.with_anim,
             (unsigned long long)st.total_meta_bytes,
             st.gps ? "true" : "false");
    data += sb;
  }

  if (!write_all_atomic(dst, data)) {
    std::string err = "cannot write exif catalog: " + dst;
    cb(inst, FPM_CB_LOG, (void *)err.c_str(), st.soft ? FPM_LOG_WARN : FPM_LOG_ERROR);
    return st.soft ? FPM_ERROR_SOFT : FPM_ERROR_IO;
  }
  return rc;
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    ExifState &st = states()[instance];
    st = ExifState();
    callback(instance, FPM_CB_SET_ID, (void *)"exif", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.1.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Zero-dependency JPEG/PNG/TIFF/WebP/GIF metadata & EXIF auditor",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=exif[:opt1,opt2,...]\n  out=<path>          Report path (default: <archive>.exif.jsonl/.csv)\n  fmt=jsonl|csv       Output format\n  gps=0|1             Include GPS coordinates (default: 0)\n  thumb=0|1           Report thumbnail IFD1 presence\n  list=<path>         Export @listfile of files with metadata\n  fail=off|gps|meta   Abort PRE_ADD on GPS or metadata presence\n  maxread=<bytes>     Header scan limit; dry_run=0|1, stem=0|1, soft=0|1", 0);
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
    ExifState &st = states()[instance];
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
    ExifState &st = states()[instance];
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
      std::string rel_l = lower_ascii(rel_c);
      if (!e->disk_path || e->disk_path[0] == '\0') {
        if (is_image_ext(rel_l)) {
          ExifRecord rec;
          rec.path = rel_c;
          rec.size = e->size;
          rec.fmt = ext_fmt_hint(rel_l);
          rec.status = "no_source";
          st.images_seen++;
          st.no_source++;
          st.records.push_back(rec);
        }
      } else {
        ExifRecord rec;
        if (inspect_file(st, e->disk_path, rel_c, rel_l, e->size, rec)) {
          st.images_seen++;
          if (rec.status == "ok")
            st.with_exif++;
          else if (rec.status == "no_exif")
            st.no_exif++;
          else
            st.errors++;
          if (rec.gps_present)
            st.with_gps++;
          if (rec.has_xmp)
            st.with_xmp++;
          if (rec.has_icc)
            st.with_icc++;
          if (rec.has_comment)
            st.with_comment++;
          if (rec.has_thumb)
            st.with_thumb++;
          if (rec.has_anim)
            st.with_anim++;
          st.total_meta_bytes += rec.metadata_bytes;
          if ((st.fail_mode == FAIL_GPS && rec.gps_present) ||
              (st.fail_mode == FAIL_META && rec.has_meta()))
            st.policy_failed = true;
          if (rec.status == "error") {
            std::string w = rel_c;
            w += ": ";
            w += rec.error;
            callback(instance, FPM_CB_LOG, (void *)w.c_str(), FPM_LOG_WARN);
          }
          st.records.push_back(rec);
        }
      }
    }

    if (e->stage == FPM_STAGE_PRE_ADD && st.policy_failed &&
        (st.expected_entries == 0 || st.seen_entries >= st.expected_entries)) {
      std::string msg = std::string("exif privacy policy failed (fail=") +
                        (st.fail_mode == FAIL_GPS ? "gps" : "meta") +
                        "); aborting before archive write";
      callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_ERROR);
      return FPM_ACTION_ABORT;
    }
    if (e->stage == FPM_STAGE_PRE_ADD && st.dry_run &&
        st.expected_entries > 0 && st.seen_entries >= st.expected_entries) {
      return FPM_ACTION_STOP;
    }
    return FPM_ACTION_ALLOW;
  }

  case FPM_ARCHIVE_END: {
    ExifState &st = states()[instance];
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
