/*
 * fpm-dicom - FreeArc Plugin Module (FPM) for privacy-safe DICOM cataloging
 *
 * Zero-dependency Part 10 DICOM header parser (checks "DICM" at offset 128,
 * stops before PixelData 7FE0,0010 / FloatPixelData 7FE0,0008 /
 * DoubleFloatPixelData 7FE0,0009, never loads pixel buffers):
 *   - Group 0002 (File Meta Information): always Explicit VR Little Endian.
 *   - Dataset syntax switching via TransferSyntaxUID (0002,0010):
 *       * Explicit VR Little Endian (default & encapsulated JPEG/J2K/JLS/RLE)
 *       * Implicit VR Little Endian (1.2.840.10008.1.2)
 *       * Explicit VR Big Endian (1.2.840.10008.1.2.2)
 *       * Deflated Explicit VR LE (1.2.840.10008.1.2.1.99) -> reports
 *         status="deflated_unsupported" while preserving group 0002 metadata
 *   - Handles all 32-bit length Explicit VRs (OB/OD/OF/OL/OV/OW/SQ/SV/UC/UN/
 *     UR/UT/UV) and bounded recursive skipping of undefined-length sequences
 *     (0xFFFFFFFF ... FFFE,E0DD / FFFE,E00D).
 *   - Compiled tag whitelist: skips all non-whitelisted elements (including
 *     overlays 60xx,3000, curves 50xx,3000, free-text fields like
 *     StudyDescription/InstitutionName/ReferringPhysicianName, and private
 *     tags) via 64-bit fseeko/_fseeki64.
 *
 * Privacy defaults:
 *   - pii=0 (default): strictly skips Patient group (0010,*) and
 *     AccessionNumber (0008,0050).
 *   - pii=1 (explicit): logs a warning and includes PatientID, PatientName,
 *     PatientBirthDate, and AccessionNumber.
 *   - hashuid=1 (default): hashes StudyInstanceUID and SeriesInstanceUID using
 *     SHA-256 (fpm/common/sha256.h) with optional salt=<str> pseudonymization.
 *     NOTE: unsalted SHA-256 is a pseudonym for grouping, not certified
 *     anonymization; StudyDate/SeriesDate may also be quasi-identifiers.
 *
 * Stages:
 *   - PRE_ADD (supports dry_run=1 clean stop before writing any archive)
 *   - ADD (deduped after PRE_ADD; on m/M host emits FPM before unlink)
 *   - LIST (disk_path empty -> emits path, size, status="no_source")
 *
 * Options (via --fpm=dicom:<opt1>,<opt2>... or ';' separated):
 *   pii=0|1         Include Patient group + AccessionNumber (default: 0)
 *   hashuid=1|0     SHA-256 hash Study/Series Instance UIDs (default: 1)
 *   salt=<str>      Optional salt mixed into UID hashes ("<salt>:<uid>")
 *   out=<path>      Explicit JSONL output path, or none/- for log-only
 *   stem=1|0        Override --checksum-stem for default sidecar name
 *   maxread=<size>  Max metadata bytes read per file (default: 1m, 4k..16m)
 *   dry_run=0|1     Stop cleanly in PRE_ADD before archiving (default: 0)
 *   soft=1|0        Warn instead of failing on sidecar I/O error (default: 1)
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
#include <unistd.h>
#endif

#include "../common/sha256.h"
#include "../fpm.h"

namespace {

static const uint64_t kDefaultMaxRead = 1024ULL * 1024ULL;
static const uint64_t kMinMaxRead = 4096ULL;
static const uint64_t kHardMaxRead = 16ULL * 1024ULL * 1024ULL;
static const uint32_t kMaxTagValueBytes = 4096U;
static const int kMaxSeqDepth = 8;
static const uint32_t kMaxElements = 65536U;
static const size_t kMaxSeriesSummary = 1000U;

struct DicomRecord {
  std::string path;
  uint64_t size;
  std::string status; /* "ok", "deflated_unsupported", "no_source", "error" */
  std::string error;

  std::string transfer_syntax_uid;
  std::string transfer_syntax_name;
  int pixel_compressed; /* -1 unknown, 0 false, 1 true */
  std::string sop_class_uid;
  std::string modality;
  std::string study_date;
  std::string series_date;
  std::string series_number;
  std::string photometric;
  std::string study_uid;  /* raw during parse; cleared if hashuid=1 */
  std::string series_uid; /* raw during parse; cleared if hashuid=1 */
  std::string study_key;  /* hashed or raw per hashuid */
  std::string series_key; /* hashed or raw per hashuid */
  bool has_rows;
  uint32_t rows;
  bool has_cols;
  uint32_t cols;
  bool has_bits;
  uint32_t bits_allocated;
  bool has_frames;
  uint64_t frames;

  /* pii=1 only */
  std::string patient_id;
  std::string patient_name;
  std::string patient_birth_date;
  std::string accession_number;

  DicomRecord()
      : size(0), pixel_compressed(-1), has_rows(false), rows(0),
        has_cols(false), cols(0), has_bits(false), bits_allocated(0),
        has_frames(false), frames(0) {}
};

