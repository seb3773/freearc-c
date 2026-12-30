/*
 * fpm-hdf5 - FreeArc Plugin Module (FPM) for HDF5 / NetCDF-4 / MATLAB v7.3 /
 *            NetCDF Classic (CDF-1/2/5) metadata cataloging
 *
 * Internal zero-dependency parser (no libhdf5 / libnetcdf). Reads only
 * metadata structures via fseeko/_fseeki64; never loads dataset payloads or
 * chunks, and never follows external links or virtual dataset targets on disk.
 *
 * HDF5 coverage:
 *   - Superblock v0, v1, v2, v3 (4-byte and 8-byte offsets/lengths)
 *   - Userblock scanning (0, 512 * 2^k up to 1 MiB) + MATLAB v7.3 detection
 *   - Object Headers v1 & v2 (OHDR) + continuations (OCHK) + shared msgs
 *   - Old-style groups: Symbol Table (0x0011) -> TREE(0) + SNOD + HEAP
 *   - New-style groups: Link (0x0006) inline & dense (FRHP/FHDB/FHIB + BTHD/BTIN/BTLF)
 *   - Dataspace (0x0001) v1/v2 (scalar, simple, null, unlimited dims)
 *   - Datatype (0x0003): int/uint/float/time/str/bitfield/opaque/compound/enum/vlen/array
 *   - Data Layout (0x0008) v1/v2/v3/v4 (compact, contiguous, chunked, virtual)
 *   - Filter Pipeline (0x000B) v1/v2 (deflate/shuffle/fletcher32/szip/nbit/scaleoffset/
 *     bzip2/lzf/blosc/lz4/bitshuffle/zfp/zstd/vbz/blosc2 + cd_values)
 *   - Attributes (0x000C compact & 0x0015 dense via FRHP+BTHD + bounded GCOL vlen strings)
 *   - NetCDF-4 detection (_NCProperties / CLASS=DIMENSION_SCALE / _Netcdf4Dimid / DIMENSION_LIST)
 *
 * NetCDF Classic coverage:
 *   - CDF\x01 (classic), CDF\x02 (64-bit offset), CDF\x05 (64-bit data)
 *   - numrecs, dimensions, global attributes, variables (shape, dtype, attrs)
 *
 * Output: .h5cat.jsonl (file + object + summary JSONL records)
 *
 * Options (--fpm=hdf5:<opt1>,<opt2>...):
 *   out=<path>|none|-   Output JSONL path (default: <archive>.h5cat.jsonl, honors stem)
 *   stem=1|0            Honor archive stem naming (default follows --checksum-stem)
 *   depth=<N>           Max group recursion depth (default: 8, range: 1..64)
 *   attrs=1|0           Include short scalar/string attributes (default: 1)
 *   max_objs=<N>        Max objects emitted per file (default: 4096, range: 1..65536)
 *   max_attrs=<N>       Max attributes emitted per object (default: 32, range: 0..256)
 *   dry_run=0|1         Analyze in PRE_ADD and stop cleanly without writing archive
 *   soft=1|0            Soft-fail on unreadable/corrupt inputs (default: 1)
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

static const uint8_t kH5Sig[8] = {0x89, 'H', 'D', 'F', '\r', '\n', 0x1A, '\n'};
static const uint64_t kMaxUserblockScan = 1024ULL * 1024ULL;
static const size_t kMaxHdrChunkBytes = 4U * 1024U * 1024U;
static const size_t kMaxObjHdrChunks = 256U;
static const size_t kMaxMsgBytes = 4U * 1024U * 1024U;
static const size_t kMaxGcolBytes = 1024U * 1024U;
static const size_t kMaxBtreeNodes = 4096U;
static const size_t kMaxHeapBlocks = 4096U;
static const size_t kMaxAttrStrLen = 128U;
static const int kMaxTypeDepth = 6;
static const int kMaxSharedDepth = 3;
static const uint32_t kDefaultDepth = 8;
static const uint32_t kDefaultMaxObjs = 4096;
static const uint32_t kDefaultMaxAttrs = 32;

/* ------------------------------------------------------------------------- */
/* Endian helpers & portable 64-bit UTF-8 file I/O                           */
/* ------------------------------------------------------------------------- */

static uint16_t rd_u16_le(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_u32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64_le(const uint8_t *p) {
  return (uint64_t)rd_u32_le(p) | ((uint64_t)rd_u32_le(p + 4) << 32);
}

static uint64_t rd_un_le(const uint8_t *p, size_t n) {
  uint64_t v = 0;
  for (size_t i = 0; i < n && i < 8; i++)
    v |= (uint64_t)p[i] << (i * 8);
  return v;
}

static uint16_t rd_u16_be(const uint8_t *p) {
  return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t rd_u32_be(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t rd_u64_be(const uint8_t *p) {
  return ((uint64_t)rd_u32_be(p) << 32) | (uint64_t)rd_u32_be(p + 4);
}

static uint64_t rd_un_e(const uint8_t *p, size_t n, bool be) {
  if (!be)
    return rd_un_le(p, n);
  uint64_t v = 0;
  for (size_t i = 0; i < n && i < 8; i++)
    v = (v << 8) | (uint64_t)p[i];
  return v;
}

static int64_t sign_extend(uint64_t v, unsigned bits) {
  if (bits == 0 || bits >= 64)
    return (int64_t)v;
  uint64_t mask = 1ULL << (bits - 1);
  return (int64_t)((v ^ mask) - mask);
}

static float rd_f32_e(const uint8_t *p, bool be) {
  uint32_t u = be ? rd_u32_be(p) : rd_u32_le(p);
  float f = 0.0f;
  memcpy(&f, &u, sizeof(f));
  return f;
}

static double rd_f64_e(const uint8_t *p, bool be) {
  uint64_t u = be ? rd_u64_be(p) : rd_u64_le(p);
  double d = 0.0;
  memcpy(&d, &u, sizeof(d));
  return d;
}

static double f16_to_double(uint16_t h) {
  uint32_t sign = (h >> 15) & 1u;
  uint32_t exp = (h >> 10) & 0x1Fu;
  uint32_t frac = h & 0x3FFu;
  double val = 0.0;
  if (exp == 0) {
    if (frac != 0)
      val = ldexp((double)frac, -24);
  } else if (exp == 31) {
    return 0.0;
  } else {
    val = ldexp((double)(frac + 1024u), (int)exp - 25);
  }
  return sign ? -val : val;
}

static unsigned bytes_for_val(uint64_t v) {
  unsigned b = 0;
  while (v != 0) {
    b++;
    v >>= 8;
  }
  return b ? b : 1u;
}

static unsigned bits_for_count(uint64_t v) {
  unsigned b = 0;
  while (v != 0) {
    b++;
    v >>= 1;
  }
  return b;
}

static size_t align8(size_t n) { return (n + 7u) & ~7u; }
static uint64_t align4_u64(uint64_t n) { return (n + 3u) & ~3u; }

static int seek64(FILE *fp, uint64_t pos) {
#ifdef _WIN32
  return _fseeki64(fp, (__int64)pos, SEEK_SET);
#else
  return fseeko(fp, (off_t)pos, SEEK_SET);
#endif
}

static uint64_t file_len64(FILE *fp) {
#ifdef _WIN32
  if (_fseeki64(fp, 0, SEEK_END) != 0)
    return 0;
  __int64 p = _ftelli64(fp);
  return (p > 0) ? (uint64_t)p : 0;
#else
  if (fseeko(fp, 0, SEEK_END) != 0)
    return 0;
  off_t p = ftello(fp);
  return (p > 0) ? (uint64_t)p : 0;
#endif
}

static FILE *fopen_utf8(const char *path, const char *mode) {
#ifdef _WIN32
  int wn = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
  int mn = MultiByteToWideChar(CP_UTF8, 0, mode, -1, NULL, 0);
  if (wn <= 0 || mn <= 0)
    return NULL;
  std::vector<wchar_t> wp((size_t)wn), wm((size_t)mn);
  MultiByteToWideChar(CP_UTF8, 0, path, -1, &wp[0], wn);
  MultiByteToWideChar(CP_UTF8, 0, mode, -1, &wm[0], mn);
  return _wfopen(&wp[0], &wm[0]);
#else
  return fopen(path, mode);
#endif
}

static bool rename_utf8(const char *src, const char *dst) {
#ifdef _WIN32
  int sn = MultiByteToWideChar(CP_UTF8, 0, src, -1, NULL, 0);
  int dn = MultiByteToWideChar(CP_UTF8, 0, dst, -1, NULL, 0);
  if (sn <= 0 || dn <= 0)
    return false;
  std::vector<wchar_t> ws((size_t)sn), wd((size_t)dn);
  MultiByteToWideChar(CP_UTF8, 0, src, -1, &ws[0], sn);
  MultiByteToWideChar(CP_UTF8, 0, dst, -1, &wd[0], dn);
  return MoveFileExW(&ws[0], &wd[0], MOVEFILE_REPLACE_EXISTING) != 0;
#else
  return rename(src, dst) == 0;
#endif
}

static void unlink_utf8(const char *path) {
#ifdef _WIN32
  int wn = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
  if (wn > 0) {
    std::vector<wchar_t> wp((size_t)wn);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, &wp[0], wn);
    DeleteFileW(&wp[0]);
  }
#else
  remove(path);
#endif
}

static void json_escape(FILE *fp, const char *s, size_t len) {
  fputc('"', fp);
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == '"')
      fputs("\\\"", fp);
    else if (c == '\\')
      fputs("\\\\", fp);
    else if (c == '\b')
      fputs("\\b", fp);
    else if (c == '\f')
      fputs("\\f", fp);
    else if (c == '\n')
      fputs("\\n", fp);
    else if (c == '\r')
      fputs("\\r", fp);
    else if (c == '\t')
      fputs("\\t", fp);
    else if (c < 0x20)
      fprintf(fp, "\\u%04x", (unsigned)c);
    else if (c < 0x80)
      fputc((int)c, fp);
    else {
      /* Preserve valid UTF-8 sequences; replace stray bytes with U+FFFD */
      size_t need = 0;
      if ((c & 0xE0) == 0xC0 && c >= 0xC2)
        need = 2;
      else if ((c & 0xF0) == 0xE0)
        need = 3;
      else if ((c & 0xF8) == 0xF0 && c <= 0xF4)
        need = 4;
      bool ok = (need >= 2 && i + need <= len);
      if (ok) {
        for (size_t k = 1; k < need; k++) {
          if (((unsigned char)s[i + k] & 0xC0) != 0x80) {
            ok = false;
            break;
          }
        }
        if (ok && need == 3) {
          unsigned char c1 = (unsigned char)s[i + 1];
          if ((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 >= 0xA0))
            ok = false;
        } else if (ok && need == 4) {
          unsigned char c1 = (unsigned char)s[i + 1];
          if ((c == 0xF0 && c1 < 0x90) || (c == 0xF4 && c1 >= 0x90))
            ok = false;
        }
      }
      if (ok) {
        fwrite(s + i, 1, need, fp);
        i += need - 1;
      } else {
        fputs("\xEF\xBF\xBD", fp);
      }
    }
  }
  fputc('"', fp);
}

static void json_str(FILE *fp, const std::string &s) {
  json_escape(fp, s.data(), s.size());
}

static std::string sanitize_str(const uint8_t *p, size_t n,
                                size_t cap = kMaxAttrStrLen) {
  while (n > 0 && p[n - 1] == '\0')
    n--;
  if (n > cap)
    n = cap;
  return std::string((const char *)p, n);
}

static std::string lowercase_ext(const char *path) {
  if (!path)
    return "";
  const char *slash = strrchr(path, '/');
  const char *bslash = strrchr(path, '\\');
  const char *base = path;
  if (slash && slash + 1 > base)
    base = slash + 1;
  if (bslash && bslash + 1 > base)
    base = bslash + 1;
  const char *dot = strrchr(base, '.');
  if (!dot || dot == base)
    return "";
  std::string ext;
  for (const char *p = dot + 1; *p; p++)
    ext.push_back((char)tolower((unsigned char)*p));
  return ext;
}

static bool is_candidate_ext(const char *path) {
  if (!path || !*path)
    return false;
  std::string ext = lowercase_ext(path);
  if (ext.empty())
    return true; /* allow extensionless files; magic check rejects non-HDF5 */
  static const char *const kExts[] = {
      "h5",   "hdf5", "hdf",  "he5",  "nc",    "nc4",  "cdf",  "mat",
      "h5ad", "loom", "biom", "keras","jld2",  "nxs",  "nx",   "cgns",
      "cool", "mcool","ims",  "nh5",  "h5m",   "h5p",  NULL};
  for (int i = 0; kExts[i]; i++) {
    if (ext == kExts[i])
      return true;
  }
  return false;
}

/* ------------------------------------------------------------------------- */
/* Data model                                                                */
/* ------------------------------------------------------------------------- */

struct AttrVal {
  std::string name;
  std::string json_raw; /* already valid JSON literal (number/string/null) */
};

struct FilterRec {
  uint16_t id;
  std::string name;
  std::vector<uint32_t> cd_values;
};

struct ObjRec {
  std::string object_path;
  std::string kind; /* "group", "dataset", "soft_link", "ext_link", "datatype" */
  std::string link_target;
  bool has_shape;
  bool scalar_space;
  bool null_space;
  std::vector<uint64_t> shape;
  std::vector<bool> unlimited;
  std::string dtype;
  uint64_t elem_size;
  std::string layout; /* "compact", "contiguous", "chunked", "virtual" */
  std::string chunk_index;
  std::vector<uint64_t> chunks;
  uint64_t uncompressed_bytes;
  bool has_uncomp_bytes;
  std::vector<FilterRec> filters;
  std::vector<AttrVal> attrs;

  ObjRec()
      : has_shape(false), scalar_space(false), null_space(false), elem_size(0),
        uncompressed_bytes(0), has_uncomp_bytes(false) {}
};

struct FileRec {
  std::string path;
  uint64_t size;
  std::string format; /* "hdf5", "netcdf4", "mat73", "netcdf-classic" */
  int superblock_ver; /* 0..3 for HDF5, 1/2/5 for CDF, -1 unknown */
  uint64_t userblock_bytes;
  uint64_t numrecs;
  bool has_numrecs;
  uint8_t offset_size;
  uint8_t length_size;
  std::string status; /* "ok", "partial", "invalid", "no_source" */
  std::string warning;
  bool has_netcdf_marker;
  bool truncated;
  uint64_t total_datasets;
  uint64_t uncompressed_datasets;
  uint64_t compressed_datasets;
  std::vector<ObjRec> objects;
  std::vector<AttrVal> global_attrs;

  FileRec()
      : size(0), superblock_ver(-1), userblock_bytes(0), numrecs(0),
        has_numrecs(false), offset_size(0), length_size(0), status("ok"),
        has_netcdf_marker(false), truncated(false), total_datasets(0),
        uncompressed_datasets(0), compressed_datasets(0) {}
};

/* ------------------------------------------------------------------------- */
/* HDF5 low-level reader                                                     */
/* ------------------------------------------------------------------------- */

