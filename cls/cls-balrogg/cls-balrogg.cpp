/*
 * cls-balrogg.cpp - Native 64-bit CLS v0.10 audio recompressor plugin based on
 * Kamila Szewczyk's iczelia/balrogg (GPL-3.0).
 *
 * Losslessly recompacts Ogg Vorbis, Ogg Opus, MP3, MOD, IT, S3M, and XM audio
 * streams in-process using balrogg's tracked heap + memory VFS (no temp files).
 *
 * Stream container (BLG1):
 *   Stream Header (12 bytes):
 *     "BLG1" (4) | version=1 (1) | flags=0 (1) | reserved=0 (2) | hdr_crc32 (4 LE)
 *   Sequence of 16-byte-headed records until kRecEnd:
 *     kind (1): 0x00 = RAW literal, 0x01 = balrogg archive, 0xFF = END
 *     flags (1): 0
 *     reserved (2): 0
 *     raw_len (4 LE): restored byte size (END: low32 of total_raw)
 *     payload_len (4 LE): stored payload byte size (END: high32 of total_raw)
 *     crc32 (4 LE): IEEE CRC-32 of raw bytes (END: full-stream raw CRC-32)
 *     payload[payload_len] (none for END)
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <new>
#include <string>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <pthread.h>
#endif

#include "cls.h"
#include "../cls_crc32.h"
#include "blr_inproc.h"

#ifdef _WIN32
#  define CLS_EXPORT extern "C" __declspec(dllexport)
#else
#  define CLS_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

constexpr uint8_t kMagic[4] = {'B', 'L', 'G', '1'};
constexpr uint8_t kFormatVersion = 1u;
constexpr size_t kStreamHdrSize = 12u;
constexpr size_t kRecHdrSize = 16u;

constexpr uint8_t kRecRaw = 0x00u;
constexpr uint8_t kRecBalrogg = 0x01u;
constexpr uint8_t kRecEnd = 0xFFu;

constexpr int kMinLevel = 1;
constexpr int kDefaultLevel = 8;
constexpr int kMaxLevel = 20;

constexpr uint32_t kMinChunkSize = 1u * 1024u * 1024u;
constexpr uint32_t kDefaultChunkSize = 32u * 1024u * 1024u;
constexpr uint32_t kMaxChunkSize = 256u * 1024u * 1024u;
constexpr size_t kIoReadQuantum = 256u * 1024u;
constexpr size_t kMaxSingleAudio = 256u * 1024u * 1024u;

#if defined(_WIN32)
CRITICAL_SECTION g_mutex;
volatile LONG g_mutex_state = 0;

void lock_global() {
  if (InterlockedCompareExchange(&g_mutex_state, 1, 0) == 0) {
    InitializeCriticalSection(&g_mutex);
    InterlockedExchange(&g_mutex_state, 2);
  } else {
    while (InterlockedCompareExchange(&g_mutex_state, 0, 0) != 2) {
      SwitchToThread();
    }
  }
  EnterCriticalSection(&g_mutex);
}
void unlock_global() { LeaveCriticalSection(&g_mutex); }
#else
pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
void lock_global() { pthread_mutex_lock(&g_mutex); }
void unlock_global() { pthread_mutex_unlock(&g_mutex); }
#endif

struct MutexGuard {
  MutexGuard() { lock_global(); }
  ~MutexGuard() { unlock_global(); }
};

inline void st32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

inline uint32_t ld32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

uint32_t crc32_ieee_update(uint32_t crc, const uint8_t* data, size_t len) {
  return cls_crc32_ieee(crc, data, len);
}

bool ascii_ieq(const char* a, const char* b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

bool parse_int_strict(const char* s, int* out) {
  if (!s || !isdigit((unsigned char)*s)) return false;
  uint64_t val = 0;
  while (*s) {
    if (!isdigit((unsigned char)*s)) return false;
    val = val * 10ULL + (uint64_t)(*s - '0');
    if (val > (uint64_t)INT_MAX) return false;
    s++;
  }
  *out = (int)val;
  return true;
}

bool parse_u64_size(const char* raw, uint64_t* out) {
  if (!raw || !isdigit((unsigned char)*raw)) return false;
  uint64_t val = 0;
  const char* p = raw;
  while (isdigit((unsigned char)*p)) {
    uint64_t d = (uint64_t)(*p - '0');
    if (val > (UINT64_MAX - d) / 10ULL) return false;
    val = val * 10ULL + d;
    p++;
  }
  uint64_t mult = 1ULL;
  if (*p != '\0') {
    char c = (char)tolower((unsigned char)*p);
    if (c == 'k') mult = 1024ULL;
    else if (c == 'm') mult = 1024ULL * 1024ULL;
    else if (c == 'g') mult = 1024ULL * 1024ULL * 1024ULL;
    else return false;
    p++;
    if (*p != '\0' && tolower((unsigned char)*p) == 'b') p++;
    if (*p != '\0') return false;
  }
  if (val > UINT64_MAX / mult) return false;
  *out = val * mult;
  return true;
}

bool parse_bool01(const char* val, bool* out) {
  if (strcmp(val, "0") == 0 || ascii_ieq(val, "off") ||
      ascii_ieq(val, "false") || ascii_ieq(val, "no")) {
    *out = false;
    return true;
  }
  if (strcmp(val, "1") == 0 || ascii_ieq(val, "on") ||
      ascii_ieq(val, "true") || ascii_ieq(val, "yes")) {
    *out = true;
    return true;
  }
  return false;
}

struct BalroggOpts {
  int level;
  uint32_t chunk_size;
  unsigned fmt_mask;
  bool fmt_explicit;
};

void init_default_opts(BalroggOpts* opt) {
  opt->level = kDefaultLevel;
  opt->chunk_size = kDefaultChunkSize;
  opt->fmt_mask = BLR_FMT_ALL;
  opt->fmt_explicit = false;
}

bool parse_params(const char* param_str, BalroggOpts* opt) {
  init_default_opts(opt);
  if (!param_str || param_str[0] == '\0') return true;

  std::string s(param_str);
  size_t pos = 0;
  while (pos <= s.size()) {
    size_t sep = s.find(':', pos);
    if (sep == std::string::npos) sep = s.size();
    std::string tok = s.substr(pos, sep - pos);
    pos = sep + 1;
    if (tok.empty()) continue;

    size_t eq = tok.find('=');
    if (eq == std::string::npos) {
      int lv = 0;
      if (parse_int_strict(tok.c_str(), &lv) && lv >= kMinLevel &&
          lv <= kMaxLevel) {
        opt->level = lv;
        continue;
      }
      if (ascii_ieq(tok.c_str(), "vorbis")) {
        if (!opt->fmt_explicit) opt->fmt_mask = 0;
        opt->fmt_explicit = true;
        opt->fmt_mask |= BLR_FMT_VORBIS;
      } else if (ascii_ieq(tok.c_str(), "opus")) {
        if (!opt->fmt_explicit) opt->fmt_mask = 0;
        opt->fmt_explicit = true;
        opt->fmt_mask |= BLR_FMT_OPUS;
      } else if (ascii_ieq(tok.c_str(), "ogg")) {
        if (!opt->fmt_explicit) opt->fmt_mask = 0;
        opt->fmt_explicit = true;
        opt->fmt_mask |= (BLR_FMT_VORBIS | BLR_FMT_OPUS);
      } else if (ascii_ieq(tok.c_str(), "mp3")) {
        if (!opt->fmt_explicit) opt->fmt_mask = 0;
        opt->fmt_explicit = true;
        opt->fmt_mask |= BLR_FMT_MP3;
      } else if (ascii_ieq(tok.c_str(), "mod")) {
        if (!opt->fmt_explicit) opt->fmt_mask = 0;
        opt->fmt_explicit = true;
        opt->fmt_mask |= BLR_FMT_MOD;
      } else if (ascii_ieq(tok.c_str(), "it") || ascii_ieq(tok.c_str(), "tracker")) {
        if (!opt->fmt_explicit) opt->fmt_mask = 0;
        opt->fmt_explicit = true;
        opt->fmt_mask |= (BLR_FMT_IT | BLR_FMT_MOD);
      } else if (ascii_ieq(tok.c_str(), "all")) {
        opt->fmt_explicit = true;
        opt->fmt_mask = BLR_FMT_ALL;
      } else {
        return false;
      }
      continue;
    }

    std::string key = tok.substr(0, eq);
    std::string val = tok.substr(eq + 1);
    if (val.empty()) return false;

    if (ascii_ieq(key.c_str(), "l") || ascii_ieq(key.c_str(), "level")) {
      int lv = 0;
      if (!parse_int_strict(val.c_str(), &lv) || lv < kMinLevel ||
          lv > kMaxLevel) {
        return false;
      }
      opt->level = lv;
    } else if (ascii_ieq(key.c_str(), "b") || ascii_ieq(key.c_str(), "block")) {
      uint64_t sz = 0;
      if (!parse_u64_size(val.c_str(), &sz) || sz < kMinChunkSize ||
          sz > kMaxChunkSize) {
        return false;
      }
      opt->chunk_size = (uint32_t)sz;
    } else if (ascii_ieq(key.c_str(), "vorbis")) {
      bool on = false;
      if (!parse_bool01(val.c_str(), &on)) return false;
      if (on) opt->fmt_mask |= BLR_FMT_VORBIS;
      else opt->fmt_mask &= ~BLR_FMT_VORBIS;
    } else if (ascii_ieq(key.c_str(), "opus")) {
      bool on = false;
      if (!parse_bool01(val.c_str(), &on)) return false;
      if (on) opt->fmt_mask |= BLR_FMT_OPUS;
      else opt->fmt_mask &= ~BLR_FMT_OPUS;
    } else if (ascii_ieq(key.c_str(), "mp3")) {
      bool on = false;
      if (!parse_bool01(val.c_str(), &on)) return false;
      if (on) opt->fmt_mask |= BLR_FMT_MP3;
      else opt->fmt_mask &= ~BLR_FMT_MP3;
    } else if (ascii_ieq(key.c_str(), "mod")) {
      bool on = false;
      if (!parse_bool01(val.c_str(), &on)) return false;
      if (on) opt->fmt_mask |= BLR_FMT_MOD;
      else opt->fmt_mask &= ~BLR_FMT_MOD;
    } else if (ascii_ieq(key.c_str(), "it")) {
      bool on = false;
      if (!parse_bool01(val.c_str(), &on)) return false;
      if (on) opt->fmt_mask |= BLR_FMT_IT;
      else opt->fmt_mask &= ~BLR_FMT_IT;
    } else if (ascii_ieq(key.c_str(), "only")) {
      if (ascii_ieq(val.c_str(), "vorbis")) opt->fmt_mask = BLR_FMT_VORBIS;
      else if (ascii_ieq(val.c_str(), "opus")) opt->fmt_mask = BLR_FMT_OPUS;
      else if (ascii_ieq(val.c_str(), "ogg")) opt->fmt_mask = BLR_FMT_VORBIS | BLR_FMT_OPUS;
      else if (ascii_ieq(val.c_str(), "mp3")) opt->fmt_mask = BLR_FMT_MP3;
      else if (ascii_ieq(val.c_str(), "mod")) opt->fmt_mask = BLR_FMT_MOD;
      else if (ascii_ieq(val.c_str(), "it")) opt->fmt_mask = BLR_FMT_IT;
      else if (ascii_ieq(val.c_str(), "all")) opt->fmt_mask = BLR_FMT_ALL;
      else return false;
      opt->fmt_explicit = true;
    } else {
      return false;
    }
  }
  return true;
}

int cls_write_all(CLS_CALLBACK* cb, void* inst, const uint8_t* buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    int chunk = (len - off > (size_t)INT_MAX) ? INT_MAX : (int)(len - off);
    int w = cb(inst, CLS_FULL_WRITE, (void*)(buf + off), chunk);
    if (w < 0) return w;
    if (w == 0) return CLS_ERROR_WRITE;
    off += (size_t)w;
  }
  return CLS_OK;
}

int cls_read_exact_incremental(CLS_CALLBACK* cb, void* inst,
                               std::vector<uint8_t>& buf, size_t need) {
  buf.clear();
  if (need == 0) return CLS_OK;
  size_t cap = (need < 65536u) ? need : 65536u;
  if (buf.capacity() < cap) buf.reserve(cap);
  size_t got = 0;
  while (got < need) {
    if (got == buf.capacity()) {
      size_t ncap = (buf.capacity() > need / 2u) ? need : buf.capacity() * 2u;
      buf.reserve(ncap);
    }
    size_t want = need - got;
    size_t space = buf.capacity() - got;
    if (want > space) want = space;
    if (want > 65536u) want = 65536u;
    buf.resize(got + want);
    int r = cb(inst, CLS_PARTIAL_READ, buf.data() + got, (int)want);
    if (r < 0) {
      buf.resize(got);
      return r;
    }
    if (r == 0) {
      buf.resize(got);
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    got += (size_t)r;
    buf.resize(got);
  }
  return CLS_OK;
}

int cls_read_exact(CLS_CALLBACK* cb, void* inst, uint8_t* buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    int chunk = (len - off > (size_t)INT_MAX) ? INT_MAX : (int)(len - off);
    int r = cb(inst, CLS_FULL_READ, buf + off, chunk);
    if (r < 0) return r;
    if (r == 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
    off += (size_t)r;
  }
  return CLS_OK;
}

int write_record(CLS_CALLBACK* cb, void* inst, uint8_t kind, uint8_t flags,
                 uint32_t raw_len, uint32_t payload_len, uint32_t crc32_val,
                 const uint8_t* payload) {
  uint8_t hdr[kRecHdrSize];
  hdr[0] = kind;
  hdr[1] = flags;
  hdr[2] = 0;
  hdr[3] = 0;
  st32(hdr + 4, raw_len);
  st32(hdr + 8, payload_len);
  st32(hdr + 12, crc32_val);
  int rc = cls_write_all(cb, inst, hdr, sizeof(hdr));
  if (rc < 0) return rc;
  if (payload && payload_len > 0) {
    rc = cls_write_all(cb, inst, payload, payload_len);
    if (rc < 0) return rc;
  }
  return CLS_OK;
}

int emit_raw_span(CLS_CALLBACK* cb, void* inst, const uint8_t* p, size_t len,
                  uint64_t* total_raw, uint32_t* stream_crc) {
  if (len == 0) return CLS_OK;
  uint32_t rcrc = crc32_ieee_update(0u, p, len);
  *stream_crc = crc32_ieee_update(*stream_crc, p, len);
  *total_raw += (uint64_t)len;
  return write_record(cb, inst, kRecRaw, 0u, (uint32_t)len, (uint32_t)len, rcrc,
                      p);
}

enum OggScanStatus {
  OGG_SCAN_FOUND = 0,
  OGG_SCAN_INVALID = 1,
  OGG_SCAN_INCOMPLETE = 2,
};

bool is_supported_ogg_bos(const uint8_t* p, size_t avail, unsigned fmt_mask) {
  if (avail < 28u || memcmp(p, "OggS", 4) != 0 || p[4] != 0u) return false;
  if ((p[5] & 0x02u) == 0u) return false; /* Require BOS flag */
  uint8_t nseg = p[26];
  size_t hdr_len = 27u + (size_t)nseg;
  if (avail < hdr_len + 8u) return false;
  if (memcmp(p + hdr_len, "\001vorbis", 7) == 0) {
    return (fmt_mask & BLR_FMT_VORBIS) != 0u;
  }
  if (memcmp(p + hdr_len, "OpusHead", 8) == 0) {
    return (fmt_mask & BLR_FMT_OPUS) != 0u;
  }
  return false;
}