struct BucketStat {
  uint64_t files;
  uint64_t bytes;
  BucketStat() : files(0), bytes(0) {}
};

struct SeriesAgg {
  std::string study_key;
  std::string modality;
  uint64_t files;
  uint64_t frames;
  SeriesAgg() : files(0), frames(0) {}
};

struct DicomState {
  bool pii;
  bool hash_uid;
  bool dry_run;
  bool soft;
  int stem_override;
  uint64_t max_read;
  std::string salt;
  std::string out_path;

  /* Per-run state */
  std::string archive_path;
  bool archive_stem_flag;
  uint64_t expected_entries;
  uint64_t seen_entries;
  bool seen_pre_add;
  uint64_t total_files;
  uint64_t dicom_files;
  uint64_t ok_count;
  uint64_t deflated_count;
  uint64_t no_source_count;
  uint64_t error_count;
  std::vector<DicomRecord> records;

  DicomState()
      : pii(false), hash_uid(true), dry_run(false), soft(true),
        stem_override(-1), max_read(kDefaultMaxRead), archive_stem_flag(false),
        expected_entries(0), seen_entries(0), seen_pre_add(false),
        total_files(0), dicom_files(0), ok_count(0), deflated_count(0),
        no_source_count(0), error_count(0) {}

  void reset_run() {
    archive_path.clear();
    archive_stem_flag = false;
    expected_entries = 0;
    seen_entries = 0;
    seen_pre_add = false;
    total_files = 0;
    dicom_files = 0;
    ok_count = 0;
    deflated_count = 0;
    no_source_count = 0;
    error_count = 0;
    records.clear();
  }
};

/* Heap-allocated per-instance state (no static destructors; safe with dlopen). */
static std::map<void *, DicomState> *g_states = NULL;