struct H5Msg {
  uint16_t type;
  uint8_t flags;
  std::vector<uint8_t> data;
};

struct H5TypeInfo {
  std::string name;
  uint8_t cls;
  uint8_t cset; /* for string/vlen_str */
  uint32_t size;
  bool is_signed;
  bool big_endian;
  uint16_t bit_prec;
  bool is_vlen_str;
  bool is_float;
  bool is_int;
  bool is_fixed_str;
  H5TypeInfo()
      : cls(0xFF), cset(0), size(0), is_signed(false), big_endian(false),
        bit_prec(0), is_vlen_str(false), is_float(false), is_int(false),
        is_fixed_str(false) {}
};

struct H5SpaceInfo {
  int kind; /* 0=scalar, 1=simple, 2=null */
  std::vector<uint64_t> dims;
  std::vector<bool> unlimited;
  H5SpaceInfo() : kind(2) {}
};

struct H5FheapBlock {
  uint64_t heap_off;
  uint64_t size;
  uint64_t abs_addr;
};

struct H5Fheap {
  bool valid;
  uint16_t heap_id_len;
  uint16_t io_filter_len;
  uint32_t max_managed_obj_size;
  uint16_t max_heap_size_bits;
  uint16_t table_width;
  uint64_t starting_block_size;
  uint64_t max_direct_block_size;
  std::vector<H5FheapBlock> dblocks;
  bool filtered_skipped;
  H5Fheap()
      : valid(false), heap_id_len(0), io_filter_len(0), max_managed_obj_size(0),
        max_heap_size_bits(0), table_width(0), starting_block_size(0),
        max_direct_block_size(0), filtered_skipped(false) {}
};

struct H5Ctx {
  FILE *fp;
  uint64_t file_size;
  uint64_t base_addr;
  uint64_t eof_addr;
  uint64_t root_addr;
  uint8_t O; /* size_of_offsets (4 or 8) */
  uint8_t L; /* size_of_lengths (4 or 8) */
  uint32_t max_depth;
  uint32_t max_objs;
  uint32_t max_attrs;
  bool collect_attrs;
  bool partial;
  std::string warning;
  std::set<uint64_t> visited_objs;
  std::map<uint64_t, std::string> visited_names;

  H5Ctx()
      : fp(NULL), file_size(0), base_addr(0), eof_addr(0), root_addr(0), O(8),
        L(8), max_depth(kDefaultDepth), max_objs(kDefaultMaxObjs),
        max_attrs(kDefaultMaxAttrs), collect_attrs(true), partial(false) {}

  uint64_t undef_addr() const {
    return (O == 4) ? 0xFFFFFFFFULL : 0xFFFFFFFFFFFFFFFFULL;
  }

  uint64_t undef_len() const {
    return (L == 4) ? 0xFFFFFFFFULL : 0xFFFFFFFFFFFFFFFFULL;
  }

  bool to_abs(uint64_t rel, uint64_t &abs_out) const {
    if (rel == undef_addr())
      return false;
    if (base_addr > UINT64_MAX - rel)
      return false;
    uint64_t a = base_addr + rel;
    if (a >= file_size)
      return false;
    abs_out = a;
    return true;
  }

  bool read_abs(uint64_t abs_off, void *buf, size_t len) const {
    if (!fp)
      return false;
    if (abs_off > file_size || len > file_size - abs_off)
      return false;
    if (len == 0)
      return true;
    if (seek64(fp, abs_off) != 0)
      return false;
    return fread(buf, 1, len, fp) == len;
  }

  bool read_rel(uint64_t rel, void *buf, size_t len) const {
    uint64_t a = 0;
    if (!to_abs(rel, a))
      return false;
    return read_abs(a, buf, len);
  }

  uint64_t rd_off(const uint8_t *p) const {
    return (O == 4) ? (uint64_t)rd_u32_le(p) : rd_u64_le(p);
  }

  uint64_t rd_len(const uint8_t *p) const {
    return (L == 4) ? (uint64_t)rd_u32_le(p) : rd_u64_le(p);
  }

  void mark_partial(const char *reason) {
    partial = true;
    if (warning.empty())
      warning = reason;
  }
};

static bool find_h5_superblock(H5Ctx &ctx, uint64_t &sb_off, bool &is_mat73) {
  is_mat73 = false;
  uint8_t sig[8];
  if (ctx.read_abs(0, sig, 8) && memcmp(sig, kH5Sig, 8) == 0) {
    sb_off = 0;
    return true;
  }
  for (uint64_t off = 512; off <= kMaxUserblockScan && off + 16 <= ctx.file_size;
       off <<= 1) {
    if (ctx.read_abs(off, sig, 8) && memcmp(sig, kH5Sig, 8) == 0) {
      sb_off = off;
      uint8_t hdr[24];
      if (ctx.read_abs(0, hdr, sizeof(hdr)) &&
          memcmp(hdr, "MATLAB 7.3", 10) == 0) {
        is_mat73 = true;
      }
      return true;
    }
  }
  return false;
}

static bool parse_h5_superblock(H5Ctx &ctx, uint64_t sb_off, int &ver_out) {
  uint8_t head[16];
  if (!ctx.read_abs(sb_off, head, sizeof(head)))
    return false;
  uint8_t ver = head[8];
  ver_out = (int)ver;
  if (ver == 0 || ver == 1) {
    uint8_t O = head[13];
    uint8_t L = head[14];
    if ((O != 4 && O != 8) || (L != 4 && L != 8))
      return false;
    ctx.O = O;
    ctx.L = L;
    uint64_t pos = sb_off + ((ver == 1) ? 28ULL : 24ULL);
    uint8_t addrs[32];
    size_t need = (size_t)O * 4u;
    if (!ctx.read_abs(pos, addrs, need))
      return false;
    uint64_t base = ctx.rd_off(addrs);
    ctx.base_addr = (base == ctx.undef_addr()) ? sb_off : base;
    ctx.eof_addr = ctx.rd_off(addrs + (size_t)O * 2u);
    pos += need;
    /* Root group symbol table entry */
    uint8_t ste[16];
    if (!ctx.read_abs(pos, ste, (size_t)O * 2u))
      return false;
    ctx.root_addr = ctx.rd_off(ste + O);
    return ctx.root_addr != ctx.undef_addr();
  }
  if (ver == 2 || ver == 3) {
    uint8_t O = head[9];
    uint8_t L = head[10];
    if ((O != 4 && O != 8) || (L != 4 && L != 8))
      return false;
    ctx.O = O;
    ctx.L = L;
    uint8_t addrs[32];
    size_t need = (size_t)O * 4u;
    if (!ctx.read_abs(sb_off + 12ULL, addrs, need))
      return false;
    uint64_t base = ctx.rd_off(addrs);
    ctx.base_addr = (base == ctx.undef_addr()) ? sb_off : base;
    ctx.eof_addr = ctx.rd_off(addrs + (size_t)O * 2u);
    ctx.root_addr = ctx.rd_off(addrs + (size_t)O * 3u);
    return ctx.root_addr != ctx.undef_addr();
  }
  return false;
}

static bool read_object_header_msgs(H5Ctx &ctx, uint64_t rel_addr,
                                    std::vector<H5Msg> &out_msgs,
                                    int shared_depth = 0);

static bool resolve_shared_msg(H5Ctx &ctx, uint16_t msg_type,
                               const std::vector<uint8_t> &ptr_data,
                               int shared_depth,
                               std::vector<uint8_t> &resolved_out) {
  if (shared_depth >= kMaxSharedDepth || ptr_data.size() < 2)
    return false;
  uint8_t ver = ptr_data[0];
  uint64_t target = ctx.undef_addr();
  if (ver == 1) {
    if (ptr_data.size() < 8u + ctx.O)
      return false;
    target = ctx.rd_off(&ptr_data[8]);
  } else if (ver == 2) {
    uint8_t loc = ptr_data[1];
    if (loc != 1 || ptr_data.size() < 2u + ctx.O) {
      ctx.mark_partial("sohm_shared_msg_unsupported");
      return false;
    }
    target = ctx.rd_off(&ptr_data[2]);
  } else if (ver == 3) {
    uint8_t loc = ptr_data[1];
    if ((loc == 0 || loc == 2) && ptr_data.size() >= 2u + ctx.O) {
      target = ctx.rd_off(&ptr_data[2]);
    } else {
      ctx.mark_partial("sohm_heap_msg_unsupported");
      return false;
    }
  } else {
    return false;
  }
  if (target == ctx.undef_addr())
    return false;
  std::vector<H5Msg> sub;
  if (!read_object_header_msgs(ctx, target, sub, shared_depth + 1))
    return false;
  for (size_t i = 0; i < sub.size(); i++) {
    if (sub[i].type == msg_type) {
      resolved_out = sub[i].data;
      return true;
    }
  }
  return false;
}

static bool parse_ohdr_v1_chunk(H5Ctx &ctx, const uint8_t *buf, size_t len,
                                std::vector<H5Msg> &out_msgs,
                                std::vector<std::pair<uint64_t, uint64_t> > &conts,
                                int shared_depth) {
  size_t pos = 0;
  while (pos + 8u <= len) {
    uint16_t mtype = rd_u16_le(buf + pos);
    uint16_t msize = rd_u16_le(buf + pos + 2);
    uint8_t mflags = buf[pos + 4];
    pos += 8u;
    if (msize > len - pos)
      return false;
    if (mtype == 0x0010u && msize >= (size_t)ctx.O + ctx.L) {
      uint64_t caddr = ctx.rd_off(buf + pos);
      uint64_t csize = ctx.rd_len(buf + pos + ctx.O);
      if (caddr != ctx.undef_addr() && csize > 0)
        conts.push_back(std::make_pair(caddr, csize));
    } else if (mtype != 0x0000u) {
      H5Msg m;
      m.type = mtype;
      m.flags = mflags;
      m.data.assign(buf + pos, buf + pos + msize);
      if ((mflags & 0x02u) && shared_depth < kMaxSharedDepth) {
        std::vector<uint8_t> res;
        if (resolve_shared_msg(ctx, mtype, m.data, shared_depth, res)) {
          m.data.swap(res);
          m.flags = (uint8_t)(m.flags & ~0x02u);
        }
      }
      out_msgs.push_back(m);
    }
    pos += align8((size_t)msize);
  }
  return true;
}

static bool parse_ohdr_v2_chunk(H5Ctx &ctx, const uint8_t *buf, size_t len,
                                bool has_creation_order,
                                std::vector<H5Msg> &out_msgs,
                                std::vector<std::pair<uint64_t, uint64_t> > &conts,
                                int shared_depth) {
  size_t mhdr = has_creation_order ? 6u : 4u;
  size_t pos = 0;
  while (pos + mhdr <= len) {
    uint8_t mtype = buf[pos];
    uint16_t msize = rd_u16_le(buf + pos + 1);
    uint8_t mflags = buf[pos + 3];
    pos += mhdr;
    if (msize > len - pos)
      break;
    if (mtype == 0x10u && msize >= (size_t)ctx.O + ctx.L) {
      uint64_t caddr = ctx.rd_off(buf + pos);
      uint64_t csize = ctx.rd_len(buf + pos + ctx.O);
      if (caddr != ctx.undef_addr() && csize > 8)
        conts.push_back(std::make_pair(caddr, csize));
    } else if (mtype != 0x00u) {
      H5Msg m;
      m.type = (uint16_t)mtype;
      m.flags = mflags;
      m.data.assign(buf + pos, buf + pos + msize);
      if ((mflags & 0x02u) && shared_depth < kMaxSharedDepth) {
        std::vector<uint8_t> res;
        if (resolve_shared_msg(ctx, m.type, m.data, shared_depth, res)) {
          m.data.swap(res);
          m.flags = (uint8_t)(m.flags & ~0x02u);
        }
      }
      out_msgs.push_back(m);
    }
    pos += (size_t)msize;
  }
  return true;
}

static bool read_object_header_msgs(H5Ctx &ctx, uint64_t rel_addr,
                                    std::vector<H5Msg> &out_msgs,
                                    int shared_depth) {
  out_msgs.clear();
  uint64_t peek_abs = 0;
  if (!ctx.to_abs(rel_addr, peek_abs))
    return false;
  size_t peek_len = (size_t)std::min<uint64_t>(16u, ctx.file_size - peek_abs);
  if (peek_len < 12u)
    return false;
  uint8_t peek[16];
  memset(peek, 0, sizeof(peek));
  if (!ctx.read_abs(peek_abs, peek, peek_len))
    return false;

  std::set<uint64_t> seen_chunks;
  seen_chunks.insert(rel_addr);
  std::vector<std::pair<uint64_t, uint64_t> > conts;

  if (memcmp(peek, "OHDR", 4) == 0 && peek[4] == 2) {
    uint8_t flags = peek[5];
    size_t sz_len = (size_t)1u << (flags & 0x03u);
    bool has_co = (flags & 0x04u) != 0;
    size_t off = 6u;
    if (flags & 0x20u)
      off += 16u;
    if (flags & 0x10u)
      off += 4u;
    uint8_t hdr_ext[40];
    size_t hdr_total = off + sz_len;
    if (hdr_total > sizeof(hdr_ext))
      return false;
    if (!ctx.read_rel(rel_addr, hdr_ext, hdr_total))
      return false;
    uint64_t chunk0_sz = rd_un_le(hdr_ext + off, sz_len);
    if (chunk0_sz > kMaxHdrChunkBytes) {
      ctx.mark_partial("ohdr_chunk_too_large");
      return false;
    }
    std::vector<uint8_t> cbuf((size_t)chunk0_sz);
    uint64_t abs_addr = 0;
    if (!ctx.to_abs(rel_addr, abs_addr))
      return false;
    if (chunk0_sz > 0 && !ctx.read_abs(abs_addr + hdr_total, &cbuf[0], cbuf.size()))
      return false;
    if (!cbuf.empty())
      parse_ohdr_v2_chunk(ctx, &cbuf[0], cbuf.size(), has_co, out_msgs, conts,
                          shared_depth);

    size_t idx = 0;
    while (idx < conts.size() && seen_chunks.size() < kMaxObjHdrChunks) {
      uint64_t caddr = conts[idx].first;
      uint64_t csize = conts[idx].second;
      idx++;
      if (!seen_chunks.insert(caddr).second)
        continue;
      if (csize < 8u || csize > kMaxHdrChunkBytes) {
        ctx.mark_partial("ochk_chunk_out_of_bounds");
        continue;
      }
      std::vector<uint8_t> kb((size_t)csize);
      if (!ctx.read_rel(caddr, &kb[0], kb.size())) {
        ctx.mark_partial("ochk_read_failed");
        continue;
      }
      if (memcmp(&kb[0], "OCHK", 4) != 0) {
        ctx.mark_partial("ochk_bad_magic");
        continue;
      }
      parse_ohdr_v2_chunk(ctx, &kb[4], kb.size() - 8u, has_co, out_msgs, conts,
                          shared_depth);
    }
    return true;
  }

  if (peek[0] == 1 && peek[1] == 0) {
    uint32_t hdr_sz = rd_u32_le(peek + 8);
    if (hdr_sz > kMaxHdrChunkBytes) {
      ctx.mark_partial("ohdr_v1_chunk_too_large");
      return false;
    }
    uint64_t abs_addr = 0;
    if (!ctx.to_abs(rel_addr, abs_addr))
      return false;
    std::vector<uint8_t> cbuf(hdr_sz);
    if (hdr_sz > 0 && !ctx.read_abs(abs_addr + 16u, &cbuf[0], cbuf.size()))
      return false;
    if (!cbuf.empty())
      parse_ohdr_v1_chunk(ctx, &cbuf[0], cbuf.size(), out_msgs, conts,
                          shared_depth);

    size_t idx = 0;
    while (idx < conts.size() && seen_chunks.size() < kMaxObjHdrChunks) {
      uint64_t caddr = conts[idx].first;
      uint64_t csize = conts[idx].second;
      idx++;
      if (!seen_chunks.insert(caddr).second)
        continue;
      if (csize == 0 || csize > kMaxHdrChunkBytes) {
        ctx.mark_partial("ohdr_v1_cont_out_of_bounds");
        continue;
      }
      std::vector<uint8_t> kb((size_t)csize);
      if (!ctx.read_rel(caddr, &kb[0], kb.size())) {
        ctx.mark_partial("ohdr_v1_cont_read_failed");
        continue;
      }
      parse_ohdr_v1_chunk(ctx, &kb[0], kb.size(), out_msgs, conts, shared_depth);
    }
    return true;
  }

  return false;
}