/**
 * Scan one complete logical Ogg group starting at a Vorbis/Opus BOS page
 * through matching EOS pages, cleanly supporting solid concatenated .ogg files.
 */
OggScanStatus scan_ogg_bounds(const uint8_t* p, size_t avail, unsigned fmt_mask,
                              bool at_eof, size_t* out_len) {
  if (avail < 28u || memcmp(p, "OggS", 4) != 0 || p[4] != 0u ||
      (p[5] & 0x02u) == 0u) {
    return OGG_SCAN_INVALID;
  }
  uint8_t first_nseg = p[26];
  if (avail < 27u + (size_t)first_nseg + 8u) {
    return at_eof ? OGG_SCAN_INVALID : OGG_SCAN_INCOMPLETE;
  }
  if (!is_supported_ogg_bos(p, avail, fmt_mask)) {
    return OGG_SCAN_INVALID;
  }

  std::vector<uint32_t> open_serials;
  size_t off = 0;
  size_t pages = 0;

  while (off < avail) {
    if (avail - off < 27u) {
      if (pages > 0 && open_serials.empty()) {
        *out_len = off;
        return OGG_SCAN_FOUND;
      }
      return at_eof ? (pages > 0 ? (*out_len = off, OGG_SCAN_FOUND)
                                 : OGG_SCAN_INVALID)
                    : OGG_SCAN_INCOMPLETE;
    }
    const uint8_t* pg = p + off;
    if (memcmp(pg, "OggS", 4) != 0 || pg[4] != 0u) {
      if (pages > 0 && (open_serials.empty() || pages >= 2)) {
        *out_len = off;
        return OGG_SCAN_FOUND;
      }
      return OGG_SCAN_INVALID;
    }

    uint8_t ptype = pg[5];
    if (pages > 0 && (ptype & 0x02u) != 0u && open_serials.empty()) {
      /* Next logical stream BOS begins immediately after completed EOS. */
      *out_len = off;
      return OGG_SCAN_FOUND;
    }

    uint8_t nseg = pg[26];
    size_t hdr_len = 27u + (size_t)nseg;
    if (avail - off < hdr_len) {
      if (pages > 0 && open_serials.empty()) {
        *out_len = off;
        return OGG_SCAN_FOUND;
      }
      return at_eof ? OGG_SCAN_INVALID : OGG_SCAN_INCOMPLETE;
    }

    size_t body_len = 0;
    for (size_t i = 0; i < (size_t)nseg; i++) body_len += pg[27u + i];
    size_t page_len = hdr_len + body_len;
    if (avail - off < page_len) {
      return at_eof ? (pages > 0 && open_serials.empty()
                           ? (*out_len = off, OGG_SCAN_FOUND)
                           : OGG_SCAN_INVALID)
                    : OGG_SCAN_INCOMPLETE;
    }

    uint32_t serial = ld32(pg + 14);
    if (ptype & 0x02u) {
      if (std::find(open_serials.begin(), open_serials.end(), serial) ==
          open_serials.end()) {
        open_serials.push_back(serial);
      }
    }
    if (ptype & 0x04u) {
      open_serials.erase(
          std::remove(open_serials.begin(), open_serials.end(), serial),
          open_serials.end());
    }

    off += page_len;
    pages++;

    if (open_serials.empty()) {
      /* Wait until another page or EOF? Peek if non-OggS or BOS follows. */
      if (off == avail) {
        if (at_eof) {
          *out_len = off;
          return OGG_SCAN_FOUND;
        }
        return OGG_SCAN_INCOMPLETE;
      }
      *out_len = off;
      return OGG_SCAN_FOUND;
    }
  }

  return at_eof ? (pages > 0 ? (*out_len = off, OGG_SCAN_FOUND)
                             : OGG_SCAN_INVALID)
                : OGG_SCAN_INCOMPLETE;
}