static std::map<void *, DicomState> &states() {
  if (!g_states)
    g_states = new std::map<void *, DicomState>();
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

static bool is_dicom_ext(const std::string &rel_l) {
  return has_suffix(rel_l, ".dcm") || has_suffix(rel_l, ".dicom");
}

static uint16_t u16_en(const uint8_t *p, bool be) {
  return be ? (uint16_t)(((uint16_t)p[0] << 8) | p[1])
            : (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t u32_en(const uint8_t *p, bool be) {
  return be ? (((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
               ((uint32_t)p[2] << 8) | p[3])
            : ((uint32_t)p[0] | ((uint32_t)p[1] << 8) |
               ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
}

static bool is_vr_len32(const char vr[2]) {
  return (vr[0] == 'O' &&
          (vr[1] == 'B' || vr[1] == 'D' || vr[1] == 'F' || vr[1] == 'L' ||
           vr[1] == 'V' || vr[1] == 'W')) ||
         (vr[0] == 'S' && (vr[1] == 'Q' || vr[1] == 'V')) ||
         (vr[0] == 'U' && (vr[1] == 'C' || vr[1] == 'N' || vr[1] == 'R' ||
                           vr[1] == 'T' || vr[1] == 'V'));
}

/* Sanitizes DICOM strings to valid UTF-8 (handles ASCII, UTF-8, and upgrades
 * isolated ISO-8859-1 bytes to UTF-8 so JSONL always parses cleanly). */
static std::string sanitize_dicom_str(const uint8_t *raw, size_t len) {
  while (len > 0 && (raw[len - 1] == 0 || raw[len - 1] == ' '))
    len--;
  size_t start = 0;
  while (start < len && raw[start] == ' ')
    start++;
  std::string out;
  out.reserve(len - start);
  size_t i = start;
  while (i < len) {
    uint8_t c = raw[i];
    if (c == 0)
      break;
    if (c < 0x20 || c == 0x7f) {
      i++;
      continue;
    }
    if (c < 0x80) {
      out.push_back((char)c);
      i++;
      continue;
    }
    /* Check if valid UTF-8 multi-byte sequence */
    if ((c & 0xE0) == 0xC0 && i + 1 < len && (raw[i + 1] & 0xC0) == 0x80 &&
        c >= 0xC2) {
      out.push_back((char)c);
      out.push_back((char)raw[i + 1]);
      i += 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < len &&
               (raw[i + 1] & 0xC0) == 0x80 && (raw[i + 2] & 0xC0) == 0x80) {
      out.push_back((char)c);
      out.push_back((char)raw[i + 1]);
      out.push_back((char)raw[i + 2]);
      i += 3;
    } else if ((c & 0xF8) == 0xF0 && i + 3 < len &&
               (raw[i + 1] & 0xC0) == 0x80 && (raw[i + 2] & 0xC0) == 0x80 &&
               (raw[i + 3] & 0xC0) == 0x80) {
      out.push_back((char)c);
      out.push_back((char)raw[i + 1]);
      out.push_back((char)raw[i + 2]);
      out.push_back((char)raw[i + 3]);
      i += 4;
    } else {
      /* Treat isolated high byte as Latin-1 (ISO_IR 100) */
      out.push_back((char)(0xC0 | (c >> 6)));
      out.push_back((char)(0x80 | (c & 0x3F)));
      i++;
    }
  }
  return out;
}

static std::string hash_uid_sha256(const std::string &uid,
                                   const std::string &salt) {
  fpm_sha256::Sha256Hasher h;
  h.reset();
  if (!salt.empty()) {
    h.update((const uint8_t *)salt.data(), salt.size());
    uint8_t sep = ':';
    h.update(&sep, 1);
  }
  h.update((const uint8_t *)uid.data(), uid.size());
  uint8_t dig[32];
  h.finalize(dig);
  static const char kHex[] = "0123456789abcdef";
  std::string out(64, '0');
  for (int i = 0; i < 32; i++) {
    out[i * 2] = kHex[(dig[i] >> 4) & 0xF];
    out[i * 2 + 1] = kHex[dig[i] & 0xF];
  }
  return out;
}

static void describe_transfer_syntax(const std::string &uid, std::string &name,
                                     int &compressed) {
  compressed = -1;
  if (uid == "1.2.840.10008.1.2") {
    name = "implicit_vr_le";
    compressed = 0;
  } else if (uid == "1.2.840.10008.1.2.1") {
    name = "explicit_vr_le";
    compressed = 0;
  } else if (uid == "1.2.840.10008.1.2.2") {
    name = "explicit_vr_be";
    compressed = 0;
  } else if (uid == "1.2.840.10008.1.2.1.99") {
    name = "deflated_explicit_vr_le";
    compressed = 1;
  } else if (uid == "1.2.840.10008.1.2.4.50") {
    name = "jpeg_baseline";
    compressed = 1;
  } else if (uid == "1.2.840.10008.1.2.4.51") {
    name = "jpeg_extended";
    compressed = 1;
  } else if (uid == "1.2.840.10008.1.2.4.57") {
    name = "jpeg_lossless_p14";
    compressed = 1;
  } else if (uid == "1.2.840.10008.1.2.4.70") {
    name = "jpeg_lossless_sv1";
    compressed = 1;
  } else if (uid == "1.2.840.10008.1.2.4.80") {
    name = "jpeg_ls_lossless";
    compressed = 1;
  } else if (uid == "1.2.840.10008.1.2.4.81") {
    name = "jpeg_ls_lossy";
    compressed = 1;
  } else if (uid == "1.2.840.10008.1.2.4.90") {
    name = "jpeg2000_lossless";
    compressed = 1;
  } else if (uid == "1.2.840.10008.1.2.4.91") {
    name = "jpeg2000";
    compressed = 1;
  } else if (uid == "1.2.840.10008.1.2.4.201") {
    name = "htj2k_lossless";
    compressed = 1;
  } else if (uid == "1.2.840.10008.1.2.4.202") {
    name = "htj2k_lossless_rpcl";
    compressed = 1;
  } else if (uid == "1.2.840.10008.1.2.4.203") {
    name = "htj2k";
    compressed = 1;
  } else if (uid == "1.2.840.10008.1.2.5") {
    name = "rle_lossless";
    compressed = 1;
  } else {
    name = "unknown";
    compressed = -1;
  }
}

struct ReadCtx {
  FILE *fp;
  uint64_t fsz;
  uint64_t used;
  uint64_t max_read;
  uint32_t elems;
  ReadCtx(FILE *f, uint64_t sz, uint64_t mr)
      : fp(f), fsz(sz), used(0), max_read(mr), elems(0) {}

  bool read_exact(uint8_t *dst, size_t n) {
    if (n == 0)
      return true;
    if (used > max_read || n > max_read - used)
      return false;
    int64_t cur = tell64(fp);
    if (cur < 0 || (uint64_t)cur > fsz || n > fsz - (uint64_t)cur)
      return false;
    used += n;
    return fread(dst, 1, n, fp) == n;
  }

  bool skip_bytes(uint64_t n) {
    if (n == 0)
      return true;
    int64_t cur = tell64(fp);
    if (cur < 0 || (uint64_t)cur > fsz || n > fsz - (uint64_t)cur)
      return false;
    return seek64(fp, cur + (int64_t)n, SEEK_SET) == 0;
  }
};

static bool read_elem_len(ReadCtx &ctx, bool implicit_vr, bool be, char vr[2],
                          uint32_t &out_len) {
  if (implicit_vr) {
    vr[0] = 0;
    vr[1] = 0;
    uint8_t lb[4];
    if (!ctx.read_exact(lb, 4))
      return false;
    out_len = u32_en(lb, be);
    return true;
  }
  uint8_t vrb[2];
  if (!ctx.read_exact(vrb, 2))
    return false;
  vr[0] = (char)vrb[0];
  vr[1] = (char)vrb[1];
  if (is_vr_len32(vr)) {
    uint8_t lb[6];
    if (!ctx.read_exact(lb, 6))
      return false;
    out_len = u32_en(lb + 2, be);
  } else {
    uint8_t lb[2];
    if (!ctx.read_exact(lb, 2))
      return false;
    out_len = u16_en(lb, be);
  }
  return true;
}

static bool skip_undefined_seq(ReadCtx &ctx, bool implicit_vr, bool be,
                               int depth, bool is_item) {
  if (depth >= kMaxSeqDepth)
    return false;
  for (;;) {
    if (++ctx.elems > kMaxElements)
      return false;
    uint8_t tagb[4];
    if (!ctx.read_exact(tagb, 4))
      return false;
    uint16_t grp = u16_en(tagb, be);
    uint16_t el = u16_en(tagb + 2, be);
    if (grp == 0xFFFE) {
      uint8_t lb[4];
      if (!ctx.read_exact(lb, 4))
        return false;
      uint32_t ilen = u32_en(lb, be);
      if (el == 0xE0DD) /* Sequence Delimitation Item */
        return !is_item;
      if (el == 0xE00D) /* Item Delimitation Item */
        return is_item;
      if (el == 0xE000) { /* Item */
        if (ilen == 0xFFFFFFFFU) {
          if (!skip_undefined_seq(ctx, implicit_vr, be, depth + 1, true))
            return false;
        } else {
          if (!ctx.skip_bytes(ilen))
            return false;
        }
        continue;
      }
      if (ilen != 0xFFFFFFFFU && !ctx.skip_bytes(ilen))
        return false;
      continue;
    }
    char vr[2];
    uint32_t vlen = 0;
    if (!read_elem_len(ctx, implicit_vr, be, vr, vlen))
      return false;
    if (vlen == 0xFFFFFFFFU) {
      if (!skip_undefined_seq(ctx, implicit_vr, be, depth + 1, false))
        return false;
    } else {
      if (!ctx.skip_bytes(vlen))
        return false;
    }
  }
}

static bool is_whitelisted_tag(uint16_t grp, uint16_t el, bool allow_pii) {
  if (grp == 0x0002)
    return el == 0x0002 || el == 0x0010;
  if (grp == 0x0008)
    return el == 0x0016 || el == 0x0020 || el == 0x0021 || el == 0x0060 ||
           (allow_pii && el == 0x0050);
  if (grp == 0x0010)
    return allow_pii && (el == 0x0010 || el == 0x0020 || el == 0x0030);
  if (grp == 0x0020)
    return el == 0x000D || el == 0x000E || el == 0x0011;
  if (grp == 0x0028)
    return el == 0x0004 || el == 0x0008 || el == 0x0010 || el == 0x0011 ||
           el == 0x0100;
  return false;
}

static bool parse_dicom_file(const DicomState &st, const char *disk_path,
                             const char *rel_c, const std::string &rel_l,
                             uint64_t size, DicomRecord &rec) {
  rec = DicomRecord();
  rec.path = rel_c ? rel_c : "";
  rec.size = size;

  FILE *fp = open_utf8(disk_path, "rb");
  if (!fp) {
    if (!is_dicom_ext(rel_l))
      return false;
    rec.status = "error";
    rec.error = "cannot open file";
    return true;
  }

  if (seek64(fp, 0, SEEK_END) != 0) {
    fclose(fp);
    if (!is_dicom_ext(rel_l))
      return false;
    rec.status = "error";
    rec.error = "cannot stat file size";
    return true;
  }
  int64_t fsz_s = tell64(fp);
  uint64_t fsz = (fsz_s > 0) ? (uint64_t)fsz_s : 0;

  if (fsz < 132) {
    fclose(fp);
    if (!is_dicom_ext(rel_l))
      return false;
    rec.status = "error";
    rec.error = "truncated DICOM preamble (<132 bytes)";
    return true;
  }

  uint8_t magic[4];
  if (seek64(fp, 128, SEEK_SET) != 0 || fread(magic, 1, 4, fp) != 4 ||
      memcmp(magic, "DICM", 4) != 0) {
    fclose(fp);
    if (!is_dicom_ext(rel_l))
      return false;
    rec.status = "error";
    rec.error = "missing DICM magic at offset 128";
    return true;
  }

  ReadCtx ctx(fp, fsz, st.max_read);
  bool in_meta = true;
  bool implicit_vr = false;
  bool be = false;
  bool deflated = false;
  bool parsed_any = false;
  std::string err;

  while ((uint64_t)tell64(fp) < fsz) {
    if (++ctx.elems > kMaxElements) {
      err = "element count limit exceeded";
      break;
    }
    int64_t tag_pos = tell64(fp);
    if (tag_pos < 0 || (uint64_t)tag_pos + 4 > fsz)
      break;

    if (in_meta) {
      /* Group 0002 is always Explicit VR LE; peek group LE to detect switch. */
      uint8_t gbuf[2];
      if (!ctx.read_exact(gbuf, 2)) {
        err = "truncated tag group";
        break;
      }
      uint16_t grp_le = u16_en(gbuf, false);
      if (grp_le != 0x0002) {
        in_meta = false;
        describe_transfer_syntax(rec.transfer_syntax_uid,
                                 rec.transfer_syntax_name,
                                 rec.pixel_compressed);
        if (rec.transfer_syntax_uid == "1.2.840.10008.1.2") {
          implicit_vr = true;
          be = false;
        } else if (rec.transfer_syntax_uid == "1.2.840.10008.1.2.2") {
          implicit_vr = false;
          be = true;
        } else if (rec.transfer_syntax_uid == "1.2.840.10008.1.2.1.99") {
          deflated = true;
          break;
        } else {
          implicit_vr = false;
          be = false;
        }
        /* Rewind 2 bytes so the tag is read with the active endianness. */
        if (seek64(fp, tag_pos, SEEK_SET) != 0) {
          err = "seek failed switching transfer syntax";
          break;
        }
        continue;
      }
      uint8_t ebuf[2];
      if (!ctx.read_exact(ebuf, 2)) {
        err = "truncated meta tag element";
        break;
      }
      uint16_t grp = 0x0002;
      uint16_t el = u16_en(ebuf, false);
      char vr[2];
      uint32_t vlen = 0;
      if (!read_elem_len(ctx, false, false, vr, vlen)) {
        err = "truncated meta element header";
        break;
      }
      if (vlen == 0xFFFFFFFFU) {
        if (!skip_undefined_seq(ctx, false, false, 0, false)) {
          err = "invalid meta sequence";
          break;
        }
        continue;
      }
      if (!is_whitelisted_tag(grp, el, false) || vlen > kMaxTagValueBytes) {
        if (!ctx.skip_bytes(vlen)) {
          err = "truncated meta value";
          break;
        }
        continue;
      }
      std::vector<uint8_t> val(vlen);
      if (vlen > 0 && !ctx.read_exact(&val[0], vlen)) {
        err = "truncated meta value";
        break;
      }
      parsed_any = true;
      std::string sv = vlen ? sanitize_dicom_str(&val[0], vlen) : "";
      if (el == 0x0002 && !sv.empty() && rec.sop_class_uid.empty())
        rec.sop_class_uid = sv;
      else if (el == 0x0010 && !sv.empty())
        rec.transfer_syntax_uid = sv;
      continue;
    }

    uint8_t tagb[4];
    if (!ctx.read_exact(tagb, 4)) {
      err = "truncated dataset tag";
      break;
    }
    uint16_t grp = u16_en(tagb, be);
    uint16_t el = u16_en(tagb + 2, be);

    /* Stop immediately before PixelData / FloatPixelData / DoubleFloatPixelData. */
    if ((grp == 0x7FE0 && (el == 0x0008 || el == 0x0009 || el == 0x0010)) ||
        grp > 0x7FE0) {
      break;
    }

    char vr[2];
    uint32_t vlen = 0;
    if (!read_elem_len(ctx, implicit_vr, be, vr, vlen)) {
      err = "truncated dataset element header";
      break;
    }
    if (vlen == 0xFFFFFFFFU) {
      if (!skip_undefined_seq(ctx, implicit_vr, be, 0, false)) {
        err = "invalid or deeply nested sequence";
        break;
      }
      continue;
    }
    if (!is_whitelisted_tag(grp, el, st.pii) || vlen > kMaxTagValueBytes) {
      if (!ctx.skip_bytes(vlen)) {
        err = "truncated dataset value";
        break;
      }
      continue;
    }
    std::vector<uint8_t> val(vlen);
    if (vlen > 0 && !ctx.read_exact(&val[0], vlen)) {
      err = "truncated dataset value";
      break;
    }
    parsed_any = true;
    uint32_t tag = ((uint32_t)grp << 16) | el;
    switch (tag) {
    case 0x00080016: {
      std::string sv = vlen ? sanitize_dicom_str(&val[0], vlen) : "";
      if (!sv.empty())
        rec.sop_class_uid = sv;
      break;
    }
    case 0x00080020:
      rec.study_date = vlen ? sanitize_dicom_str(&val[0], vlen) : "";
      break;
    case 0x00080021:
      rec.series_date = vlen ? sanitize_dicom_str(&val[0], vlen) : "";
      break;
    case 0x00080050:
      if (st.pii)
        rec.accession_number = vlen ? sanitize_dicom_str(&val[0], vlen) : "";
      break;
    case 0x00080060:
      rec.modality = vlen ? sanitize_dicom_str(&val[0], vlen) : "";
      break;
    case 0x00100010:
      if (st.pii)
        rec.patient_name = vlen ? sanitize_dicom_str(&val[0], vlen) : "";
      break;
    case 0x00100020:
      if (st.pii)
        rec.patient_id = vlen ? sanitize_dicom_str(&val[0], vlen) : "";
      break;
    case 0x00100030:
      if (st.pii)
        rec.patient_birth_date = vlen ? sanitize_dicom_str(&val[0], vlen) : "";
      break;
    case 0x0020000D:
      rec.study_uid = vlen ? sanitize_dicom_str(&val[0], vlen) : "";
      break;
    case 0x0020000E:
      rec.series_uid = vlen ? sanitize_dicom_str(&val[0], vlen) : "";
      break;
    case 0x00200011:
      rec.series_number = vlen ? sanitize_dicom_str(&val[0], vlen) : "";
      break;
    case 0x00280004:
      rec.photometric = vlen ? sanitize_dicom_str(&val[0], vlen) : "";
      break;
    case 0x00280008: {
      std::string sv = vlen ? sanitize_dicom_str(&val[0], vlen) : "";
      if (!sv.empty()) {
        char *endp = NULL;
        unsigned long long fv = strtoull(sv.c_str(), &endp, 10);
        if (endp && endp != sv.c_str() && fv > 0) {
          rec.has_frames = true;
          rec.frames = (uint64_t)fv;
        }
      }
      break;
    }
    case 0x00280010:
      if (vlen >= 2) {
        rec.has_rows = true;
        rec.rows = u16_en(&val[0], be);
      }
      break;
    case 0x00280011:
      if (vlen >= 2) {
        rec.has_cols = true;
        rec.cols = u16_en(&val[0], be);
      }
      break;
    case 0x00280100:
      if (vlen >= 2) {
        rec.has_bits = true;
        rec.bits_allocated = u16_en(&val[0], be);
      }
      break;
    default:
      break;
    }
  }

  fclose(fp);

  if (in_meta && !rec.transfer_syntax_uid.empty())
    describe_transfer_syntax(rec.transfer_syntax_uid, rec.transfer_syntax_name,
                             rec.pixel_compressed);

  if (!rec.study_uid.empty()) {
    rec.study_key = st.hash_uid ? hash_uid_sha256(rec.study_uid, st.salt)
                                : rec.study_uid;
    if (st.hash_uid)
      rec.study_uid.clear();
  }
  if (!rec.series_uid.empty()) {
    rec.series_key = st.hash_uid ? hash_uid_sha256(rec.series_uid, st.salt)
                                 : rec.series_uid;
    if (st.hash_uid)
      rec.series_uid.clear();
  }

  if (deflated) {
    rec.status = "deflated_unsupported";
  } else if (!err.empty() && !parsed_any) {
    rec.status = "error";
    rec.error = err;
  } else if (!err.empty()) {
    rec.status = "ok";
    rec.error = err; /* partial metadata preserved */
  } else {
    rec.status = "ok";
  }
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

static bool parse_params(const char *params, DicomState &st, std::string &err) {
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
      if (tok == "pii") {
        st.pii = true;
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
    if (k == "pii") {
      if (!parse_bool(v, st.pii)) {
        err = "invalid pii value (expected 0|1)";
        return false;
      }
    } else if (k == "hashuid") {
      if (!parse_bool(v, st.hash_uid)) {
        err = "invalid hashuid value (expected 0|1)";
        return false;
      }
    } else if (k == "salt") {
      st.salt = v;
    } else if (k == "out") {
      st.out_path = v;
    } else if (k == "stem") {
      if (!parse_bool(v, b)) {
        err = "invalid stem value (expected 0|1)";
        return false;
      }
      st.stem_override = b ? 1 : 0;
    } else if (k == "maxread") {
      if (!parse_size(v, st.max_read)) {
        err = "invalid maxread value (expected 4k..16m)";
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

static std::string resolve_out_path(const DicomState &st) {
  if (st.out_path == "none" || st.out_path == "-")
    return "";
  if (!st.out_path.empty())
    return st.out_path;
  bool use_stem = (st.stem_override >= 0) ? (st.stem_override != 0)
                                          : st.archive_stem_flag;
  std::string base = st.archive_path.empty() ? "archive" : st.archive_path;
  if (use_stem)
    base = strip_arc_ext(base);
  return base + ".dicomcat.jsonl";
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

static int emit_report(const DicomState &st, FPM_CALLBACK cb, void *inst) {
  std::map<std::string, BucketStat> by_mod;
  std::map<std::string, uint64_t> by_date;
  std::map<std::string, std::set<std::string> > study_series;
  std::map<std::string, uint64_t> study_files;
  std::map<std::string, SeriesAgg> by_series;

  for (size_t i = 0; i < st.records.size(); i++) {
    const DicomRecord &r = st.records[i];
    if (!r.modality.empty()) {
      by_mod[r.modality].files++;
      by_mod[r.modality].bytes += r.size;
    }
    if (!r.study_date.empty())
      by_date[r.study_date]++;
    if (!r.study_key.empty()) {
      study_files[r.study_key]++;
      if (!r.series_key.empty())
        study_series[r.study_key].insert(r.series_key);
    }
    if (!r.series_key.empty()) {
      SeriesAgg &sa = by_series[r.series_key];
      sa.study_key = r.study_key;
      if (!r.modality.empty())
        sa.modality = r.modality;
      sa.files++;
      sa.frames += r.has_frames ? r.frames : 1ULL;
    }
  }

  char sum_buf[256];
  snprintf(sum_buf, sizeof(sum_buf),
           "dicom: %llu files (ok=%llu, deflated=%llu, no_source=%llu, errors=%llu, studies=%llu, series=%llu, pii=%d, hashuid=%d)",
           (unsigned long long)st.dicom_files, (unsigned long long)st.ok_count,
           (unsigned long long)st.deflated_count,
           (unsigned long long)st.no_source_count,
           (unsigned long long)st.error_count,
           (unsigned long long)study_files.size(),
           (unsigned long long)by_series.size(), st.pii ? 1 : 0,
           st.hash_uid ? 1 : 0);
  cb(inst, FPM_CB_LOG, sum_buf, FPM_LOG_INFO);

  std::string dst = resolve_out_path(st);
  if (dst.empty())
    return FPM_OK;

  std::string data;
  data.reserve(st.records.size() * 256 + 512);
  for (size_t i = 0; i < st.records.size(); i++) {
    const DicomRecord &r = st.records[i];
    char nb[64];
    data += "{\"path\":";
    append_json_str(data, r.path.c_str());
    snprintf(nb, sizeof(nb), ",\"size\":%llu,\"status\":",
             (unsigned long long)r.size);
    data += nb;
    append_json_str(data, r.status.c_str());
    if (!r.modality.empty()) {
      data += ",\"modality\":";
      append_json_str(data, r.modality.c_str());
    }
    if (!r.study_date.empty()) {
      data += ",\"study_date\":";
      append_json_str(data, r.study_date.c_str());
    }
    if (!r.series_date.empty()) {
      data += ",\"series_date\":";
      append_json_str(data, r.series_date.c_str());
    }
    if (!r.series_number.empty()) {
      data += ",\"series_number\":";
      append_json_str(data, r.series_number.c_str());
    }
    if (r.has_rows) {
      snprintf(nb, sizeof(nb), ",\"rows\":%u", r.rows);
      data += nb;
    }
    if (r.has_cols) {
      snprintf(nb, sizeof(nb), ",\"columns\":%u", r.cols);
      data += nb;
    }
    if (r.has_bits) {
      snprintf(nb, sizeof(nb), ",\"bits_allocated\":%u", r.bits_allocated);
      data += nb;
    }
    if (r.has_frames) {
      snprintf(nb, sizeof(nb), ",\"frames\":%llu", (unsigned long long)r.frames);
      data += nb;
    }
    if (!r.photometric.empty()) {
      data += ",\"photometric\":";
      append_json_str(data, r.photometric.c_str());
    }
    if (!r.sop_class_uid.empty()) {
      data += ",\"sop_class_uid\":";
      append_json_str(data, r.sop_class_uid.c_str());
    }
    if (!r.transfer_syntax_uid.empty()) {
      data += ",\"transfer_syntax_uid\":";
      append_json_str(data, r.transfer_syntax_uid.c_str());
      data += ",\"transfer_syntax\":";
      append_json_str(data, r.transfer_syntax_name.c_str());
      if (r.pixel_compressed >= 0)
        data += r.pixel_compressed ? ",\"pixel_compressed\":true"
                                   : ",\"pixel_compressed\":false";
    }
    if (!r.study_key.empty()) {
      data += st.hash_uid ? ",\"study_uid_hash\":" : ",\"study_uid\":";
      append_json_str(data, r.study_key.c_str());
    }
    if (!r.series_key.empty()) {
      data += st.hash_uid ? ",\"series_uid_hash\":" : ",\"series_uid\":";
      append_json_str(data, r.series_key.c_str());
    }
    if (st.pii) {
      if (!r.patient_id.empty()) {
        data += ",\"patient_id\":";
        append_json_str(data, r.patient_id.c_str());
      }
      if (!r.patient_name.empty()) {
        data += ",\"patient_name\":";
        append_json_str(data, r.patient_name.c_str());
      }
      if (!r.patient_birth_date.empty()) {
        data += ",\"patient_birth_date\":";
        append_json_str(data, r.patient_birth_date.c_str());
      }
      if (!r.accession_number.empty()) {
        data += ",\"accession_number\":";
        append_json_str(data, r.accession_number.c_str());
      }
    }
    if (!r.error.empty()) {
      data += ",\"error\":";
      append_json_str(data, r.error.c_str());
    }
    data += "}\n";
  }

  char sb[320];
  snprintf(sb, sizeof(sb),
           "{\"record\":\"summary\",\"files\":%llu,\"dicom_files\":%llu,"
           "\"ok\":%llu,\"deflated_unsupported\":%llu,\"no_source\":%llu,"
           "\"errors\":%llu,\"studies_count\":%llu,\"series_count\":%llu,"
           "\"pii_enabled\":%s,\"hashuid\":%s,\"salted\":%s,\"modalities\":{",
           (unsigned long long)st.total_files,
           (unsigned long long)st.dicom_files, (unsigned long long)st.ok_count,
           (unsigned long long)st.deflated_count,
           (unsigned long long)st.no_source_count,
           (unsigned long long)st.error_count,
           (unsigned long long)study_files.size(),
           (unsigned long long)by_series.size(), st.pii ? "true" : "false",
           st.hash_uid ? "true" : "false", st.salt.empty() ? "false" : "true");
  data += sb;
  bool first = true;
  for (std::map<std::string, BucketStat>::const_iterator it = by_mod.begin();
       it != by_mod.end(); ++it) {
    if (!first)
      data.push_back(',');
    first = false;
    append_json_str(data, it->first.c_str());
    snprintf(sb, sizeof(sb), ":{\"files\":%llu,\"bytes\":%llu}",
             (unsigned long long)it->second.files,
             (unsigned long long)it->second.bytes);
    data += sb;
  }
  data += "},\"study_dates\":{";
  first = true;
  for (std::map<std::string, uint64_t>::const_iterator it = by_date.begin();
       it != by_date.end(); ++it) {
    if (!first)
      data.push_back(',');
    first = false;
    append_json_str(data, it->first.c_str());
    snprintf(sb, sizeof(sb), ":%llu", (unsigned long long)it->second);
    data += sb;
  }
  data += "},\"series\":{";
  first = true;
  size_t emitted = 0;
  bool truncated = false;
  for (std::map<std::string, SeriesAgg>::const_iterator it = by_series.begin();
       it != by_series.end(); ++it) {
    if (emitted >= kMaxSeriesSummary) {
      truncated = true;
      break;
    }
    if (!first)
      data.push_back(',');
    first = false;
    append_json_str(data, it->first.c_str());
    data += ":{\"study\":";
    append_json_str(data, it->second.study_key.c_str());
    data += ",\"modality\":";
    append_json_str(data, it->second.modality.c_str());
    snprintf(sb, sizeof(sb), ",\"files\":%llu,\"frames\":%llu}",
             (unsigned long long)it->second.files,
             (unsigned long long)it->second.frames);
    data += sb;
    emitted++;
  }
  data += "}";
  if (truncated)
    data += ",\"series_truncated\":true";
  data += "}\n";

  if (!write_all_atomic(dst, data)) {
    std::string err = "cannot write dicom catalog: " + dst;
    cb(inst, FPM_CB_LOG, (void *)err.c_str(), st.soft ? FPM_LOG_WARN : FPM_LOG_ERROR);
    return st.soft ? FPM_ERROR_SOFT : FPM_ERROR_IO;
  }
  return FPM_OK;
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    DicomState &st = states()[instance];
    st = DicomState();
    callback(instance, FPM_CB_SET_ID, (void *)"dicom", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Zero-dependency privacy-safe DICOM header & series cataloger",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=dicom[:opt1,opt2,...]\n  out=<path>          JSONL catalog path (default: <archive>.dicomcat.jsonl)\n  pii=0|1             Include patient PII tags (default: 0)\n  hashuid=0|1         Hash DICOM UIDs with SHA-256\n  salt=<str>          Optional salt for UID hashing\n  maxread=<bytes>     Max header bytes scanned per file\n  dry_run=0|1, stem=0|1, soft=0|1", 0);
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
    if (st.pii) {
      callback(instance, FPM_CB_LOG,
               (void *)"WARNING: pii=1 enabled; patient identifiers (0010,*/0008,0050) will be written in plaintext to the sidecar",
               FPM_LOG_WARN);
    }
    return FPM_OK;
  }

  case FPM_DONE:
    erase_state(instance);
    return FPM_OK;

  case FPM_ARCHIVE_BEGIN: {
    DicomState &st = states()[instance];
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
    DicomState &st = states()[instance];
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
        if (is_dicom_ext(rel_l)) {
          DicomRecord rec;
          rec.path = rel_c;
          rec.size = e->size;
          rec.status = "no_source";
          st.dicom_files++;
          st.no_source_count++;
          st.records.push_back(rec);
        }
      } else {
        DicomRecord rec;
        if (parse_dicom_file(st, e->disk_path, rel_c, rel_l, e->size, rec)) {
          st.dicom_files++;
          if (rec.status == "ok")
            st.ok_count++;
          else if (rec.status == "deflated_unsupported")
            st.deflated_count++;
          else
            st.error_count++;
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

    if (e->stage == FPM_STAGE_PRE_ADD && st.dry_run &&
        st.expected_entries > 0 && st.seen_entries >= st.expected_entries) {
      return FPM_ACTION_STOP;
    }
    return FPM_ACTION_ALLOW;
  }

  case FPM_ARCHIVE_END: {
    DicomState &st = states()[instance];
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