/* ------------------------------------------------------------------------- */
/* Message decoders: Dataspace, Datatype, Layout, Filter Pipeline, Link      */
/* ------------------------------------------------------------------------- */

static bool decode_dataspace(const H5Ctx &ctx, const uint8_t *d, size_t n,
                             H5SpaceInfo &out) {
  out = H5SpaceInfo();
  if (n < 4)
    return false;
  uint8_t ver = d[0];
  uint8_t rank = d[1];
  uint8_t flags = d[2];
  if (rank > 32)
    return false;
  size_t pos = 0;
  if (ver == 1) {
    if (n < 8)
      return false;
    out.kind = (rank == 0) ? 0 : 1;
    pos = 8;
  } else if (ver == 2) {
    out.kind = (int)d[3];
    pos = 4;
  } else {
    return false;
  }
  if (out.kind == 0 || out.kind == 2)
    return true;
  if ((size_t)rank * ctx.L > n - pos)
    return false;
  out.dims.resize(rank);
  out.unlimited.assign(rank, false);
  for (uint8_t i = 0; i < rank; i++) {
    out.dims[i] = ctx.rd_len(d + pos);
    pos += ctx.L;
  }
  if ((flags & 0x01u) && (size_t)rank * ctx.L <= n - pos) {
    uint64_t unlim = ctx.undef_len();
    for (uint8_t i = 0; i < rank; i++) {
      uint64_t mx = ctx.rd_len(d + pos);
      pos += ctx.L;
      if (mx == unlim)
        out.unlimited[i] = true;
    }
  }
  return true;
}

static bool decode_datatype(const uint8_t *d, size_t n, size_t &consumed,
                            H5TypeInfo &out, int depth = 0) {
  out = H5TypeInfo();
  consumed = 0;
  if (depth > kMaxTypeDepth || n < 8)
    return false;
  uint8_t cls = d[0] & 0x0Fu;
  uint8_t ver = (d[0] >> 4) & 0x0Fu;
  uint32_t bf = (uint32_t)d[1] | ((uint32_t)d[2] << 8) | ((uint32_t)d[3] << 16);
  uint32_t sz = rd_u32_le(d + 4);
  out.cls = cls;
  out.size = sz;
  size_t pos = 8;

  switch (cls) {
  case 0: { /* FIXED_POINT */
    if (n < 12)
      return false;
    bool be = (bf & 0x01u) != 0;
    bool sgn = (bf & 0x08u) != 0;
    uint16_t prec = rd_u16_le(d + 10);
    out.big_endian = be;
    out.is_signed = sgn;
    out.bit_prec = prec;
    out.is_int = true;
    char buf[48];
    snprintf(buf, sizeof(buf), "%sint%u%s", sgn ? "" : "u", (unsigned)prec,
             (be && prec > 8) ? "_be" : "");
    out.name = buf;
    consumed = 12;
    return true;
  }
  case 1: { /* FLOATING_POINT */
    if (n < 20)
      return false;
    bool be = (bf & 0x01u) != 0;
    uint16_t prec = rd_u16_le(d + 10);
    uint8_t ebits = d[13];
    out.big_endian = be;
    out.bit_prec = prec;
    out.is_float = true;
    char buf[48];
    if (prec == 16 && ebits == 8)
      snprintf(buf, sizeof(buf), "bfloat16%s", be ? "_be" : "");
    else
      snprintf(buf, sizeof(buf), "float%u%s", (unsigned)prec, be ? "_be" : "");
    out.name = buf;
    consumed = 20;
    return true;
  }
  case 2: { /* TIME */
    if (n < 10)
      return false;
    char buf[32];
    snprintf(buf, sizeof(buf), "time%u", (unsigned)rd_u16_le(d + 8));
    out.name = buf;
    consumed = 10;
    return true;
  }
  case 3: { /* STRING */
    uint8_t cset = (uint8_t)((bf >> 4) & 0x0Fu);
    out.cset = cset;
    out.is_fixed_str = true;
    char buf[48];
    snprintf(buf, sizeof(buf), "str%u(%s)", (unsigned)sz,
             cset == 1 ? "utf8" : "ascii");
    out.name = buf;
    consumed = 8;
    return true;
  }
  case 4: { /* BITFIELD */
    if (n < 12)
      return false;
    char buf[32];
    snprintf(buf, sizeof(buf), "bitfield%u", (unsigned)rd_u16_le(d + 10));
    out.name = buf;
    consumed = 12;
    return true;
  }
  case 5: { /* OPAQUE */
    size_t tlen = bf & 0xFFu;
    size_t pad = align8(tlen);
    if (pad > n - pos)
      return false;
    char buf[32];
    snprintf(buf, sizeof(buf), "opaque%u", (unsigned)sz);
    out.name = buf;
    consumed = pos + pad;
    return true;
  }
  case 6: { /* COMPOUND */
    uint32_t nmem = bf & 0xFFFFu;
    uint32_t off_bytes = (ver == 3) ? bytes_for_val(sz) : 4u;
    std::string s = "compound{";
    for (uint32_t i = 0; i < nmem; i++) {
      if (pos >= n)
        return false;
      const uint8_t *z = (const uint8_t *)memchr(d + pos, '\0', n - pos);
      if (!z)
        return false;
      size_t slen = (size_t)(z - (d + pos));
      std::string mname = sanitize_str(d + pos, slen, 48);
      if (ver == 1 || ver == 2)
        pos += align8(slen + 1u);
      else
        pos += slen + 1u;
      if (pos > n || off_bytes > n - pos)
        return false;
      pos += off_bytes;
      if (ver == 1) {
        if (28u > n - pos)
          return false;
        pos += 28u;
      }
      H5TypeInfo mt;
      size_t mc = 0;
      if (!decode_datatype(d + pos, n - pos, mc, mt, depth + 1))
        return false;
      pos += mc;
      if (i < 16) {
        if (i > 0)
          s.push_back(',');
        s += mname + ":" + mt.name;
      } else if (i == 16) {
        s += ",...";
      }
    }
    s.push_back('}');
    out.name = s;
    consumed = pos;
    return true;
  }
  case 7: /* REFERENCE */
    out.name = ((bf & 0x0Fu) == 1) ? "region_ref" : "obj_ref";
    consumed = 8;
    return true;
  case 8: { /* ENUM */
    H5TypeInfo bt;
    size_t bc = 0;
    if (!decode_datatype(d + pos, n - pos, bc, bt, depth + 1))
      return false;
    pos += bc;
    out.name = "enum<" + bt.name + ">";
    consumed = n; /* trailing member names/values belong to this message */
    return true;
  }
  case 9: { /* VLEN */
    uint8_t vtype = (uint8_t)(bf & 0x0Fu);
    uint8_t cset = (uint8_t)((bf >> 8) & 0x0Fu);
    H5TypeInfo bt;
    size_t bc = 0;
    if (decode_datatype(d + pos, n - pos, bc, bt, depth + 1))
      pos += bc;
    else
      pos = n;
    if (vtype == 1) {
      out.is_vlen_str = true;
      out.cset = cset;
      out.name = (cset == 1) ? "vlen_str(utf8)" : "vlen_str(ascii)";
    } else {
      out.name = "vlen<" + (bt.name.empty() ? std::string("?") : bt.name) + ">";
    }
    consumed = pos;
    return true;
  }
  case 10: { /* ARRAY */
    if (pos >= n)
      return false;
    uint8_t nd = d[pos++];
    if (nd > 32)
      return false;
    if (ver == 2) {
      if (pos + 3 > n)
        return false;
      pos += 3;
    }
    if ((size_t)nd * 4u > n - pos)
      return false;
    std::string dims_s = "[";
    for (uint8_t i = 0; i < nd; i++) {
      if (i > 0)
        dims_s.push_back(',');
      char tmp[24];
      snprintf(tmp, sizeof(tmp), "%u", (unsigned)rd_u32_le(d + pos));
      dims_s += tmp;
      pos += 4;
    }
    dims_s.push_back(']');
    if (ver == 2) {
      if ((size_t)nd > n - pos)
        return false;
      pos += nd;
    }
    H5TypeInfo bt;
    size_t bc = 0;
    if (!decode_datatype(d + pos, n - pos, bc, bt, depth + 1))
      return false;
    pos += bc;
    out.name = "array<" + bt.name + ">" + dims_s;
    consumed = pos;
    return true;
  }
  default: {
    char buf[32];
    snprintf(buf, sizeof(buf), "type%u", (unsigned)cls);
    out.name = buf;
    consumed = n;
    return true;
  }
  }
}

static bool decode_layout(const H5Ctx &ctx, const uint8_t *d, size_t n,
                          ObjRec &obj) {
  if (n < 2)
    return false;
  uint8_t ver = d[0];
  if (ver == 1 || ver == 2) {
    if (n < 8)
      return false;
    uint8_t nd = d[1];
    uint8_t lcls = d[2];
    size_t pos = 8;
    if (lcls == 0) {
      obj.layout = "compact";
      return true;
    }
    if (lcls == 1) {
      obj.layout = "contiguous";
      return true;
    }
    if (lcls == 2) {
      obj.layout = "chunked";
      obj.chunk_index = "btree_v1";
      pos += ctx.O;
      if (nd >= 1 && nd <= 33 && pos + (size_t)nd * 4u <= n) {
        size_t rank = (nd > 1) ? (size_t)(nd - 1) : 1u;
        obj.chunks.resize(rank);
        for (size_t i = 0; i < rank; i++)
          obj.chunks[i] = rd_u32_le(d + pos + i * 4u);
      }
      return true;
    }
    return false;
  }
  if (ver == 3) {
    uint8_t lcls = d[1];
    if (lcls == 0) {
      obj.layout = "compact";
      return true;
    }
    if (lcls == 1) {
      obj.layout = "contiguous";
      return true;
    }
    if (lcls == 2) {
      obj.layout = "chunked";
      obj.chunk_index = "btree_v1";
      if (n < 3u + (size_t)ctx.O)
        return false;
      uint8_t nd = d[2];
      size_t pos = 3u + ctx.O;
      if (nd >= 1 && nd <= 33 && pos + (size_t)nd * 4u <= n) {
        size_t rank = (nd > 1) ? (size_t)(nd - 1) : 1u;
        obj.chunks.resize(rank);
        for (size_t i = 0; i < rank; i++)
          obj.chunks[i] = rd_u32_le(d + pos + i * 4u);
      }
      return true;
    }
    return false;
  }
  if (ver == 4) {
    uint8_t lcls = d[1];
    if (lcls == 0) {
      obj.layout = "compact";
      return true;
    }
    if (lcls == 1) {
      obj.layout = "contiguous";
      return true;
    }
    if (lcls == 2) {
      obj.layout = "chunked";
      if (n < 5)
        return false;
      uint8_t nd = d[3];
      uint8_t enc_len = d[4];
      if (enc_len < 1 || enc_len > 8 || nd < 1 || nd > 33)
        return false;
      size_t pos = 5;
      if ((size_t)nd * enc_len > n - pos)
        return false;
      size_t rank = (nd > 1) ? (size_t)(nd - 1) : 1u;
      obj.chunks.resize(rank);
      for (size_t i = 0; i < rank; i++)
        obj.chunks[i] = rd_un_le(d + pos + i * enc_len, enc_len);
      pos += (size_t)nd * enc_len;
      if (pos < n) {
        uint8_t idx_t = d[pos];
        switch (idx_t) {
        case 1: obj.chunk_index = "single"; break;
        case 2: obj.chunk_index = "implicit"; break;
        case 3: obj.chunk_index = "fixed_array"; break;
        case 4: obj.chunk_index = "extensible_array"; break;
        case 5: obj.chunk_index = "btree_v2"; break;
        default: obj.chunk_index = "unknown"; break;
        }
      }
      return true;
    }
    if (lcls == 3) {
      obj.layout = "virtual";
      return true;
    }
    return false;
  }
  return false;
}

static const char *known_filter_name(uint16_t id) {
  switch (id) {
  case 1: return "deflate";
  case 2: return "shuffle";
  case 3: return "fletcher32";
  case 4: return "szip";
  case 5: return "nbit";
  case 6: return "scaleoffset";
  case 307: return "bzip2";
  case 32000: return "lzf";
  case 32001: return "blosc";
  case 32004: return "lz4";
  case 32008: return "bitshuffle";
  case 32011: return "mafisc";
  case 32013: return "zfp";
  case 32015: return "zstd";
  case 32020: return "vbz";
  case 32026: return "blosc2";
  default: return NULL;
  }
}