int handle_compress(CLS_CALLBACK* cb, void* inst) {
  char param_str[CLS_MAX_PARAMSTR_SIZE] = "";
  int rc = cb(inst, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
  if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
  param_str[CLS_MAX_PARAMSTR_SIZE - 1] = '\0';

  BalroggOpts opt;
  if (!parse_params(param_str, &opt)) return CLS_ERROR_INVALID_COMPRESSOR;

  uint8_t shdr[kStreamHdrSize];
  memcpy(shdr, kMagic, 4);
  shdr[4] = kFormatVersion;
  shdr[5] = 0;
  shdr[6] = 0;
  shdr[7] = 0;
  st32(shdr + 8, crc32_ieee_update(0u, shdr, 8));
  rc = cls_write_all(cb, inst, shdr, sizeof(shdr));
  if (rc < 0) return rc;

  std::vector<uint8_t> win;
  win.reserve(std::min<size_t>(opt.chunk_size, 1024u * 1024u));

  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;
  bool eof = false;
  bool any_compressed = false;

  while (!eof || !win.empty()) {
    size_t target = win.empty()
                        ? (size_t)opt.chunk_size
                        : std::min<size_t>(
                              std::max<size_t>(win.size() + kIoReadQuantum,
                                               opt.chunk_size),
                              kMaxSingleAudio);
    while (!eof && win.size() < target) {
      size_t want = std::min<size_t>(target - win.size(), kIoReadQuantum);
      size_t prev = win.size();
      win.resize(prev + want);
      int r = cb(inst, CLS_FULL_READ, win.data() + prev, (int)want);
      if (r < 0) return r;
      win.resize(prev + (size_t)r);
      if (r == 0) {
        eof = true;
        break;
      }
    }
    if (win.empty()) break;

    size_t pos = 0;
    size_t lit_start = 0;
    size_t keep_tail = 0;

    if (opt.fmt_mask & (BLR_FMT_VORBIS | BLR_FMT_OPUS)) {
      while (pos < win.size()) {
        size_t avail = win.size() - pos;
        if (avail < 36u) {
          if (!eof) {
            keep_tail = avail;
            break;
          }
          pos = win.size();
          break;
        }
        if (win[pos] != 'O') {
          const void* hit = memchr(win.data() + pos + 1, 'O', avail - 1);
          if (!hit) {
            pos = win.size();
            break;
          }
          pos = (size_t)((const uint8_t*)hit - win.data());
          continue;
        }
        if (memcmp(win.data() + pos, "OggS", 4) != 0 ||
            win[pos + 4] != 0u || (win[pos + 5] & 0x02u) == 0u) {
          pos++;
          continue;
        }

        size_t ogg_len = 0;
        OggScanStatus st =
            scan_ogg_bounds(win.data() + pos, avail, opt.fmt_mask, eof, &ogg_len);
        if (st == OGG_SCAN_INCOMPLETE) {
          if (!eof && (pos > 0 || win.size() < kMaxSingleAudio)) {
            keep_tail = avail;
            break;
          }
          pos += 4;
          continue;
        }
        if (st == OGG_SCAN_INVALID || ogg_len < 36u ||
            ogg_len > kMaxSingleAudio) {
          pos += 4;
          continue;
        }

        uint8_t* enc_ptr = nullptr;
        size_t enc_len = 0;
        int er = BLR_ENC_REFUSED;
        {
          MutexGuard lk;
          er = balrogg_encode_mem(win.data() + pos, ogg_len, opt.level,
                                  opt.fmt_mask & (BLR_FMT_VORBIS | BLR_FMT_OPUS),
                                  &enc_ptr, &enc_len);
        }
        if (er == BLR_ENC_OK && enc_ptr && enc_len < ogg_len) {
          rc = emit_raw_span(cb, inst, win.data() + lit_start, pos - lit_start,
                             &total_raw, &stream_crc);
          if (rc < 0) {
            free(enc_ptr);
            return rc;
          }
          uint32_t acrc = crc32_ieee_update(0u, win.data() + pos, ogg_len);
          stream_crc = crc32_ieee_update(stream_crc, win.data() + pos, ogg_len);
          total_raw += (uint64_t)ogg_len;
          rc = write_record(cb, inst, kRecBalrogg, 0u, (uint32_t)ogg_len,
                            (uint32_t)enc_len, acrc, enc_ptr);
          free(enc_ptr);
          if (rc < 0) return rc;
          any_compressed = true;
          pos += ogg_len;
          lit_start = pos;
        } else {
          free(enc_ptr);
          pos += ogg_len;
        }
      }
    } else {
      pos = win.size();
    }

    /* Whole-window fallback for MP3 / MOD / IT / S3M / XM single files. */
    if (!any_compressed && total_raw == 0 && !eof && lit_start == 0 &&
        keep_tail == 0 && win.size() >= 16u && win.size() < kMaxSingleAudio &&
        (opt.fmt_mask & (BLR_FMT_MP3 | BLR_FMT_MOD | BLR_FMT_IT))) {
      const uint8_t* h = win.data();
      bool maybe_audio = false;
      if ((opt.fmt_mask & BLR_FMT_MP3) &&
          ((h[0] == 'I' && h[1] == 'D' && h[2] == '3') ||
           (h[0] == 0xFFu && (h[1] & 0xE0u) == 0xE0u)))
        maybe_audio = true;
      if ((opt.fmt_mask & BLR_FMT_IT) &&
          ((memcmp(h, "IMPM", 4) == 0) ||
           (win.size() >= 48u && memcmp(h + 44, "SCRM", 4) == 0)))
        maybe_audio = true;
      if ((opt.fmt_mask & BLR_FMT_MOD) &&
          ((win.size() >= 17u && memcmp(h, "Extended Module:", 16) == 0) ||
           (win.size() >= 1084u &&
            (memcmp(h + 1080, "M.K.", 4) == 0 ||
             memcmp(h + 1080, "M!K!", 4) == 0 ||
             memcmp(h + 1080, "FLT4", 4) == 0 ||
             memcmp(h + 1080, "FLT8", 4) == 0 ||
             memcmp(h + 1080, "4CHN", 4) == 0 ||
             memcmp(h + 1080, "6CHN", 4) == 0 ||
             memcmp(h + 1080, "8CHN", 4) == 0))))
        maybe_audio = true;
      if (maybe_audio) {
        keep_tail = win.size();
        continue;
      }
    }
    size_t flush_end = win.size() - keep_tail;
    if (!any_compressed && total_raw == 0 && eof && lit_start == 0 &&
        flush_end >= 28u && flush_end <= kMaxSingleAudio &&
        (opt.fmt_mask & (BLR_FMT_MP3 | BLR_FMT_MOD | BLR_FMT_IT))) {
      uint8_t* enc_ptr = nullptr;
      size_t enc_len = 0;
      int er = BLR_ENC_REFUSED;
      {
        MutexGuard lk;
        er = balrogg_encode_mem(
            win.data(), flush_end, opt.level,
            opt.fmt_mask & (BLR_FMT_MP3 | BLR_FMT_MOD | BLR_FMT_IT),
            &enc_ptr, &enc_len);
      }
      if (er == BLR_ENC_OK && enc_ptr && enc_len < flush_end) {
        uint32_t acrc = crc32_ieee_update(0u, win.data(), flush_end);
        stream_crc = crc32_ieee_update(stream_crc, win.data(), flush_end);
        total_raw += (uint64_t)flush_end;
        rc = write_record(cb, inst, kRecBalrogg, 0u, (uint32_t)flush_end,
                          (uint32_t)enc_len, acrc, enc_ptr);
        free(enc_ptr);
        if (rc < 0) return rc;
        lit_start = flush_end;
      } else {
        free(enc_ptr);
      }
    }

    if (flush_end > lit_start) {
      rc = emit_raw_span(cb, inst, win.data() + lit_start,
                         flush_end - lit_start, &total_raw, &stream_crc);
      if (rc < 0) return rc;
    }

    if (keep_tail > 0) {
      memmove(win.data(), win.data() + flush_end, keep_tail);
      win.resize(keep_tail);
    } else {
      win.clear();
    }
  }

  rc = write_record(cb, inst, kRecEnd, 0u, (uint32_t)total_raw,
                    (uint32_t)(total_raw >> 32), stream_crc, nullptr);
  return (rc < 0) ? rc : CLS_OK;
}

int handle_decompress(CLS_CALLBACK* cb, void* inst) {
  uint8_t shdr[kStreamHdrSize];
  int rc = cls_read_exact(cb, inst, shdr, sizeof(shdr));
  if (rc < 0) return rc;
  if (memcmp(shdr, kMagic, 4) != 0 || shdr[4] != kFormatVersion ||
      shdr[5] != 0 || shdr[6] != 0 || shdr[7] != 0 ||
      ld32(shdr + 8) != crc32_ieee_update(0u, shdr, 8)) {
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }

  std::vector<uint8_t> in_buf;
  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;

  for (;;) {
    uint8_t rhdr[kRecHdrSize];
    rc = cls_read_exact(cb, inst, rhdr, sizeof(rhdr));
    if (rc < 0) return rc;

    uint8_t kind = rhdr[0];
    uint8_t flags = rhdr[1];
    uint16_t res = (uint16_t)((uint16_t)rhdr[2] | ((uint16_t)rhdr[3] << 8));
    uint32_t raw_len = ld32(rhdr + 4);
    uint32_t payload_len = ld32(rhdr + 8);
    uint32_t expected_crc = ld32(rhdr + 12);
    if (flags != 0 || res != 0) return CLS_ERROR_BAD_COMPRESSED_DATA;

    if (kind == kRecEnd) {
      uint64_t expected_total =
          ((uint64_t)payload_len << 32) | (uint64_t)raw_len;
      if (expected_total != total_raw || expected_crc != stream_crc) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      uint8_t extra = 0;
      int er = cb(inst, CLS_FULL_READ, &extra, 1);
      if (er < 0) return er;
      if (er > 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
      return CLS_OK;
    }

    if (kind == kRecRaw) {
      if (raw_len == 0 || payload_len != raw_len || raw_len > kMaxChunkSize) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      rc = cls_read_exact_incremental(cb, inst, in_buf, payload_len);
      if (rc < 0) return rc;
      if (crc32_ieee_update(0u, in_buf.data(), payload_len) != expected_crc) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      stream_crc = crc32_ieee_update(stream_crc, in_buf.data(), payload_len);
      total_raw += (uint64_t)payload_len;
      rc = cls_write_all(cb, inst, in_buf.data(), payload_len);
      if (rc < 0) return rc;
      continue;
    }

    if (kind == kRecBalrogg) {
      if (raw_len == 0 || payload_len == 0 || raw_len > kMaxSingleAudio ||
          payload_len > kMaxSingleAudio) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      rc = cls_read_exact_incremental(cb, inst, in_buf, payload_len);
      if (rc < 0) return rc;

      uint8_t* dec_ptr = nullptr;
      size_t dec_len = 0;
      int dr = -1;
      {
        MutexGuard lk;
        dr = balrogg_decode_mem_capped(in_buf.data(), payload_len, (size_t)raw_len, &dec_ptr, &dec_len);
      }
      if (dr != 0 || !dec_ptr || dec_len != (size_t)raw_len ||
          crc32_ieee_update(0u, dec_ptr, dec_len) != expected_crc) {
        free(dec_ptr);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      stream_crc = crc32_ieee_update(stream_crc, dec_ptr, dec_len);
      total_raw += (uint64_t)dec_len;
      rc = cls_write_all(cb, inst, dec_ptr, dec_len);
      free(dec_ptr);
      if (rc < 0) return rc;
      continue;
    }

    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }
}

} // namespace

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void* instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  try {
  switch (op) {
    case CLS_INIT:
      callback(instance, CLS_ID, (void*)"cls.balrogg.10", 0);
      callback(instance, CLS_VERSION, (void*)"1.0.0", 0);
      (void)callback(instance, CLS_DESC, (void *)"Lossless Ogg/Opus/MP3/MOD/IT audio transcoder", 0);
      (void)callback(instance, CLS_HELP, (void *)"Usage: -mbalrogg[:l=1..20][:b=64k..64m][:vorbis=0|1][:opus=0|1][:mp3=0|1]  (default b=32m)", 0);
      callback(instance, CLS_THREAD_SAFE, nullptr, 0);
      return CLS_OK;
    case CLS_DONE:
    case CLS_FLUSH:
      return CLS_OK;
    case CLS_PREPARE_METHOD: {
      char param_str[CLS_MAX_PARAMSTR_SIZE] = "";
      int rc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
      if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
      param_str[CLS_MAX_PARAMSTR_SIZE - 1] = '\0';

      BalroggOpts opt;
      if (!parse_params(param_str, &opt)) return CLS_ERROR_INVALID_COMPRESSOR;

      uint64_t cmem = (uint64_t)opt.chunk_size + (128ULL << 20);
      if (cmem > (uint64_t)INT_MAX) cmem = (uint64_t)INT_MAX;
      uint64_t dmem = (uint64_t)opt.chunk_size + (128ULL << 20);
      if (dmem > (uint64_t)INT_MAX) dmem = (uint64_t)INT_MAX;
      callback(instance, CLS_MEMORY, nullptr, (int)cmem);
      callback(instance, CLS_DECOMPRESSION_MEMORY, nullptr, (int)dmem);
      callback(instance, CLS_EXPAND_DATA, nullptr, 1);
      return CLS_OK;
    }
    case CLS_COMPRESS:
      try {
        return handle_compress(callback, instance);
      } catch (const std::bad_alloc&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      } catch (...) {
        return CLS_ERROR_GENERAL;
      }
    case CLS_DECOMPRESS:
      try {
        return handle_decompress(callback, instance);
      } catch (const std::bad_alloc&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      } catch (...) {
        return CLS_ERROR_GENERAL;
      }
    default:
      return CLS_ERROR_NOT_IMPLEMENTED;
  }
  } catch (const std::bad_alloc&) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    return CLS_ERROR_GENERAL;
  }
}