static bool decode_filters(const uint8_t *d, size_t n,
                           std::vector<FilterRec> &out) {
  if (n < 2)
    return false;
  uint8_t ver = d[0];
  uint8_t nf = d[1];
  if (nf > 32)
    return false;
  size_t pos = 0;
  if (ver == 1) {
    if (n < 8)
      return false;
    pos = 8;
  } else if (ver == 2) {
    pos = 2;
  } else {
    return false;
  }
  for (uint8_t i = 0; i < nf; i++) {
    FilterRec fr;
    if (ver == 1) {
      if (8u > n - pos)
        return false;
      fr.id = rd_u16_le(d + pos);
      uint16_t nlen = rd_u16_le(d + pos + 2);
      uint16_t ncd = rd_u16_le(d + pos + 6);
      pos += 8u;
      if (ncd > 64)
        return false;
      std::string fname;
      if (nlen > 0) {
        size_t pad = align8(nlen);
        if (pad > n - pos)
          return false;
        fname = sanitize_str(d + pos, nlen, 64);
        pos += pad;
      }
      const char *kn = known_filter_name(fr.id);
      if (kn)
        fr.name = kn;
      else if (!fname.empty())
        fr.name = fname;
      else {
        char tmp[24];
        snprintf(tmp, sizeof(tmp), "filter_%u", (unsigned)fr.id);
        fr.name = tmp;
      }
      if ((size_t)ncd * 4u > n - pos)
        return false;
      for (uint16_t k = 0; k < ncd; k++) {
        fr.cd_values.push_back(rd_u32_le(d + pos));
        pos += 4u;
      }
      if (ncd & 1u) {
        if (4u > n - pos)
          return false;
        pos += 4u;
      }
    } else { /* ver == 2 */
      if (6u > n - pos)
        return false;
      fr.id = rd_u16_le(d + pos);
      pos += 2u;
      uint16_t nlen = 0;
      if (fr.id >= 256u) {
        if (6u > n - pos)
          return false;
        nlen = rd_u16_le(d + pos);
        pos += 2u;
      }
      if (4u > n - pos)
        return false;
      uint16_t ncd = rd_u16_le(d + pos + 2);
      pos += 4u;
      if (ncd > 64)
        return false;
      std::string fname;
      if (nlen > 0) {
        if (nlen > n - pos)
          return false;
        fname = sanitize_str(d + pos, nlen, 64);
        pos += nlen;
      }
      const char *kn = known_filter_name(fr.id);
      if (kn)
        fr.name = kn;
      else if (!fname.empty())
        fr.name = fname;
      else {
        char tmp[24];
        snprintf(tmp, sizeof(tmp), "filter_%u", (unsigned)fr.id);
        fr.name = tmp;
      }
      if ((size_t)ncd * 4u > n - pos)
        return false;
      for (uint16_t k = 0; k < ncd; k++) {
        fr.cd_values.push_back(rd_u32_le(d + pos));
        pos += 4u;
      }
    }
    out.push_back(fr);
  }
  return true;
}

struct H5Link {
  std::string name;
  uint8_t type; /* 0=hard, 1=soft, 64=external */
  uint64_t obj_addr;
  std::string target;
  H5Link() : type(0), obj_addr(0) {}
};

static bool decode_link(const H5Ctx &ctx, const uint8_t *d, size_t n,
                        H5Link &out) {
  out = H5Link();
  if (n < 3 || d[0] != 1)
    return false;
  uint8_t flags = d[1];
  size_t pos = 2;
  if (flags & 0x08u) {
    if (pos >= n)
      return false;
    out.type = d[pos++];
  }
  if (flags & 0x04u) {
    if (8u > n - pos)
      return false;
    pos += 8u;
  }
  if (flags & 0x10u) {
    if (pos >= n)
      return false;
    pos += 1u;
  }
  size_t nlen_sz = (size_t)1u << (flags & 0x03u);
  if (nlen_sz > n - pos)
    return false;
  uint64_t nlen = rd_un_le(d + pos, nlen_sz);
  pos += nlen_sz;
  if (nlen > n - pos)
    return false;
  out.name = sanitize_str(d + pos, (size_t)nlen, 256);
  pos += (size_t)nlen;

  if (out.type == 0) {
    if (ctx.O > n - pos)
      return false;
    out.obj_addr = ctx.rd_off(d + pos);
    return true;
  }
  if (out.type == 1) {
    if (2u > n - pos)
      return false;
    uint16_t slen = rd_u16_le(d + pos);
    pos += 2u;
    if (slen > n - pos)
      return false;
    out.target = sanitize_str(d + pos, slen, 256);
    return true;
  }
  if (out.type == 64) {
    if (2u > n - pos)
      return false;
    uint16_t elen = rd_u16_le(d + pos);
    pos += 2u;
    if (elen > n - pos || elen < 2)
      return false;
    const uint8_t *ep = d + pos + 1; /* skip version/flags byte */
    size_t erem = elen - 1u;
    const uint8_t *z = (const uint8_t *)memchr(ep, '\0', erem);
    if (z) {
      std::string fname = sanitize_str(ep, (size_t)(z - ep), 128);
      size_t after = (size_t)(z - ep) + 1u;
      std::string oname = (after < erem)
                              ? sanitize_str(ep + after, erem - after, 128)
                              : "";
      out.target = fname + (oname.empty() ? "" : (":" + oname));
    }
    return true;
  }
  return false;
}

/* ------------------------------------------------------------------------- */
/* Global Heap (GCOL) bounded vlen string reader                             */
/* ------------------------------------------------------------------------- */

static bool read_gcol_object(const H5Ctx &ctx, uint64_t gcol_rel,
                             uint32_t target_idx, std::string &out) {
  uint8_t hdr[16];
  size_t hsz = 8u + ctx.L;
  if (!ctx.read_rel(gcol_rel, hdr, hsz))
    return false;
  if (memcmp(hdr, "GCOL", 4) != 0 || hdr[4] != 1)
    return false;
  uint64_t col_sz = ctx.rd_len(hdr + 8);
  if (col_sz < hsz || col_sz > kMaxGcolBytes)
    return false;
  uint64_t abs_col = 0;
  if (!ctx.to_abs(gcol_rel, abs_col))
    return false;
  uint64_t pos = hsz;
  size_t ohdr_sz = 8u + ctx.L;
  int guard = 0;
  while (pos + ohdr_sz <= col_sz && guard++ < 4096) {
    uint8_t oh[16];
    if (!ctx.read_abs(abs_col + pos, oh, ohdr_sz))
      return false;
    uint16_t idx = rd_u16_le(oh);
    if (idx == 0)
      break;
    uint64_t osz = ctx.rd_len(oh + 8);
    if (osz > col_sz - pos - ohdr_sz)
      return false;
    if (idx == target_idx) {
      size_t take = (osz > kMaxAttrStrLen) ? kMaxAttrStrLen : (size_t)osz;
      std::vector<uint8_t> buf(take);
      if (take > 0 && !ctx.read_abs(abs_col + pos + ohdr_sz, &buf[0], take))
        return false;
      out = take ? sanitize_str(&buf[0], take, kMaxAttrStrLen) : "";
      return true;
    }
    uint64_t step = align8((size_t)(ohdr_sz + osz));
    if (step == 0 || step > col_sz - pos)
      break;
    pos += step;
  }
  return false;
}

/* ------------------------------------------------------------------------- */
/* Fractal Heap (FRHP/FHDB/FHIB) + v2 B-tree (BTHD/BTIN/BTLF)                */
/* ------------------------------------------------------------------------- */

static uint64_t fheap_row_block_size(const H5Fheap &fh, unsigned row) {
  if (row <= 1)
    return fh.starting_block_size;
  unsigned sh = row - 1u;
  if (sh >= 63u)
    return 0;
  return fh.starting_block_size << sh;
}

static unsigned fheap_iblock_rows(const H5Fheap &fh, uint64_t block_sz) {
  if (fh.table_width == 0 || fh.starting_block_size == 0)
    return 0;
  uint64_t q = block_sz / fh.table_width;
  if (q < fh.starting_block_size)
    return 0;
  unsigned l2_q = bits_for_count(q) - 1u;
  unsigned l2_s = bits_for_count(fh.starting_block_size) - 1u;
  return (l2_q >= l2_s) ? (l2_q - l2_s + 1u) : 0u;
}

static bool scan_fheap_block(H5Ctx &ctx, H5Fheap &fh, uint64_t rel_addr,
                             unsigned nrows, uint64_t &running_off,
                             std::set<uint64_t> &seen) {
  if (fh.dblocks.size() >= kMaxHeapBlocks || !seen.insert(rel_addr).second)
    return true;
  if (nrows == 0) {
    /* Direct block (FHDB) */
    uint8_t sig[4];
    if (!ctx.read_rel(rel_addr, sig, 4) || memcmp(sig, "FHDB", 4) != 0)
      return false;
    uint64_t abs_a = 0;
    if (!ctx.to_abs(rel_addr, abs_a))
      return false;
    unsigned obytes = (fh.max_heap_size_bits + 7u) / 8u;
    if (obytes < 1 || obytes > 8)
      return false;
    uint8_t hbuf[32];
    size_t hlen = 5u + ctx.O + obytes;
    if (!ctx.read_abs(abs_a, hbuf, hlen))
      return false;
    uint64_t heap_off = rd_un_le(hbuf + 5u + ctx.O, obytes);
    H5FheapBlock blk;
    blk.heap_off = heap_off;
    blk.size = running_off; /* passed in as expected block size by caller */
    blk.abs_addr = abs_a;
    fh.dblocks.push_back(blk);
    return true;
  }

  /* Indirect block (FHIB) */
  unsigned obytes = (fh.max_heap_size_bits + 7u) / 8u;
  if (obytes < 1 || obytes > 8)
    return false;
  size_t hdr_len = 5u + ctx.O + obytes;
  size_t per_dentry = (fh.io_filter_len > 0) ? ((size_t)ctx.O + ctx.L + 4u)
                                             : (size_t)ctx.O;
  size_t max_entries = (size_t)nrows * (size_t)fh.table_width;
  if (max_entries > 65536u) {
    ctx.mark_partial("fhib_too_many_entries");
    return false;
  }
  std::vector<uint8_t> ib(hdr_len + max_entries * std::max(per_dentry, (size_t)ctx.O) + 4u);
  size_t actual_sz = hdr_len;
  for (unsigned r = 0; r < nrows; r++) {
    uint64_t bsz = fheap_row_block_size(fh, r);
    actual_sz += (size_t)fh.table_width *
                 ((bsz <= fh.max_direct_block_size) ? per_dentry : (size_t)ctx.O);
  }
  if (actual_sz > kMaxHdrChunkBytes) {
    ctx.mark_partial("fhib_too_large");
    return false;
  }
  ib.resize(actual_sz);
  if (!ctx.read_rel(rel_addr, &ib[0], actual_sz) ||
      memcmp(&ib[0], "FHIB", 4) != 0)
    return false;

  size_t pos = hdr_len;
  for (unsigned r = 0; r < nrows; r++) {
    uint64_t bsz = fheap_row_block_size(fh, r);
    if (bsz == 0)
      break;
    bool is_dir = (bsz <= fh.max_direct_block_size);
    for (unsigned c = 0; c < fh.table_width; c++) {
      uint64_t child = ctx.rd_off(&ib[pos]);
      if (is_dir) {
        uint64_t fsz = (fh.io_filter_len > 0) ? ctx.rd_len(&ib[pos + ctx.O]) : bsz;
        pos += per_dentry;
        if (child == ctx.undef_addr())
          continue;
        if (fh.io_filter_len > 0 && fsz != bsz) {
          fh.filtered_skipped = true;
          ctx.mark_partial("filtered_fheap_block");
          continue;
        }
        uint64_t exp_sz = bsz;
        scan_fheap_block(ctx, fh, child, 0, exp_sz, seen);
      } else {
        pos += ctx.O;
        if (child == ctx.undef_addr())
          continue;
        unsigned sub_rows = fheap_iblock_rows(fh, bsz);
        if (sub_rows > 0) {
          uint64_t dummy = 0;
          scan_fheap_block(ctx, fh, child, sub_rows, dummy, seen);
        }
      }
    }
  }
  return true;
}

static bool load_fheap(H5Ctx &ctx, uint64_t rel_addr, H5Fheap &fh) {
  fh = H5Fheap();
  size_t sz = 14u + 2u * ctx.O + 10u * ctx.L + 2u + 2u * ctx.L + 4u + ctx.O + 2u;
  std::vector<uint8_t> b(sz);
  if (!ctx.read_rel(rel_addr, &b[0], sz))
    return false;
  if (memcmp(&b[0], "FRHP", 4) != 0 || b[4] != 0)
    return false;
  size_t p = 5;
  fh.heap_id_len = rd_u16_le(&b[p]); p += 2;
  fh.io_filter_len = rd_u16_le(&b[p]); p += 2;
  p += 1; /* flags */
  fh.max_managed_obj_size = rd_u32_le(&b[p]); p += 4;
  p += ctx.L; /* next huge obj id */
  p += ctx.O; /* btree huge addr */
  p += ctx.L; /* free space managed */
  p += ctx.O; /* free space mgr addr */
  p += ctx.L * 8u; /* managed/alloc/iter/num/size_huge/num_huge/size_tiny/num_tiny */
  fh.table_width = rd_u16_le(&b[p]); p += 2;
  fh.starting_block_size = ctx.rd_len(&b[p]); p += ctx.L;
  fh.max_direct_block_size = ctx.rd_len(&b[p]); p += ctx.L;
  fh.max_heap_size_bits = rd_u16_le(&b[p]); p += 2;
  p += 2; /* start rows root iblock */
  uint64_t root_addr = ctx.rd_off(&b[p]); p += ctx.O;
  uint16_t curr_rows = rd_u16_le(&b[p]);

  if (fh.heap_id_len < 2 || fh.max_heap_size_bits == 0 ||
      fh.max_heap_size_bits > 64 || fh.starting_block_size == 0 ||
      fh.max_direct_block_size < fh.starting_block_size ||
      fh.table_width == 0) {
    return false;
  }
  if (root_addr != ctx.undef_addr()) {
    if (fh.io_filter_len > 0 && curr_rows == 0) {
      fh.filtered_skipped = true;
      ctx.mark_partial("filtered_fheap_block");
      return false;
    }
    std::set<uint64_t> seen;
    uint64_t exp_sz = fh.starting_block_size;
    scan_fheap_block(ctx, fh, root_addr, curr_rows, exp_sz, seen);
  }
  fh.valid = true;
  return true;
}

static bool read_fheap_id(const H5Ctx &ctx, const H5Fheap &fh,
                          const uint8_t *id, size_t id_len,
                          std::vector<uint8_t> &out) {
  out.clear();
  if (!fh.valid || id_len < 2)
    return false;
  uint8_t id_type = (uint8_t)((id[0] >> 4) & 0x03u);
  if (id_type == 1) { /* tiny object stored inline */
    size_t tlen = (size_t)(id[0] & 0x0Fu) + 1u;
    if (tlen > id_len - 1u)
      return false;
    out.assign(id + 1, id + 1 + tlen);
    return true;
  }
  if (id_type != 0) {
    /* huge object (usually >64 KiB) or unknown */
    return false;
  }
  unsigned obytes = (fh.max_heap_size_bits + 7u) / 8u;
  if (1u + obytes >= id_len)
    return false;
  unsigned avail_len = (unsigned)(id_len - 1u - obytes);
  uint64_t max_obj = std::min<uint64_t>(fh.max_managed_obj_size,
                                        fh.max_direct_block_size);
  unsigned lbytes = std::min(avail_len, bytes_for_val(max_obj));
  if (lbytes == 0 || lbytes > 8)
    return false;
  uint64_t heap_off = rd_un_le(id + 1, obytes);
  uint64_t obj_len = rd_un_le(id + 1 + obytes, lbytes);
  if (obj_len == 0 || obj_len > kMaxMsgBytes)
    return false;
  for (size_t i = 0; i < fh.dblocks.size(); i++) {
    const H5FheapBlock &blk = fh.dblocks[i];
    if (heap_off >= blk.heap_off &&
        heap_off - blk.heap_off < blk.size &&
        obj_len <= blk.size - (heap_off - blk.heap_off)) {
      out.resize((size_t)obj_len);
      return ctx.read_abs(blk.abs_addr + (heap_off - blk.heap_off), &out[0],
                          (size_t)obj_len);
    }
  }
  return false;
}

struct BtreeV2Hdr {
  uint8_t type;
  uint32_t node_size;
  uint16_t record_size;
  uint16_t depth;
  uint64_t root_addr;
  uint16_t root_num_recs;
  uint64_t total_recs;
  std::vector<uint32_t> max_nrec_level;
  std::vector<unsigned> node_nrec_sz;
  std::vector<unsigned> total_nrec_sz;
};

static bool load_btree_v2_hdr(const H5Ctx &ctx, uint64_t rel_addr,
                              BtreeV2Hdr &h) {
  h = BtreeV2Hdr();
  size_t sz = 16u + ctx.O + 2u + ctx.L + 4u;
  std::vector<uint8_t> b(sz);
  if (!ctx.read_rel(rel_addr, &b[0], sz))
    return false;
  if (memcmp(&b[0], "BTHD", 4) != 0 || b[4] != 0)
    return false;
  h.type = b[5];
  h.node_size = rd_u32_le(&b[6]);
  h.record_size = rd_u16_le(&b[10]);
  h.depth = rd_u16_le(&b[12]);
  h.root_addr = ctx.rd_off(&b[16]);
  h.root_num_recs = rd_u16_le(&b[16u + ctx.O]);
  h.total_recs = ctx.rd_len(&b[18u + ctx.O]);
  if (h.node_size < 16 || h.node_size > kMaxHdrChunkBytes ||
      h.record_size == 0 || h.record_size > 1024 || h.depth > 16)
    return false;

  /* Mirror HDF5 H5B2__hdr_init per-level max record counts & integer widths */
  h.max_nrec_level.assign((size_t)h.depth + 1u, 0);
  h.node_nrec_sz.assign((size_t)h.depth + 1u, 0);
  h.total_nrec_sz.assign((size_t)h.depth + 1u, 0);

  uint32_t hdr_ovh = 10u; /* sig(4)+ver(1)+type(1)+checksum(4) */
  if (h.node_size <= hdr_ovh)
    return false;
  h.max_nrec_level[0] = (h.node_size - hdr_ovh) / h.record_size;
  h.node_nrec_sz[0] = 0;
  h.total_nrec_sz[0] = 0;
  uint64_t max_tot = h.max_nrec_level[0];
  for (unsigned lvl = 1; lvl <= h.depth; lvl++) {
    unsigned nrec_bytes = bytes_for_val(max_tot);
    unsigned tot_bytes = (lvl > 1) ? bytes_for_val(max_tot) : 0u;
    uint32_t child_ptr_sz = (uint32_t)ctx.O + nrec_bytes + tot_bytes;
    if (h.node_size <= hdr_ovh + child_ptr_sz)
      return false;
    uint32_t mn = (h.node_size - hdr_ovh - child_ptr_sz) /
                  (h.record_size + child_ptr_sz);
    h.max_nrec_level[lvl] = mn;
    h.node_nrec_sz[lvl] = nrec_bytes;
    h.total_nrec_sz[lvl] = tot_bytes;
    max_tot = ((uint64_t)mn + 1u) * max_tot + mn;
  }
  return true;
}

static bool walk_btree_v2(H5Ctx &ctx, const BtreeV2Hdr &h, uint64_t rel_addr,
                          unsigned depth, uint32_t num_recs,
                          size_t &nodes_seen, std::set<uint64_t> &seen,
                          std::vector<std::vector<uint8_t> > &recs_out,
                          size_t max_recs) {
  if (rel_addr == ctx.undef_addr() || num_recs == 0 ||
      recs_out.size() >= max_recs || nodes_seen >= kMaxBtreeNodes ||
      !seen.insert(rel_addr).second)
    return true;
  nodes_seen++;
  std::vector<uint8_t> nb(h.node_size);
  if (!ctx.read_rel(rel_addr, &nb[0], h.node_size))
    return false;
  if (depth == 0) {
    if (memcmp(&nb[0], "BTLF", 4) != 0 || nb[4] != 0)
      return false;
    size_t pos = 6u;
    for (uint32_t i = 0; i < num_recs && recs_out.size() < max_recs; i++) {
      if (pos + h.record_size > h.node_size - 4u)
        return false;
      recs_out.push_back(
          std::vector<uint8_t>(&nb[pos], &nb[pos + h.record_size]));
      pos += h.record_size;
    }
    return true;
  }
  if (memcmp(&nb[0], "BTIN", 4) != 0 || nb[4] != 0)
    return false;
  size_t pos = 6u;
  size_t recs_end = pos + (size_t)num_recs * h.record_size;
  if (recs_end > h.node_size - 4u)
    return false;
  for (uint32_t i = 0; i < num_recs && recs_out.size() < max_recs; i++) {
    recs_out.push_back(
        std::vector<uint8_t>(&nb[pos], &nb[pos + h.record_size]));
    pos += h.record_size;
  }
  unsigned nr_sz = h.node_nrec_sz[depth];
  unsigned tot_sz = h.total_nrec_sz[depth];
  for (uint32_t i = 0; i <= num_recs && recs_out.size() < max_recs; i++) {
    size_t csz = (size_t)ctx.O + nr_sz + tot_sz;
    if (pos + csz > h.node_size - 4u)
      break;
    uint64_t child = ctx.rd_off(&nb[pos]);
    uint32_t cn = (uint32_t)rd_un_le(&nb[pos + ctx.O], nr_sz);
    pos += csz;
    walk_btree_v2(ctx, h, child, depth - 1u, cn, nodes_seen, seen, recs_out,
                  max_recs);
  }
  return true;
}

static void collect_dense_links(H5Ctx &ctx, const uint8_t *li_data,
                                size_t li_len, std::vector<H5Link> &links,
                                size_t max_links) {
  if (li_len < 2u + 2u * ctx.O || li_data[0] != 0)
    return;
  uint8_t flags = li_data[1];
  size_t pos = 2u;
  if (flags & 0x01u) {
    if (8u > li_len - pos)
      return;
    pos += 8u;
  }
  if (2u * ctx.O > li_len - pos)
    return;
  uint64_t fh_addr = ctx.rd_off(li_data + pos);
  uint64_t bt_addr = ctx.rd_off(li_data + pos + ctx.O);
  if (fh_addr == ctx.undef_addr() || bt_addr == ctx.undef_addr())
    return;
  H5Fheap fh;
  if (!load_fheap(ctx, fh_addr, fh))
    return;
  BtreeV2Hdr bh;
  if (!load_btree_v2_hdr(ctx, bt_addr, bh) || bh.type != 5)
    return;
  std::vector<std::vector<uint8_t> > recs;
  size_t nodes = 0;
  std::set<uint64_t> seen;
  walk_btree_v2(ctx, bh, bh.root_addr, bh.depth, bh.root_num_recs, nodes, seen,
                recs, max_links);
  /* Type 5 record: 4-byte hash + heap_id (fh.heap_id_len bytes) */
  for (size_t i = 0; i < recs.size() && links.size() < max_links; i++) {
    if (recs[i].size() < 4u + fh.heap_id_len)
      continue;
    std::vector<uint8_t> msg;
    if (!read_fheap_id(ctx, fh, &recs[i][4], fh.heap_id_len, msg))
      continue;
    H5Link lk;
    if (decode_link(ctx, &msg[0], msg.size(), lk))
      links.push_back(lk);
  }
}

/* ------------------------------------------------------------------------- */
/* Old-style group traversal: TREE(type 0) + SNOD + HEAP                     */
/* ------------------------------------------------------------------------- */

static bool read_local_heap_str(const H5Ctx &ctx, uint64_t seg_abs,
                                uint64_t seg_len, uint64_t str_off,
                                std::string &out) {
  if (str_off >= seg_len)
    return false;
  size_t take = (size_t)std::min<uint64_t>(seg_len - str_off, 256u);
  uint8_t buf[256];
  if (!ctx.read_abs(seg_abs + str_off, buf, take))
    return false;
  const uint8_t *z = (const uint8_t *)memchr(buf, '\0', take);
  size_t slen = z ? (size_t)(z - buf) : take;
  out = sanitize_str(buf, slen, 256);
  return true;
}

static void walk_symtab_btree(H5Ctx &ctx, uint64_t bt_rel, uint64_t seg_abs,
                              uint64_t seg_len, std::set<uint64_t> &seen,
                              std::vector<H5Link> &links, size_t max_links,
                              int depth) {
  if (depth > 16 || links.size() >= max_links || seen.size() >= kMaxBtreeNodes ||
      !seen.insert(bt_rel).second)
    return;
  uint8_t hdr[8];
  if (!ctx.read_rel(bt_rel, hdr, 8) || memcmp(hdr, "TREE", 4) != 0 ||
      hdr[4] != 0)
    return;
  uint8_t level = hdr[5];
  uint16_t used = rd_u16_le(hdr + 6);
  if (used > 4096)
    return;
  uint64_t abs_bt = 0;
  if (!ctx.to_abs(bt_rel, abs_bt))
    return;
  size_t keys_off = 8u + 2u * ctx.O;
  size_t body_sz = (size_t)used * ((size_t)ctx.L + ctx.O) + ctx.L;
  /* For B-tree v1 type 0, each key is size_of_lengths (heap offset) */
  std::vector<uint8_t> body(body_sz);
  if (!ctx.read_abs(abs_bt + keys_off, &body[0], body_sz))
    return;
  for (uint16_t i = 0; i < used && links.size() < max_links; i++) {
    uint64_t child = ctx.rd_off(&body[(size_t)i * ((size_t)ctx.L + ctx.O) + ctx.L]);
    if (level > 0) {
      walk_symtab_btree(ctx, child, seg_abs, seg_len, seen, links, max_links,
                        depth + 1);
    } else {
      uint8_t shdr[8];
      if (!ctx.read_rel(child, shdr, 8) || memcmp(shdr, "SNOD", 4) != 0 ||
          shdr[4] != 1)
        continue;
      uint16_t nsym = rd_u16_le(shdr + 6);
      if (nsym > 4096)
        continue;
      uint64_t abs_snod = 0;
      if (!ctx.to_abs(child, abs_snod))
        continue;
      size_t ent_sz = (size_t)ctx.O * 2u + 24u;
      std::vector<uint8_t> ents((size_t)nsym * ent_sz);
      if (nsym > 0 && !ctx.read_abs(abs_snod + 8u, &ents[0], ents.size()))
        continue;
      for (uint16_t k = 0; k < nsym && links.size() < max_links; k++) {
        const uint8_t *ep = &ents[(size_t)k * ent_sz];
        uint64_t name_off = ctx.rd_off(ep);
        uint64_t obj_addr = ctx.rd_off(ep + ctx.O);
        uint32_t cache_type = rd_u32_le(ep + (size_t)ctx.O * 2u);
        H5Link lk;
        if (!read_local_heap_str(ctx, seg_abs, seg_len, name_off, lk.name))
          continue;
        if (cache_type == 2) {
          lk.type = 1; /* soft link */
          uint32_t sl_off = rd_u32_le(ep + (size_t)ctx.O * 2u + 8u);
          read_local_heap_str(ctx, seg_abs, seg_len, sl_off, lk.target);
        } else {
          lk.type = 0;
          lk.obj_addr = obj_addr;
        }
        links.push_back(lk);
      }
    }
  }
}

static void collect_symtab_links(H5Ctx &ctx, const uint8_t *st_data,
                                 size_t st_len, std::vector<H5Link> &links,
                                 size_t max_links) {
  if (st_len < (size_t)ctx.O * 2u)
    return;
  uint64_t bt_rel = ctx.rd_off(st_data);
  uint64_t heap_rel = ctx.rd_off(st_data + ctx.O);
  if (bt_rel == ctx.undef_addr() || heap_rel == ctx.undef_addr())
    return;
  size_t hsz = 8u + 2u * ctx.L + ctx.O;
  uint8_t hbuf[32];
  if (!ctx.read_rel(heap_rel, hbuf, hsz) || memcmp(hbuf, "HEAP", 4) != 0 ||
      hbuf[4] != 0)
    return;
  uint64_t seg_len = ctx.rd_len(hbuf + 8);
  uint64_t seg_rel = ctx.rd_off(hbuf + 8 + 2u * ctx.L);
  uint64_t seg_abs = 0;
  if (!ctx.to_abs(seg_rel, seg_abs))
    return;
  if (seg_len > ctx.file_size - seg_abs)
    seg_len = ctx.file_size - seg_abs;
  std::set<uint64_t> seen;
  walk_symtab_btree(ctx, bt_rel, seg_abs, seg_len, seen, links, max_links, 0);
}

/* ------------------------------------------------------------------------- */
/* Attribute decoder (compact 0x000C & dense 0x0015)                         */
/* ------------------------------------------------------------------------- */

static bool format_scalar_attr_json(const H5Ctx &ctx, const H5TypeInfo &ti,
                                    const H5SpaceInfo &si,
                                    const uint8_t *val, size_t vlen,
                                    std::string &json_out,
                                    std::string &plain_str_out) {
  plain_str_out.clear();
  bool one_elem = (si.kind == 0) ||
                  (si.kind == 1 && si.dims.size() == 1 && si.dims[0] == 1) ||
                  (si.kind == 1 && si.dims.empty());
  if (!one_elem)
    return false;
  char buf[64];
  if (ti.is_fixed_str) {
    if (vlen == 0)
      return false;
    size_t take = std::min<size_t>(vlen, ti.size ? ti.size : vlen);
    plain_str_out = sanitize_str(val, take, kMaxAttrStrLen);
    /* JSON-encode in caller helper using temp flag: return raw string with prefix */
    json_out = "\x01" + plain_str_out;
    return true;
  }
  if (ti.is_vlen_str) {
    if (vlen < 8u + ctx.O)
      return false;
    uint64_t gcol_addr = ctx.rd_off(val + 4u);
    uint32_t obj_idx = rd_u32_le(val + 4u + ctx.O);
    if (!read_gcol_object(ctx, gcol_addr, obj_idx, plain_str_out))
      return false;
    json_out = "\x01" + plain_str_out;
    return true;
  }
  if (ti.is_int && (ti.size == 1 || ti.size == 2 || ti.size == 4 || ti.size == 8) &&
      vlen >= ti.size) {
    uint64_t u = rd_un_e(val, ti.size, ti.big_endian);
    if (ti.is_signed) {
      int64_t s = sign_extend(u, ti.bit_prec ? ti.bit_prec : ti.size * 8u);
      snprintf(buf, sizeof(buf), "%lld", (long long)s);
    } else {
      snprintf(buf, sizeof(buf), "%llu", (unsigned long long)u);
    }
    json_out = buf;
    return true;
  }
  if (ti.is_float && vlen >= ti.size) {
    double dv = 0.0;
    if (ti.size == 2)
      dv = f16_to_double(ti.big_endian ? rd_u16_be(val) : rd_u16_le(val));
    else if (ti.size == 4)
      dv = (double)rd_f32_e(val, ti.big_endian);
    else if (ti.size == 8)
      dv = rd_f64_e(val, ti.big_endian);
    else
      return false;
    if (!isfinite(dv))
      json_out = "null";
    else {
      snprintf(buf, sizeof(buf), "%.10g", dv);
      json_out = buf;
    }
    return true;
  }
  return false;
}

static std::string to_json_literal_from_encoded(const std::string &enc) {
  if (enc.empty() || enc[0] != '\x01')
    return enc;
  std::string out = "\"";
  size_t len = enc.size();
  for (size_t i = 1; i < len; i++) {
    unsigned char c = (unsigned char)enc[i];
    if (c == '"')
      out += "\\\"";
    else if (c == '\\')
      out += "\\\\";
    else if (c == '\b')
      out += "\\b";
    else if (c == '\f')
      out += "\\f";
    else if (c == '\n')
      out += "\\n";
    else if (c == '\r')
      out += "\\r";
    else if (c == '\t')
      out += "\\t";
    else if (c < 0x20) {
      char u[8];
      snprintf(u, sizeof(u), "\\u%04x", (unsigned)c);
      out += u;
    } else if (c < 0x80) {
      out.push_back((char)c);
    } else {
      size_t need = 0;
      if ((c & 0xE0) == 0xC0 && c >= 0xC2) need = 2;
      else if ((c & 0xF0) == 0xE0) need = 3;
      else if ((c & 0xF8) == 0xF0 && c <= 0xF4) need = 4;
      bool ok = (need >= 2 && i + need <= len);
      if (ok) {
        for (size_t k = 1; k < need; k++) {
          if (((unsigned char)enc[i + k] & 0xC0) != 0x80) { ok = false; break; }
        }
        if (ok && need == 3) {
          unsigned char c1 = (unsigned char)enc[i + 1];
          if ((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 >= 0xA0)) ok = false;
        } else if (ok && need == 4) {
          unsigned char c1 = (unsigned char)enc[i + 1];
          if ((c == 0xF0 && c1 < 0x90) || (c == 0xF4 && c1 >= 0x90)) ok = false;
        }
      }
      if (ok) {
        out.append(enc, i, need);
        i += need - 1;
      } else {
        out += "\xEF\xBF\xBD";
      }
    }
  }
  out.push_back('"');
  return out;
}

static void decode_attr_msg(H5Ctx &ctx, const uint8_t *d, size_t n,
                            bool emit_attr, std::vector<AttrVal> &attrs,
                            bool &nc4_marker) {
  if (n < 8)
    return;
  uint8_t ver = d[0];
  uint8_t flags = d[1];
  uint16_t name_sz = rd_u16_le(d + 2);
  uint16_t dt_sz = rd_u16_le(d + 4);
  uint16_t ds_sz = rd_u16_le(d + 6);
  size_t pos = 8u;
  if (ver == 3) {
    if (pos >= n)
      return;
    pos++; /* charset encoding */
  } else if (ver != 1 && ver != 2) {
    return;
  }
  size_t name_step = (ver == 1) ? align8(name_sz) : (size_t)name_sz;
  size_t dt_step = (ver == 1) ? align8(dt_sz) : (size_t)dt_sz;
  size_t ds_step = (ver == 1) ? align8(ds_sz) : (size_t)ds_sz;
  if (name_step > n - pos)
    return;
  std::string aname = sanitize_str(d + pos, name_sz, 128);
  pos += name_step;
  if (dt_step > n - pos)
    return;
  const uint8_t *dt_ptr = d + pos;
  size_t dt_len = dt_sz;
  pos += dt_step;
  if (ds_step > n - pos)
    return;
  const uint8_t *ds_ptr = d + pos;
  size_t ds_len = ds_sz;
  pos += ds_step;

  if (aname == "_NCProperties" || aname == "_Netcdf4Dimid" ||
      aname == "DIMENSION_LIST") {
    nc4_marker = true;
  }

  if (!emit_attr && aname != "CLASS")
    return;
  if (emit_attr && attrs.size() >= ctx.max_attrs)
    return;

  std::vector<uint8_t> dt_res, ds_res;
  if (flags & 0x01u) {
    std::vector<uint8_t> raw(dt_ptr, dt_ptr + dt_len);
    if (!resolve_shared_msg(ctx, 0x0003u, raw, 0, dt_res))
      return;
    dt_ptr = &dt_res[0];
    dt_len = dt_res.size();
  }
  if (flags & 0x02u) {
    std::vector<uint8_t> raw(ds_ptr, ds_ptr + ds_len);
    if (!resolve_shared_msg(ctx, 0x0001u, raw, 0, ds_res))
      return;
    ds_ptr = &ds_res[0];
    ds_len = ds_res.size();
  }

  H5TypeInfo ti;
  size_t tc = 0;
  if (!decode_datatype(dt_ptr, dt_len, tc, ti))
    return;
  H5SpaceInfo si;
  if (!decode_dataspace(ctx, ds_ptr, ds_len, si))
    return;
  std::string enc, plain;
  if (!format_scalar_attr_json(ctx, ti, si, d + pos, n - pos, enc, plain))
    return;
  if (aname == "CLASS" && plain == "DIMENSION_SCALE")
    nc4_marker = true;
  if (emit_attr && attrs.size() < ctx.max_attrs) {
    AttrVal av;
    av.name = aname;
    av.json_raw = to_json_literal_from_encoded(enc);
    attrs.push_back(av);
  }
}

static void collect_dense_attrs(H5Ctx &ctx, const uint8_t *ai_data,
                                size_t ai_len, bool emit_attr,
                                std::vector<AttrVal> &attrs,
                                bool &nc4_marker) {
  if (ai_len < 2u + 2u * ctx.O || ai_data[0] != 0)
    return;
  uint8_t flags = ai_data[1];
  size_t pos = 2u;
  if (flags & 0x01u) {
    if (2u > ai_len - pos)
      return;
    pos += 2u;
  }
  if (2u * ctx.O > ai_len - pos)
    return;
  uint64_t fh_addr = ctx.rd_off(ai_data + pos);
  uint64_t bt_addr = ctx.rd_off(ai_data + pos + ctx.O);
  if (fh_addr == ctx.undef_addr() || bt_addr == ctx.undef_addr())
    return;
  H5Fheap fh;
  if (!load_fheap(ctx, fh_addr, fh))
    return;
  BtreeV2Hdr bh;
  if (!load_btree_v2_hdr(ctx, bt_addr, bh) || bh.type != 8)
    return;
  std::vector<std::vector<uint8_t> > recs;
  size_t nodes = 0;
  std::set<uint64_t> seen;
  size_t max_scan = std::max<size_t>(ctx.max_attrs, 32u);
  walk_btree_v2(ctx, bh, bh.root_addr, bh.depth, bh.root_num_recs, nodes, seen,
                recs, max_scan);
  /* Type 8 record: heap_id (fh.heap_id_len) + msg_flags(1) + creation_order(4) + hash(4) */
  for (size_t i = 0; i < recs.size(); i++) {
    if (recs[i].size() < fh.heap_id_len)
      continue;
    std::vector<uint8_t> msg;
    if (!read_fheap_id(ctx, fh, &recs[i][0], fh.heap_id_len, msg))
      continue;
    decode_attr_msg(ctx, &msg[0], msg.size(), emit_attr, attrs, nc4_marker);
  }
}

/* ------------------------------------------------------------------------- */
/* Recursive HDF5 object walk                                                */
/* ------------------------------------------------------------------------- */

static bool safe_mul_u64(uint64_t a, uint64_t b, uint64_t &out) {
  if (a == 0 || b == 0) {
    out = 0;
    return true;
  }
  if (a > UINT64_MAX / b)
    return false;
  out = a * b;
  return true;
}

static void walk_h5_object(H5Ctx &ctx, FileRec &frec, uint64_t rel_addr,
                           const std::string &path, uint32_t depth) {
  if (frec.objects.size() >= ctx.max_objs) {
    frec.truncated = true;
    return;
  }
  std::map<uint64_t, std::string>::iterator vit = ctx.visited_names.find(rel_addr);
  if (vit != ctx.visited_names.end()) {
    /* Hard link cycle or alias: emit soft reference note without looping */
    ObjRec alias;
    alias.object_path = path;
    alias.kind = "hard_link";
    alias.link_target = vit->second;
    frec.objects.push_back(alias);
    return;
  }

  std::vector<H5Msg> msgs;
  if (!read_object_header_msgs(ctx, rel_addr, msgs)) {
    ctx.mark_partial("ohdr_unreadable");
    return;
  }
  ctx.visited_names[rel_addr] = path;

  bool has_ds = false, has_dt = false, has_layout = false;
  bool is_group = false;
  H5SpaceInfo si;
  H5TypeInfo ti;
  ObjRec obj;
  obj.object_path = path;
  std::vector<H5Link> children;

  for (size_t i = 0; i < msgs.size(); i++) {
    const H5Msg &m = msgs[i];
    if (m.data.empty())
      continue;
    switch (m.type) {
    case 0x0001u:
      if (decode_dataspace(ctx, &m.data[0], m.data.size(), si))
        has_ds = true;
      break;
    case 0x0002u:
      is_group = true;
      collect_dense_links(ctx, &m.data[0], m.data.size(), children,
                          ctx.max_objs);
      break;
    case 0x0003u: {
      size_t tc = 0;
      if (decode_datatype(&m.data[0], m.data.size(), tc, ti))
        has_dt = true;
      break;
    }
    case 0x0006u: {
      is_group = true;
      H5Link lk;
      if (decode_link(ctx, &m.data[0], m.data.size(), lk))
        children.push_back(lk);
      break;
    }
    case 0x0008u:
      if (decode_layout(ctx, &m.data[0], m.data.size(), obj))
        has_layout = true;
      break;
    case 0x000Bu:
      decode_filters(&m.data[0], m.data.size(), obj.filters);
      break;
    case 0x000Cu:
      decode_attr_msg(ctx, &m.data[0], m.data.size(), ctx.collect_attrs,
                      obj.attrs, frec.has_netcdf_marker);
      break;
    case 0x0011u:
      is_group = true;
      collect_symtab_links(ctx, &m.data[0], m.data.size(), children,
                           ctx.max_objs);
      break;
    case 0x0015u:
      collect_dense_attrs(ctx, &m.data[0], m.data.size(), ctx.collect_attrs,
                          obj.attrs, frec.has_netcdf_marker);
      break;
    default:
      break;
    }
  }

  if (is_group || (!has_ds && !has_layout && !has_dt)) {
    obj.kind = "group";
    frec.objects.push_back(obj);
    if (depth >= ctx.max_depth) {
      if (!children.empty())
        frec.truncated = true;
      return;
    }
    for (size_t i = 0; i < children.size(); i++) {
      if (frec.objects.size() >= ctx.max_objs) {
        frec.truncated = true;
        return;
      }
      std::string cpath =
          (path == "/") ? ("/" + children[i].name) : (path + "/" + children[i].name);
      if (children[i].type == 0) {
        walk_h5_object(ctx, frec, children[i].obj_addr, cpath, depth + 1u);
      } else {
        ObjRec lk;
        lk.object_path = cpath;
        lk.kind = (children[i].type == 1) ? "soft_link" : "ext_link";
        lk.link_target = children[i].target;
        frec.objects.push_back(lk);
      }
    }
    return;
  }

  if (has_dt && !has_ds && !has_layout) {
    obj.kind = "datatype";
    obj.dtype = ti.name;
    obj.elem_size = ti.size;
    frec.objects.push_back(obj);
    return;
  }

  obj.kind = "dataset";
  obj.has_shape = has_ds;
  if (has_ds) {
    obj.scalar_space = (si.kind == 0);
    obj.null_space = (si.kind == 2);
    obj.shape = si.dims;
    obj.unlimited = si.unlimited;
  }
  if (has_dt) {
    obj.dtype = ti.name;
    obj.elem_size = ti.size;
  }
  if (has_ds && has_dt && !ti.is_vlen_str && si.kind != 2 && obj.elem_size > 0) {
    uint64_t total = obj.elem_size;
    bool ok = true;
    for (size_t i = 0; i < si.dims.size(); i++) {
      if (!safe_mul_u64(total, si.dims[i], total)) {
        ok = false;
        break;
      }
    }
    if (ok) {
      obj.uncompressed_bytes = total;
      obj.has_uncomp_bytes = true;
    }
  }
  frec.total_datasets++;
  if (!obj.filters.empty())
    frec.compressed_datasets++;
  else if (obj.layout != "virtual")
    frec.uncompressed_datasets++;
  frec.objects.push_back(obj);
}

static bool inspect_hdf5(FILE *fp, uint64_t file_size, uint64_t sb_off,
                         bool is_mat73, uint32_t max_depth, uint32_t max_objs,
                         uint32_t max_attrs, bool collect_attrs,
                         FileRec &frec) {
  H5Ctx ctx;
  ctx.fp = fp;
  ctx.file_size = file_size;
  ctx.max_depth = max_depth;
  ctx.max_objs = max_objs;
  ctx.max_attrs = max_attrs;
  ctx.collect_attrs = collect_attrs;

  int sb_ver = -1;
  if (!parse_h5_superblock(ctx, sb_off, sb_ver)) {
    frec.format = is_mat73 ? "mat73" : "hdf5";
    frec.superblock_ver = sb_ver;
    frec.userblock_bytes = sb_off;
    frec.status = "invalid";
    frec.warning = "invalid_or_truncated_superblock";
    return true;
  }

  frec.superblock_ver = sb_ver;
  frec.userblock_bytes = sb_off;
  frec.offset_size = ctx.O;
  frec.length_size = ctx.L;
  walk_h5_object(ctx, frec, ctx.root_addr, "/", 0);
  if (frec.has_netcdf_marker)
    frec.format = "netcdf4";
  else if (is_mat73)
    frec.format = "mat73";
  else
    frec.format = "hdf5";

  if (ctx.partial || frec.truncated) {
    frec.status = "partial";
    frec.warning = ctx.warning.empty() ? "object_or_depth_limit_reached"
                                       : ctx.warning;
  } else {
    frec.status = "ok";
  }
  return true;
}

/* ------------------------------------------------------------------------- */
/* NetCDF Classic parser (CDF-1, CDF-2, CDF-5)                               */
/* ------------------------------------------------------------------------- */

static const char *cdf_type_name(uint32_t t, uint64_t &esz) {
  switch (t) {
  case 1: esz = 1; return "int8";
  case 2: esz = 1; return "char";
  case 3: esz = 2; return "int16_be";
  case 4: esz = 4; return "int32_be";
  case 5: esz = 4; return "float32_be";
  case 6: esz = 8; return "float64_be";
  case 7: esz = 1; return "uint8";
  case 8: esz = 2; return "uint16_be";
  case 9: esz = 4; return "uint32_be";
  case 10: esz = 8; return "int64_be";
  case 11: esz = 8; return "uint64_be";
  default: esz = 0; return "unknown";
  }
}

struct CdfReader {
  FILE *fp;
  uint64_t file_size;
  uint64_t pos;
  bool is_cdf5;
  bool is_64off;
  CdfReader(FILE *f, uint64_t sz, int ver)
      : fp(f), file_size(sz), pos(0), is_cdf5(ver == 5),
        is_64off(ver == 2 || ver == 5) {}
  bool read_bytes(void *dst, size_t n) {
    if (pos > file_size || n > file_size - pos)
      return false;
    if (n == 0)
      return true;
    if (seek64(fp, pos) != 0)
      return false;
    if (fread(dst, 1, n, fp) != n)
      return false;
    pos += n;
    return true;
  }
  bool read_u32(uint32_t &out) {
    uint8_t b[4];
    if (!read_bytes(b, 4))
      return false;
    out = rd_u32_be(b);
    return true;
  }
  bool read_non_neg(uint64_t &out) {
    if (!is_cdf5) {
      uint32_t u = 0;
      if (!read_u32(u))
        return false;
      out = u;
      return true;
    }
    uint8_t b[8];
    if (!read_bytes(b, 8))
      return false;
    out = rd_u64_be(b);
    return true;
  }
  bool read_str(std::string &out) {
    uint64_t slen = 0;
    if (!read_non_neg(slen) || slen > 65536u)
      return false;
    uint64_t pad = align4_u64(slen);
    if (pad > file_size - pos)
      return false;
    size_t take = (size_t)std::min<uint64_t>(slen, 256u);
    std::vector<uint8_t> buf(take);
    if (take > 0) {
      if (seek64(fp, pos) != 0 || fread(&buf[0], 1, take, fp) != take)
        return false;
    }
    pos += pad;
    out = take ? sanitize_str(&buf[0], take, 256) : "";
    return true;
  }
  bool read_attrs(bool keep, uint32_t max_attrs, std::vector<AttrVal> &attrs) {
    uint32_t tag = 0;
    if (!read_u32(tag))
      return false;
    if (tag == 0) {
      uint64_t z = 0;
      return read_non_neg(z);
    }
    if (tag != 0x0000000Cu)
      return false;
    uint64_t nelems = 0;
    if (!read_non_neg(nelems) || nelems > 65536u)
      return false;
    for (uint64_t i = 0; i < nelems; i++) {
      std::string aname;
      uint32_t nct = 0;
      uint64_t nval = 0;
      if (!read_str(aname) || !read_u32(nct) || !read_non_neg(nval))
        return false;
      uint64_t esz = 0;
      cdf_type_name(nct, esz);
      if (esz == 0)
        return false;
      uint64_t raw_bytes = 0;
      if (!safe_mul_u64(nval, esz, raw_bytes))
        return false;
      uint64_t pad_bytes = align4_u64(raw_bytes);
      if (pad_bytes > file_size - pos)
        return false;
      if (keep && attrs.size() < max_attrs) {
        if (nct == 2 && nval > 0) {
          size_t take = (size_t)std::min<uint64_t>(raw_bytes, kMaxAttrStrLen);
          std::vector<uint8_t> buf(take);
          if (seek64(fp, pos) == 0 && fread(&buf[0], 1, take, fp) == take) {
            AttrVal av;
            av.name = aname;
            av.json_raw =
                to_json_literal_from_encoded("\x01" + sanitize_str(&buf[0], take));
            attrs.push_back(av);
          }
        } else if (nval == 1 && raw_bytes <= 8) {
          uint8_t b[8];
          if (seek64(fp, pos) == 0 &&
              fread(b, 1, (size_t)raw_bytes, fp) == (size_t)raw_bytes) {
            char tmp[64];
            bool ok = true;
            if (nct == 1) snprintf(tmp, sizeof(tmp), "%d", (int)(int8_t)b[0]);
            else if (nct == 3) snprintf(tmp, sizeof(tmp), "%d", (int)(int16_t)rd_u16_be(b));
            else if (nct == 4) snprintf(tmp, sizeof(tmp), "%d", (int)(int32_t)rd_u32_be(b));
            else if (nct == 5) {
              double fv = (double)rd_f32_e(b, true);
              if (!isfinite(fv)) strcpy(tmp, "null");
              else snprintf(tmp, sizeof(tmp), "%.10g", fv);
            } else if (nct == 6) {
              double dv = rd_f64_e(b, true);
              if (!isfinite(dv)) strcpy(tmp, "null");
              else snprintf(tmp, sizeof(tmp), "%.10g", dv);
            } else if (nct == 7) snprintf(tmp, sizeof(tmp), "%u", (unsigned)b[0]);
            else if (nct == 8) snprintf(tmp, sizeof(tmp), "%u", (unsigned)rd_u16_be(b));
            else if (nct == 9) snprintf(tmp, sizeof(tmp), "%u", (unsigned)rd_u32_be(b));
            else if (nct == 10) snprintf(tmp, sizeof(tmp), "%lld", (long long)(int64_t)rd_u64_be(b));
            else if (nct == 11) snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)rd_u64_be(b));
            else ok = false;
            if (ok) {
              AttrVal av;
              av.name = aname;
              av.json_raw = tmp;
              attrs.push_back(av);
            }
          }
        }
      }
      pos += pad_bytes;
    }
    return true;
  }
};

static bool inspect_netcdf_classic(FILE *fp, uint64_t file_size, int ver,
                                   uint32_t max_objs, uint32_t max_attrs,
                                   bool collect_attrs, FileRec &frec) {
  frec.format = "netcdf-classic";
  frec.superblock_ver = ver;
  frec.offset_size = (ver == 1) ? 4 : 8;
  frec.length_size = (ver == 5) ? 8 : 4;
  CdfReader r(fp, file_size, ver);
  r.pos = 4;

  uint64_t numrecs = 0;
  if (!r.read_non_neg(numrecs)) {
    frec.status = "invalid";
    frec.warning = "truncated_cdf_header";
    return true;
  }
  uint64_t streaming = (ver == 5) ? 0xFFFFFFFFFFFFFFFFULL : 0xFFFFFFFFULL;
  if (numrecs != streaming) {
    frec.has_numrecs = true;
    frec.numrecs = numrecs;
  }

  /* dim_list */
  std::vector<uint64_t> dim_lens;
  std::vector<bool> dim_unlim;
  uint32_t dtag = 0;
  if (!r.read_u32(dtag)) {
    frec.status = "invalid";
    frec.warning = "truncated_dim_list";
    return true;
  }
  if (dtag == 0) {
    uint64_t z = 0;
    if (!r.read_non_neg(z)) {
      frec.status = "invalid";
      return true;
    }
  } else if (dtag == 0x0000000Au) {
    uint64_t nd = 0;
    if (!r.read_non_neg(nd) || nd > 65536u) {
      frec.status = "invalid";
      return true;
    }
    for (uint64_t i = 0; i < nd; i++) {
      std::string dname;
      uint64_t dlen = 0;
      if (!r.read_str(dname) || !r.read_non_neg(dlen)) {
        frec.status = "partial";
        frec.warning = "truncated_dim_entry";
        return true;
      }
      dim_lens.push_back(dlen == 0 ? frec.numrecs : dlen);
      dim_unlim.push_back(dlen == 0);
    }
  } else {
    frec.status = "invalid";
    frec.warning = "unexpected_dim_tag";
    return true;
  }

  if (!r.read_attrs(collect_attrs, max_attrs, frec.global_attrs)) {
    frec.status = "partial";
    frec.warning = "truncated_global_attrs";
    return true;
  }

  /* var_list */
  uint32_t vtag = 0;
  if (!r.read_u32(vtag)) {
    frec.status = "partial";
    frec.warning = "truncated_var_list";
    return true;
  }
  if (vtag == 0) {
    uint64_t z = 0;
    r.read_non_neg(z);
    frec.status = "ok";
    return true;
  }
  if (vtag != 0x0000000Bu) {
    frec.status = "partial";
    frec.warning = "unexpected_var_tag";
    return true;
  }
  uint64_t nvars = 0;
  if (!r.read_non_neg(nvars) || nvars > 65536u) {
    frec.status = "partial";
    return true;
  }
  for (uint64_t i = 0; i < nvars; i++) {
    if (frec.objects.size() >= max_objs) {
      frec.truncated = true;
      frec.status = "partial";
      frec.warning = "object_limit_reached";
      return true;
    }
    std::string vname;
    uint64_t ndims = 0;
    if (!r.read_str(vname) || !r.read_non_neg(ndims) || ndims > 64) {
      frec.status = "partial";
      frec.warning = "truncated_var_entry";
      return true;
    }
    ObjRec obj;
    obj.object_path = "/" + vname;
    obj.kind = "dataset";
    obj.layout = "contiguous";
    obj.has_shape = true;
    obj.scalar_space = (ndims == 0);
    for (uint64_t d = 0; d < ndims; d++) {
      uint64_t did = 0;
      if (!r.read_non_neg(did) || did >= dim_lens.size()) {
        frec.status = "partial";
        frec.warning = "invalid_dimid";
        return true;
      }
      obj.shape.push_back(dim_lens[(size_t)did]);
      obj.unlimited.push_back(dim_unlim[(size_t)did]);
    }
    if (!r.read_attrs(collect_attrs, max_attrs, obj.attrs)) {
      frec.status = "partial";
      frec.warning = "truncated_var_attrs";
      return true;
    }
    uint32_t nct = 0;
    uint64_t vsize = 0;
    uint64_t boff = 0;
    if (!r.read_u32(nct) || !r.read_non_neg(vsize)) {
      frec.status = "partial";
      return true;
    }
    if (r.is_64off) {
      uint8_t b[8];
      if (!r.read_bytes(b, 8)) {
        frec.status = "partial";
        return true;
      }
      boff = rd_u64_be(b);
    } else {
      uint32_t u = 0;
      if (!r.read_u32(u)) {
        frec.status = "partial";
        return true;
      }
      boff = u;
    }
    (void)boff;
    uint64_t esz = 0;
    obj.dtype = cdf_type_name(nct, esz);
    obj.elem_size = esz;
    if (vsize > 0) {
      obj.uncompressed_bytes = vsize;
      obj.has_uncomp_bytes = true;
    }
    frec.total_datasets++;
    frec.uncompressed_datasets++;
    frec.objects.push_back(obj);
  }
  frec.status = "ok";
  return true;
}

/* ------------------------------------------------------------------------- */
/* Plugin state, option parsing, JSONL emission                              */
/* ------------------------------------------------------------------------- */

struct Hdf5State {
  std::string out_path;
  bool out_disabled;
  int stem_override; /* -1 follow host, 0 full, 1 stem */
  uint32_t max_depth;
  uint32_t max_objs;
  uint32_t max_attrs;
  bool collect_attrs;
  bool dry_run;
  bool soft;

  bool pre_add_seen;
  bool is_list_mode;
  uint64_t expected_entries;
  uint64_t seen_entries;
  uint64_t non_h5_skipped;
  uint64_t io_errors;
  uint64_t hdf5_files;
  uint64_t netcdf4_files;
  uint64_t mat73_files;
  uint64_t cdf_files;
  uint64_t total_datasets;
  uint64_t uncompressed_datasets;
  uint64_t compressed_datasets;
  std::map<std::string, uint64_t> filter_counts;
  std::vector<FileRec> files;

  Hdf5State()
      : out_disabled(false), stem_override(-1), max_depth(kDefaultDepth),
        max_objs(kDefaultMaxObjs), max_attrs(kDefaultMaxAttrs),
        collect_attrs(true), dry_run(false), soft(true), pre_add_seen(false),
        is_list_mode(false), expected_entries(0), seen_entries(0),
        non_h5_skipped(0), io_errors(0), hdf5_files(0), netcdf4_files(0),
        mat73_files(0), cdf_files(0), total_datasets(0),
        uncompressed_datasets(0), compressed_datasets(0) {}

  void reset_run() {
    pre_add_seen = false;
    is_list_mode = false;
    expected_entries = 0;
    seen_entries = 0;
    non_h5_skipped = 0;
    io_errors = 0;
    hdf5_files = 0;
    netcdf4_files = 0;
    mat73_files = 0;
    cdf_files = 0;
    total_datasets = 0;
    uncompressed_datasets = 0;
    compressed_datasets = 0;
    filter_counts.clear();
    files.clear();
  }
};

/* Heap-allocated map avoids __cxa_atexit static destructor registration. */
static std::map<void *, Hdf5State> *g_states = NULL;

static std::map<void *, Hdf5State> &states() {
  if (!g_states)
    g_states = new std::map<void *, Hdf5State>();
  return *g_states;
}

static void erase_state(void *inst) {
  if (g_states)
    g_states->erase(inst);
}

static bool parse_u32_range(const char *s, uint32_t lo, uint32_t hi,
                            uint32_t &out) {
  if (!s || !*s)
    return false;
  uint64_t v = 0;
  for (const char *p = s; *p; p++) {
    if (!isdigit((unsigned char)*p))
      return false;
    v = v * 10u + (uint64_t)(*p - '0');
    if (v > hi)
      return false;
  }
  if (v < lo)
    return false;
  out = (uint32_t)v;
  return true;
}

static bool parse_bool01(const char *s, bool &out) {
  if (!s)
    return false;
  if (strcmp(s, "1") == 0 || strcmp(s, "true") == 0 || strcmp(s, "on") == 0) {
    out = true;
    return true;
  }
  if (strcmp(s, "0") == 0 || strcmp(s, "false") == 0 || strcmp(s, "off") == 0) {
    out = false;
    return true;
  }
  return false;
}

static bool parse_params(const char *raw, Hdf5State &st) {
  if (!raw || !*raw)
    return true;
  const char *p = raw;
  while (*p) {
    while (*p == ',' || *p == ';' || *p == ' ' || *p == '\t')
      p++;
    if (!*p)
      break;
    const char *start = p;
    while (*p && *p != ',' && *p != ';')
      p++;
    std::string tok(start, (size_t)(p - start));
    while (!tok.empty() && (tok[tok.size() - 1] == ' ' ||
                            tok[tok.size() - 1] == '\t'))
      tok.erase(tok.size() - 1);
    size_t eq = tok.find('=');
    if (eq == std::string::npos || eq == 0)
      return false;
    std::string k = tok.substr(0, eq);
    std::string v = tok.substr(eq + 1);
    if (k == "out") {
      if (v == "none" || v == "-") {
        st.out_disabled = true;
        st.out_path.clear();
      } else {
        st.out_disabled = false;
        st.out_path = v;
      }
    } else if (k == "stem") {
      bool b = false;
      if (!parse_bool01(v.c_str(), b))
        return false;
      st.stem_override = b ? 1 : 0;
    } else if (k == "depth") {
      if (!parse_u32_range(v.c_str(), 1u, 64u, st.max_depth))
        return false;
    } else if (k == "attrs") {
      if (!parse_bool01(v.c_str(), st.collect_attrs))
        return false;
    } else if (k == "max_objs") {
      if (!parse_u32_range(v.c_str(), 1u, 65536u, st.max_objs))
        return false;
    } else if (k == "max_attrs") {
      if (!parse_u32_range(v.c_str(), 0u, 256u, st.max_attrs))
        return false;
    } else if (k == "dry_run") {
      if (!parse_bool01(v.c_str(), st.dry_run))
        return false;
    } else if (k == "soft") {
      if (!parse_bool01(v.c_str(), st.soft))
        return false;
    } else {
      return false;
    }
  }
  return true;
}

static std::string strip_arc_ext(const std::string &p) {
  size_t sl = p.find_last_of("/\\");
  size_t dot = p.rfind('.');
  if (dot != std::string::npos && (sl == std::string::npos || dot > sl)) {
    std::string ext = p.substr(dot + 1);
    for (size_t i = 0; i < ext.size(); i++)
      ext[i] = (char)tolower((unsigned char)ext[i]);
    if (ext == "arc" || ext == "bin" || ext == "sfx" || ext == "exe")
      return p.substr(0, dot);
  }
  return p;
}

static std::string resolve_out_path(const Hdf5State &st,
                                    FPM_CALLBACK callback, void *instance) {
  if (st.out_disabled)
    return "";
  if (!st.out_path.empty())
    return st.out_path;
  if (st.stem_override < 0) {
    char buf[4096];
    strcpy(buf, ".h5cat.jsonl");
    if (callback(instance, FPM_CB_GET_SIDECAR_PATH, buf, (int64_t)sizeof(buf)) >
        0)
      return std::string(buf);
  }
  char abuf[4096];
  abuf[0] = '\0';
  if (callback(instance, FPM_CB_GET_ARCHIVE_PATH, abuf,
               (int64_t)sizeof(abuf)) <= 0 ||
      abuf[0] == '\0')
    return "";
  std::string base = (st.stem_override == 1) ? strip_arc_ext(abuf) : std::string(abuf);
  return base + ".h5cat.jsonl";
}

static void write_attrs_json(FILE *fp, const std::vector<AttrVal> &attrs) {
  fputc('{', fp);
  for (size_t i = 0; i < attrs.size(); i++) {
    if (i > 0)
      fputc(',', fp);
    json_str(fp, attrs[i].name);
    fputc(':', fp);
    fputs(attrs[i].json_raw.c_str(), fp);
  }
  fputc('}', fp);
}

static int emit_report(const Hdf5State &st, FPM_CALLBACK callback,
                       void *instance) {
  std::string path = resolve_out_path(st, callback, instance);
  if (path.empty())
    return FPM_OK;
  std::string tmp_path = path + ".tmp";
  FILE *fp = fopen_utf8(tmp_path.c_str(), "wb");
  if (!fp) {
    callback(instance, FPM_CB_LOG,
             (void *)"failed to open .h5cat.jsonl output file", FPM_LOG_ERROR);
    return st.soft ? FPM_OK : FPM_ERROR_IO;
  }

  for (size_t i = 0; i < st.files.size(); i++) {
    const FileRec &fr = st.files[i];
    fputs("{\"record\":\"file\",\"path\":", fp);
    json_str(fp, fr.path);
    fprintf(fp, ",\"size\":%llu,\"format\":", (unsigned long long)fr.size);
    json_str(fp, fr.format);
    if (fr.superblock_ver >= 0)
      fprintf(fp, ",\"superblock_ver\":%d", fr.superblock_ver);
    else
      fputs(",\"superblock_ver\":null", fp);
    if (fr.userblock_bytes > 0)
      fprintf(fp, ",\"userblock_bytes\":%llu",
              (unsigned long long)fr.userblock_bytes);
    if (fr.has_numrecs)
      fprintf(fp, ",\"numrecs\":%llu", (unsigned long long)fr.numrecs);
    if (fr.offset_size > 0)
      fprintf(fp, ",\"offset_size\":%u,\"length_size\":%u",
              (unsigned)fr.offset_size, (unsigned)fr.length_size);
    fprintf(fp,
            ",\"datasets\":%llu,\"uncompressed_datasets\":%llu,"
            "\"compressed_datasets\":%llu,\"status\":",
            (unsigned long long)fr.total_datasets,
            (unsigned long long)fr.uncompressed_datasets,
            (unsigned long long)fr.compressed_datasets);
    json_str(fp, fr.status);
    if (!fr.warning.empty()) {
      fputs(",\"warning\":", fp);
      json_str(fp, fr.warning);
    }
    if (!fr.global_attrs.empty()) {
      fputs(",\"attrs\":", fp);
      write_attrs_json(fp, fr.global_attrs);
    }
    fputs("}\n", fp);

    for (size_t j = 0; j < fr.objects.size(); j++) {
      const ObjRec &o = fr.objects[j];
      fputs("{\"record\":\"object\",\"path\":", fp);
      json_str(fp, fr.path);
      fputs(",\"object\":", fp);
      json_str(fp, o.object_path);
      fputs(",\"kind\":", fp);
      json_str(fp, o.kind);
      if (!o.link_target.empty()) {
        fputs(",\"target\":", fp);
        json_str(fp, o.link_target);
      }
      if (o.kind == "dataset" || o.kind == "datatype") {
        if (o.has_shape) {
          fputs(",\"shape\":", fp);
          if (o.null_space)
            fputs("null", fp);
          else {
            fputc('[', fp);
            for (size_t k = 0; k < o.shape.size(); k++) {
              if (k > 0)
                fputc(',', fp);
              fprintf(fp, "%llu", (unsigned long long)o.shape[k]);
            }
            fputc(']', fp);
          }
          bool any_u = false;
          for (size_t k = 0; k < o.unlimited.size(); k++)
            if (o.unlimited[k])
              any_u = true;
          if (any_u) {
            fputs(",\"unlimited\":[", fp);
            for (size_t k = 0; k < o.unlimited.size(); k++) {
              if (k > 0)
                fputc(',', fp);
              fputs(o.unlimited[k] ? "true" : "false", fp);
            }
            fputc(']', fp);
          }
        }
        if (!o.dtype.empty()) {
          fputs(",\"dtype\":", fp);
          json_str(fp, o.dtype);
        }
        if (!o.layout.empty()) {
          fputs(",\"layout\":", fp);
          json_str(fp, o.layout);
        }
        if (!o.chunk_index.empty()) {
          fputs(",\"chunk_index\":", fp);
          json_str(fp, o.chunk_index);
        }
        if (!o.chunks.empty()) {
          fputs(",\"chunks\":[", fp);
          for (size_t k = 0; k < o.chunks.size(); k++) {
            if (k > 0)
              fputc(',', fp);
            fprintf(fp, "%llu", (unsigned long long)o.chunks[k]);
          }
          fputc(']', fp);
        }
        if (o.has_uncomp_bytes)
          fprintf(fp, ",\"uncompressed_bytes\":%llu",
                  (unsigned long long)o.uncompressed_bytes);
        fputs(",\"filters\":[", fp);
        for (size_t k = 0; k < o.filters.size(); k++) {
          if (k > 0)
            fputc(',', fp);
          fputs("{\"id\":", fp);
          fprintf(fp, "%u,\"name\":", (unsigned)o.filters[k].id);
          json_str(fp, o.filters[k].name);
          if (!o.filters[k].cd_values.empty()) {
            fputs(",\"cd_values\":[", fp);
            for (size_t m = 0; m < o.filters[k].cd_values.size(); m++) {
              if (m > 0)
                fputc(',', fp);
              fprintf(fp, "%u", (unsigned)o.filters[k].cd_values[m]);
            }
            fputc(']', fp);
          }
          fputc('}', fp);
        }
        fputc(']', fp);
      }
      if (!o.attrs.empty()) {
        fputs(",\"attrs\":", fp);
        write_attrs_json(fp, o.attrs);
      }
      fputs("}\n", fp);
    }
  }

  fprintf(fp,
          "{\"record\":\"summary\",\"files\":%llu,\"hdf5_files\":%llu,"
          "\"netcdf4_files\":%llu,\"mat73_files\":%llu,\"cdf_files\":%llu,"
          "\"datasets\":%llu,\"uncompressed_datasets\":%llu,"
          "\"compressed_datasets\":%llu,\"non_h5_skipped\":%llu,"
          "\"io_errors\":%llu,\"list_mode\":%s,\"filters\":{",
          (unsigned long long)st.files.size(),
          (unsigned long long)st.hdf5_files,
          (unsigned long long)st.netcdf4_files,
          (unsigned long long)st.mat73_files,
          (unsigned long long)st.cdf_files,
          (unsigned long long)st.total_datasets,
          (unsigned long long)st.uncompressed_datasets,
          (unsigned long long)st.compressed_datasets,
          (unsigned long long)st.non_h5_skipped,
          (unsigned long long)st.io_errors,
          st.is_list_mode ? "true" : "false");
  size_t fi = 0;
  for (std::map<std::string, uint64_t>::const_iterator it =
           st.filter_counts.begin();
       it != st.filter_counts.end(); ++it) {
    if (fi++ > 0)
      fputc(',', fp);
    json_str(fp, it->first);
    fprintf(fp, ":%llu", (unsigned long long)it->second);
  }
  fputs("}}\n", fp);

  bool write_ok = (ferror(fp) == 0);
  if (fclose(fp) != 0)
    write_ok = false;
  if (!write_ok || !rename_utf8(tmp_path.c_str(), path.c_str())) {
    unlink_utf8(tmp_path.c_str());
    callback(instance, FPM_CB_LOG,
             (void *)"failed to finalize .h5cat.jsonl output file",
             FPM_LOG_ERROR);
    return st.soft ? FPM_OK : FPM_ERROR_IO;
  }
  return FPM_OK;
}

static bool inspect_file(Hdf5State &st, const char *disk_path,
                         const char *rel_path, uint64_t size,
                         FPM_CALLBACK callback, void *instance) {
  if (!is_candidate_ext(rel_path)) {
    st.non_h5_skipped++;
    return true;
  }
  FILE *fp = fopen_utf8(disk_path, "rb");
  if (!fp) {
    st.io_errors++;
    std::string msg = std::string("cannot open ") + (rel_path ? rel_path : "");
    callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_WARN);
    return st.soft;
  }
  uint64_t fsz = file_len64(fp);
  if (fsz < 8) {
    fclose(fp);
    st.non_h5_skipped++;
    return true;
  }
  uint8_t mag[8];
  if (seek64(fp, 0) != 0 || fread(mag, 1, 8, fp) != 8) {
    fclose(fp);
    st.io_errors++;
    return st.soft;
  }

  FileRec rec;
  rec.path = rel_path ? rel_path : "";
  rec.size = fsz ? fsz : size;

  if (mag[0] == 'C' && mag[1] == 'D' && mag[2] == 'F' &&
      (mag[3] == 1 || mag[3] == 2 || mag[3] == 5)) {
    inspect_netcdf_classic(fp, fsz, (int)mag[3], st.max_objs, st.max_attrs,
                           st.collect_attrs, rec);
    fclose(fp);
    st.cdf_files++;
  } else {
    H5Ctx probe;
    probe.fp = fp;
    probe.file_size = fsz;
    uint64_t sb_off = 0;
    bool is_mat73 = false;
    if (!find_h5_superblock(probe, sb_off, is_mat73)) {
      fclose(fp);
      st.non_h5_skipped++;
      return true;
    }
    inspect_hdf5(fp, fsz, sb_off, is_mat73, st.max_depth, st.max_objs,
                 st.max_attrs, st.collect_attrs, rec);
    fclose(fp);
    if (rec.format == "netcdf4")
      st.netcdf4_files++;
    else if (rec.format == "mat73")
      st.mat73_files++;
    else
      st.hdf5_files++;
  }

  st.total_datasets += rec.total_datasets;
  st.uncompressed_datasets += rec.uncompressed_datasets;
  st.compressed_datasets += rec.compressed_datasets;
  for (size_t i = 0; i < rec.objects.size(); i++) {
    for (size_t k = 0; k < rec.objects[i].filters.size(); k++)
      st.filter_counts[rec.objects[i].filters[k].name]++;
  }
  st.files.push_back(rec);
  return true;
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    Hdf5State &st = states()[instance];
    st = Hdf5State();
    callback(instance, FPM_CB_SET_ID, (void *)"hdf5", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Zero-dependency HDF5/NetCDF-4/MAT v7.3/NetCDF Classic "
                     "metadata cataloger",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=hdf5[:opt1,opt2,...]\n  out=<path>          JSONL catalog path (default: <archive>.h5cat.jsonl)\n  depth=<n>           Max group traversal depth (default: 8)\n  attrs=0|1           Emit short scalar/vlen attributes\n  max_objs=<n>        Max objects visited per file\n  max_attrs=<n>       Max attributes per object\n  dry_run=0|1, stem=0|1, soft=0|1", 0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK | FPM_CAP_PRE_ADD);
    char params[1024];
    params[0] = '\0';
    int n = callback(instance, FPM_CB_GET_PARAMSTR, params,
                     (int64_t)sizeof(params));
    if (n > 0 && !parse_params(params, st)) {
      callback(instance, FPM_CB_LOG,
               (void *)"invalid option (expected out=, stem=0|1, depth=1..64, "
                       "attrs=0|1, max_objs=1..65536, max_attrs=0..256, "
                       "dry_run=0|1, soft=0|1)",
               FPM_LOG_ERROR);
      erase_state(instance);
      return FPM_ERROR_INVALID_PARAM;
    }
    if (st.soft)
      callback(instance, FPM_CB_SET_SOFT_FAIL, NULL, 1);
    return FPM_OK;
  }

  case FPM_DONE:
    erase_state(instance);
    return FPM_OK;

  case FPM_ARCHIVE_BEGIN: {
    Hdf5State &st = states()[instance];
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
    Hdf5State &st = states()[instance];
    const FpmEntryInfo *e = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz < (int)sizeof(FpmEntryInfo) || !e)
      return FPM_ERROR_INVALID_PARAM;

    bool is_list = (e->stage == FPM_STAGE_LIST);
    if (e->stage == FPM_STAGE_PRE_ADD) {
      st.pre_add_seen = true;
      st.seen_entries++;
    } else if (e->stage == FPM_STAGE_ADD) {
      if (st.pre_add_seen)
        return FPM_ACTION_ALLOW;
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
        std::string ext = lowercase_ext(e->rel_path);
        if (!ext.empty() && is_candidate_ext(e->rel_path)) {
          FileRec rec;
          rec.path = e->rel_path ? e->rel_path : "";
          rec.size = e->size;
          rec.format = (ext == "nc") ? "netcdf-or-nc4"
                       : (ext == "cdf") ? "netcdf-classic"
                       : (ext == "mat") ? "mat-or-hdf5"
                                        : "hdf5";
          rec.status = "no_source";
          st.files.push_back(rec);
        } else {
          st.non_h5_skipped++;
        }
      } else if (e->disk_path && e->disk_path[0] != '\0') {
        if (!inspect_file(st, e->disk_path, e->rel_path, e->size, callback,
                          instance)) {
          return FPM_ACTION_ABORT;
        }
      } else {
        st.non_h5_skipped++;
      }
    }

    if (e->stage == FPM_STAGE_PRE_ADD && st.dry_run &&
        st.expected_entries > 0 && st.seen_entries >= st.expected_entries) {
      return FPM_ACTION_STOP;
    }
    return FPM_ACTION_ALLOW;
  }

  case FPM_ARCHIVE_END: {
    Hdf5State &st = states()[instance];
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
