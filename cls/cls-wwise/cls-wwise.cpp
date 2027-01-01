/*
 * cls-wwise.cpp - Lossless Wwise / FMOD bank precompressor for FreeArc-c.
 *
 * Recognizes loose WEM, SoundBank (BKHD), file packages (AKPK) and FSB5.
 * PCM payloads are recompressed with WavPack. Wwise Vorbis payloads are
 * converted to Ogg Vorbis (ww2ogg 0.24, aoTuV_603 codebooks) and recompressed
 * with balrogg. Modified packets are restored bit-exactly. The original file
 * is rebuilt bit-exactly.
 *
 * Stream WWAV v1 uses the same 12+20 record framing as CSO1 / KT2P.
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <new>
#include <string>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#endif

#include "cls.h"
#include "../cls_crc32.h"
#include "wavpack.h"
#include "wem_export.h"
#include "blr_inproc.h"

#ifdef _WIN32
#define CLS_EXPORT extern "C" __declspec(dllexport)
#else
#define CLS_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

constexpr uint8_t kMagic[4] = {'W', 'W', 'A', 'V'};
constexpr uint8_t kVer = 1;
constexpr size_t kRec = 20;
constexpr uint8_t kRaw = 0x00, kBank = 0x01, kEnd = 0xFF;
constexpr uint8_t kSlotRaw = 0, kSlotWv = 1, kSlotVorbis = 2, kSlotOpus = 3;
constexpr uint32_t kMaxFile = 128u * 1024u * 1024u;
constexpr uint32_t kChunkMin = 64u * 1024u;
constexpr uint32_t kChunkDef = 32u * 1024u * 1024u;
constexpr uint32_t kChunkMax = 128u * 1024u * 1024u;

struct Opts {
  uint32_t chunk;
  int pcm;
  int vorbis;
  int opus;
  int verify;
};

struct Region {
  uint64_t off, len;
  uint8_t kind;
  uint16_t channels;
  uint32_t rate;
  uint8_t bps;
  uint8_t hdr_size;
  std::vector<uint16_t> pkt_size;
  std::vector<uint32_t> granule;
  std::vector<uint8_t> coded;
};

static uint32_t ld32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}
static uint64_t ld64(const uint8_t* p) {
  return (uint64_t)ld32(p) | ((uint64_t)ld32(p + 4) << 32);
}
static uint16_t ld16(const uint8_t* p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static void st32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}
static void append32(std::vector<uint8_t>& v, uint32_t x) {
  uint8_t b[4];
  st32(b, x);
  v.insert(v.end(), b, b + 4);
}
static void append64(std::vector<uint8_t>& v, uint64_t x) {
  append32(v, (uint32_t)x);
  append32(v, (uint32_t)(x >> 32));
}

static uint32_t crc32(uint32_t crc, const uint8_t* data, size_t len) {
  return cls_crc32_ieee(crc, data, len);
}

static int cls_write(CLS_CALLBACK cb, void* inst, const void* data, size_t len) {
  const uint8_t* p = (const uint8_t*)data;
  size_t off = 0;
  while (off < len) {
    size_t n = len - off;
    if (n > (size_t)INT_MAX) n = (size_t)INT_MAX;
    int rc = cb(inst, CLS_FULL_WRITE, (void*)(p + off), (int)n);
    if (rc < 0) return rc;
    if (rc != (int)n) return CLS_ERROR_WRITE;
    off += n;
  }
  return CLS_OK;
}

static int cls_read(CLS_CALLBACK cb, void* inst, void* dst, size_t len) {
  uint8_t* p = (uint8_t*)dst;
  size_t off = 0;
  while (off < len) {
    size_t n = len - off;
    if (n > (size_t)INT_MAX) n = (size_t)INT_MAX;
    int rc = cb(inst, CLS_FULL_READ, p + off, (int)n);
    if (rc < 0) return rc;
    if (rc == 0) break;
    off += (size_t)rc;
    if ((size_t)rc < n) break;
  }
  return (int)off;
}

static int emit_rec(CLS_CALLBACK cb, void* inst, uint8_t kind, uint32_t raw_len,
                    const uint8_t* pay, uint32_t pay_len, uint32_t raw_crc,
                    uint32_t pay_crc) {
  uint8_t h[kRec];
  memset(h, 0, sizeof(h));
  h[0] = kind;
  st32(h + 4, raw_len);
  st32(h + 8, pay_len);
  st32(h + 12, raw_crc);
  st32(h + 16, pay_crc);
  int rc = cls_write(cb, inst, h, sizeof(h));
  if (rc != CLS_OK) return rc;
  if (pay_len && pay) return cls_write(cb, inst, pay, pay_len);
  return CLS_OK;
}

struct WvSink {
  std::vector<uint8_t>* buf;
  bool failed;
};
static int wv_out(void* id, void* data, int32_t n) {
  WvSink* s = (WvSink*)id;
  if (!s || s->failed || n < 0) return 0;
  if (n == 0) return 1;
  try {
    const uint8_t* p = (const uint8_t*)data;
    s->buf->insert(s->buf->end(), p, p + n);
  } catch (...) {
    s->failed = true;
    return 0;
  }
  return 1;
}

struct WvMem {
  const uint8_t* data;
  int64_t len, pos;
  int pushed;
};
static int32_t mr_read(void* id, void* dst, int32_t n) {
  WvMem* m = (WvMem*)id;
  uint8_t* o = (uint8_t*)dst;
  int32_t c = 0;
  if (m->pushed != EOF) {
    *o++ = (uint8_t)m->pushed;
    m->pushed = EOF;
    c++;
    n--;
  }
  int64_t avail = m->len - m->pos;
  if (avail > 0 && n > 0) {
    int32_t t = avail < n ? (int32_t)avail : n;
    memcpy(o, m->data + m->pos, (size_t)t);
    m->pos += t;
    c += t;
  }
  return c;
}
static int32_t mr_write(void*, void*, int32_t) { return 0; }
static int64_t mr_pos(void* id) {
  WvMem* m = (WvMem*)id;
  return m->pos - (m->pushed != EOF ? 1 : 0);
}
static int mr_set(void* id, int64_t pos) {
  WvMem* m = (WvMem*)id;
  if (pos < 0 || pos > m->len) return -1;
  m->pos = pos;
  m->pushed = EOF;
  return 0;
}
static int mr_rel(void* id, int64_t d, int mode) {
  WvMem* m = (WvMem*)id;
  int64_t b = mode == SEEK_CUR ? mr_pos(id) : mode == SEEK_END ? m->len : 0;
  if (mode != SEEK_SET && mode != SEEK_CUR && mode != SEEK_END) return -1;
  return mr_set(id, b + d);
}
static int mr_push(void* id, int c) {
  WvMem* m = (WvMem*)id;
  if (m->pushed != EOF) return EOF;
  m->pushed = c & 0xff;
  return m->pushed;
}
static int64_t mr_len(void* id) { return ((WvMem*)id)->len; }
static int mr_seekok(void*) { return 1; }
static int mr_trunc(void*) { return 0; }
static int mr_close(void*) { return 0; }
static WavpackStreamReader64 g_reader = {
    mr_read, mr_write, mr_pos, mr_set, mr_rel, mr_push, mr_len, mr_seekok,
    mr_trunc, mr_close};

static bool wavpack_pcm(const uint8_t* pcm, size_t nbytes, uint16_t ch,
                        uint32_t rate, uint8_t bps, std::vector<uint8_t>& out) {
  if (ch == 0 || bps < 1 || bps > 4 || nbytes % ((size_t)ch * bps) != 0)
    return false;
  uint32_t frames = (uint32_t)(nbytes / ((size_t)ch * bps));
  out.clear();
  WvSink sink{&out, false};
  WavpackContext* wpc = WavpackOpenFileOutput(wv_out, &sink, NULL);
  if (!wpc) return false;
  WavpackConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.bytes_per_sample = bps;
  cfg.bits_per_sample = bps * 8;
  cfg.num_channels = ch;
  cfg.sample_rate = (int32_t)rate;
  cfg.channel_mask = ch == 1 ? 4 : (ch == 2 ? 3 : 0);
  cfg.flags = CONFIG_HIGH_FLAG | CONFIG_VERY_HIGH_FLAG | CONFIG_EXTRA_MODE;
  cfg.xmode = 6;
  if (ch == 2) cfg.flags |= CONFIG_OPTIMIZE_MONO;
  if (bps >= 3) cfg.flags |= CONFIG_OPTIMIZE_32BIT;
  if (!WavpackSetConfiguration64(wpc, &cfg, (int64_t)frames, NULL) ||
      !WavpackPackInit(wpc)) {
    WavpackCloseFile(wpc);
    return false;
  }
  std::vector<int32_t> tmp(4096u * ch);
  size_t off = 0;
  uint32_t left = frames;
  while (left) {
    uint32_t take = left > 4096u ? 4096u : left;
    const uint8_t* s = pcm + off;
    for (uint32_t i = 0; i < take * ch; i++) {
      if (bps == 1)
        tmp[i] = (int32_t)s[i] - 128;
      else if (bps == 2)
        tmp[i] = (int16_t)ld16(s + i * 2);
      else if (bps == 3) {
        uint32_t u = s[i * 3] | (s[i * 3 + 1] << 8) | (s[i * 3 + 2] << 16);
        tmp[i] = (int32_t)(u << 8) >> 8;
      } else
        tmp[i] = (int32_t)ld32(s + i * 4);
    }
    if (!WavpackPackSamples(wpc, tmp.data(), take) || sink.failed) {
      WavpackCloseFile(wpc);
      if (sink.failed) throw std::bad_alloc();
      return false;
    }
    off += (size_t)take * ch * bps;
    left -= take;
  }
  bool ok = WavpackFlushSamples(wpc) && !sink.failed && !out.empty();
  bool oom = sink.failed;
  WavpackCloseFile(wpc);
  if (oom) throw std::bad_alloc();
  return ok;
}

static bool unwavpack(const uint8_t* wv, size_t wv_len, uint16_t ch, uint8_t bps,
                      uint32_t frames, std::vector<uint8_t>& pcm) {
  WvMem mem{wv, (int64_t)wv_len, 0, EOF};
  char err[80] = "";
  WavpackContext* wpc =
      WavpackOpenFileInputEx64(&g_reader, &mem, NULL, err, OPEN_ALT_TYPES, 0);
  if (!wpc) return false;
  if (WavpackGetNumChannels(wpc) != (int)ch ||
      WavpackGetBytesPerSample(wpc) != (int)bps ||
      WavpackGetNumSamples64(wpc) != (int64_t)frames) {
    WavpackCloseFile(wpc);
    return false;
  }
  pcm.assign((size_t)frames * ch * bps, 0);
  std::vector<int32_t> tmp(4096u * ch);
  uint32_t left = frames;
  size_t off = 0;
  while (left) {
    uint32_t want = left > 4096u ? 4096u : left;
    if (WavpackUnpackSamples(wpc, tmp.data(), want) != want) {
      WavpackCloseFile(wpc);
      return false;
    }
    for (uint32_t i = 0; i < want * ch; i++) {
      uint8_t* d = pcm.data() + off + (size_t)i * bps;
      int32_t s = tmp[i];
      if (bps == 1)
        d[0] = (uint8_t)(s + 128);
      else if (bps == 2) {
        d[0] = (uint8_t)s;
        d[1] = (uint8_t)(s >> 8);
      } else if (bps == 3) {
        d[0] = (uint8_t)s;
        d[1] = (uint8_t)(s >> 8);
        d[2] = (uint8_t)(s >> 16);
      } else
        st32(d, (uint32_t)s);
    }
    off += (size_t)want * ch * bps;
    left -= want;
  }
  int bad = WavpackGetNumErrors(wpc);
  WavpackCloseFile(wpc);
  return bad == 0;
}

#ifdef _WIN32
static SRWLOCK g_balrogg_mu = SRWLOCK_INIT;
struct BalroggLock {
  BalroggLock() { AcquireSRWLockExclusive(&g_balrogg_mu); }
  ~BalroggLock() { ReleaseSRWLockExclusive(&g_balrogg_mu); }
};
#else
static pthread_mutex_t g_balrogg_mu = PTHREAD_MUTEX_INITIALIZER;
struct BalroggLock {
  BalroggLock() { pthread_mutex_lock(&g_balrogg_mu); }
  ~BalroggLock() { pthread_mutex_unlock(&g_balrogg_mu); }
};
#endif

static bool balrogg_pack_fmt(const std::vector<uint8_t>& ogg, unsigned fmt_mask,
                             std::vector<uint8_t>& packed) {
  BalroggLock lock;
  uint8_t* out = NULL;
  size_t out_len = 0;
  int rc = balrogg_encode_mem(ogg.data(), ogg.size(), 8, fmt_mask, &out, &out_len);
  if (rc != BLR_ENC_OK || !out || out_len == 0 || out_len >= ogg.size()) {
    free(out);
    return false;
  }
  uint8_t* back = NULL;
  size_t back_len = 0;
  int dr = balrogg_decode_mem(out, out_len, &back, &back_len);
  bool ok = dr == 0 && back && back_len == ogg.size() &&
            memcmp(back, ogg.data(), ogg.size()) == 0;
  if (ok) packed.assign(out, out + out_len);
  free(out);
  free(back);
  return ok;
}

static bool balrogg_pack(const std::vector<uint8_t>& ogg, std::vector<uint8_t>& packed) {
  return balrogg_pack_fmt(ogg, BLR_FMT_VORBIS, packed);
}

static bool balrogg_unpack(const uint8_t* in, size_t n, std::vector<uint8_t>& ogg) {
  BalroggLock lock;
  uint8_t* out = NULL;
  size_t out_len = 0;
  int dr = balrogg_decode_mem(in, n, &out, &out_len);
  if (dr != 0 || !out || out_len == 0) {
    free(out);
    return false;
  }
  ogg.assign(out, out + out_len);
  free(out);
  return true;
}

static bool ogg_packets_skip(const uint8_t* ogg, size_t len, int skip_pkts,
                             std::vector<std::vector<uint8_t> >& pkts) {
  pkts.clear();
  size_t o = 0;
  std::vector<uint8_t> cur;
  int open = 0;
  while (o + 27 <= len) {
    if (memcmp(ogg + o, "OggS", 4) != 0) return false;
    int nseg = ogg[o + 26];
    if (o + 27 + (size_t)nseg > len) return false;
    size_t body = o + 27 + (size_t)nseg;
    size_t total = 0;
    for (int i = 0; i < nseg; i++) total += ogg[o + 27 + i];
    if (body + total > len) return false;
    size_t p = body;
    for (int i = 0; i < nseg; i++) {
      int lace = ogg[o + 27 + i];
      cur.insert(cur.end(), ogg + p, ogg + p + lace);
      p += (size_t)lace;
      if (lace < 255) {
        if (open >= skip_pkts) pkts.push_back(cur);
        open++;
        cur.clear();
      }
    }
    o = body + total;
  }
  return o == len;
}

static bool ogg_packets(const uint8_t* ogg, size_t len, std::vector<std::vector<uint8_t> >& pkts) {
  return ogg_packets_skip(ogg, len, 3, pkts);
}

static uint32_t ogg_crc32(const uint8_t* data, size_t len) {
  uint32_t crc = 0;
  for (size_t i = 0; i < len; i++) {
    crc ^= (uint32_t)data[i] << 24;
    for (int b = 0; b < 8; b++)
      crc = (crc & 0x80000000u) ? ((crc << 1) ^ 0x04C11DB7u) : (crc << 1);
  }
  return crc;
}

static void ogg_flush_page(std::vector<uint8_t>& out, uint8_t header_type,
                           uint64_t granule, uint32_t serial, uint32_t seq,
                           const std::vector<uint8_t>& segs,
                           const std::vector<uint8_t>& body) {
  size_t off = out.size();
  out.push_back('O'); out.push_back('g'); out.push_back('g'); out.push_back('S');
  out.push_back(0);
  out.push_back(header_type);
  append64(out, granule);
  append32(out, serial);
  append32(out, seq);
  append32(out, 0); /* CRC placeholder */
  out.push_back((uint8_t)segs.size());
  out.insert(out.end(), segs.begin(), segs.end());
  out.insert(out.end(), body.begin(), body.end());
  uint32_t crc = ogg_crc32(out.data() + off, out.size() - off);
  st32(out.data() + off + 22, crc);
}

/*
 * Wrap raw Wwise OPUS_WEM (0x3041) packets into a deterministic RFC 7845 Ogg Opus
 * stream accepted by balrogg (BLR_FMT_OPUS). On decode, ogg_packets_skip(..., 2)
 * extracts the exact raw packet bytes back in order.
 */
static bool build_wwise_opus_ogg(const uint8_t* data, size_t data_len,
                                 const uint8_t* seek, size_t seek_count,
                                 uint16_t channels, uint16_t pre_skip,
                                 uint16_t spf, uint8_t mapping,
                                 uint32_t channel_type, uint32_t channel_layout,
                                 std::vector<uint8_t>& ogg) {
  if (channels == 0 || channels > 255 || seek_count == 0) return false;
  std::vector<uint8_t> head;
  head.insert(head.end(), {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd'});
  head.push_back(1); /* version */
  head.push_back((uint8_t)channels);
  head.push_back((uint8_t)(pre_skip & 0xFFu));
  head.push_back((uint8_t)(pre_skip >> 8));
  append32(head, 48000u);
  head.push_back(0); head.push_back(0); /* output gain = 0 */
  if (mapping == 1 && channel_type == 1 && channels <= 8) {
    static const uint8_t kMapMatrix[8][8] = {
      {0, 0, 0, 0, 0, 0, 0, 0},
      {0, 1, 0, 0, 0, 0, 0, 0},
      {0, 2, 1, 0, 0, 0, 0, 0},
      {0, 1, 2, 3, 0, 0, 0, 0},
      {0, 4, 1, 2, 3, 0, 0, 0},
      {0, 4, 1, 2, 3, 5, 0, 0},
      {0, 6, 1, 2, 3, 4, 5, 0},
      {0, 6, 1, 2, 3, 4, 5, 7},
    };
    uint8_t coupled = 0;
    switch (channel_layout) {
      case 0x63Fu: coupled = 3; break; /* 7.1 */
      case 0x60Fu:                     /* 5.1 */
      case 0x607u: coupled = 2; break; /* 5.0 */
      case 0x603u: coupled = 2; break; /* quad side */
      case 0x007u:                     /* 2.1 xiph */
      case 0x003u: coupled = 1; break; /* stereo */
      default:     coupled = 0; break;
    }
    if (coupled > channels) return false;
    uint8_t streams = (uint8_t)(channels - coupled);
    if (streams == 0) return false;
    head.push_back(1);
    head.push_back(streams);
    head.push_back(coupled);
    for (uint16_t i = 0; i < channels; i++)
      head.push_back(kMapMatrix[channels - 1][i]);
  } else if (mapping == 255 && channel_type != 0) {
    head.push_back(255);
    head.push_back((uint8_t)channels);
    head.push_back(0);
    for (uint16_t i = 0; i < channels; i++) head.push_back((uint8_t)i);
  } else if (channels <= 2) {
    head.push_back(0); /* standard mono/stereo */
  } else {
    return false;
  }

  std::vector<uint8_t> tags;
  tags.insert(tags.end(), {'O', 'p', 'u', 's', 'T', 'a', 'g', 's'});
  append32(tags, 2u);
  tags.push_back('w'); tags.push_back('w');
  append32(tags, 0u);

  /* Validate seek table covers data_len exactly with non-empty packets. */
  size_t total_check = 0;
  for (size_t i = 0; i < seek_count; i++) {
    uint16_t psz = ld16(seek + i * 2u);
    if (psz == 0 || psz > data_len - total_check) return false;
    total_check += psz;
  }
  if (total_check != data_len) return false;

  const uint32_t serial = 0x57574F50u; /* "WWOP" */
  uint32_t seq = 0;
  ogg.clear();
  {
    std::vector<uint8_t> s(1, (uint8_t)head.size());
    ogg_flush_page(ogg, 0x02u, 0, serial, seq++, s, head);
  }
  {
    std::vector<uint8_t> s(1, (uint8_t)tags.size());
    ogg_flush_page(ogg, 0x00u, 0, serial, seq++, s, tags);
  }

  std::vector<uint8_t> segs, body;
  uint64_t granule = 0;
  uint64_t step = spf ? (uint64_t)spf : 960u;
  size_t pos = 0;
  bool cont = false;
  for (size_t i = 0; i < seek_count; i++) {
    uint16_t psz = ld16(seek + i * 2u);
    const uint8_t* p = data + pos;
    pos += psz;
    size_t rem = psz;
    size_t need_segs = (rem / 255u) + 1u;
    if (!segs.empty() && segs.size() + need_segs > 255u) {
      ogg_flush_page(ogg, cont ? 0x01u : 0x00u, granule, serial, seq++, segs, body);
      segs.clear();
      body.clear();
      cont = false;
    }
    granule += step;
    while (rem >= 255u) {
      segs.push_back(255u);
      body.insert(body.end(), p, p + 255u);
      p += 255u;
      rem -= 255u;
      if (segs.size() == 255u) {
        ogg_flush_page(ogg, cont ? 0x01u : 0x00u, granule, serial, seq++, segs, body);
        segs.clear();
        body.clear();
        cont = true;
      }
    }
    segs.push_back((uint8_t)rem);
    if (rem) body.insert(body.end(), p, p + rem);
    cont = false;
    if (i + 1u == seek_count || body.size() >= 16384u) {
      uint8_t flags = (i + 1u == seek_count) ? 0x04u : 0x00u;
      ogg_flush_page(ogg, flags, granule, serial, seq++, segs, body);
      segs.clear();
      body.clear();
    }
  }
  return true;
}

static int read_lsbits(const uint8_t* p, size_t n, size_t* bit, int k) {
  int v = 0;
  for (int i = 0; i < k; i++) {
    size_t byte = *bit / 8;
    int b = (int)(*bit % 8);
    if (byte >= n) return -1;
    if ((p[byte] >> b) & 1) v |= 1 << i;
    (*bit)++;
  }
  return v;
}

static bool restore_mod(const uint8_t* pkt, size_t pkt_len, int mode_bits,
                        const uint8_t* flags, int mode_count, uint32_t orig_size,
                        std::vector<uint8_t>& out) {
  if (mode_bits < 1 || mode_bits > 6 || orig_size < 1 || mode_count < 1) return false;
  size_t bit = 0;
  if (read_lsbits(pkt, pkt_len, &bit, 1) != 0) return false;
  int mode = read_lsbits(pkt, pkt_len, &bit, mode_bits);
  if (mode < 0 || mode >= mode_count) return false;
  if (flags[mode]) {
    if (read_lsbits(pkt, pkt_len, &bit, 2) < 0) return false;
  }
  int rem = read_lsbits(pkt, pkt_len, &bit, 8 - mode_bits);
  if (rem < 0) return false;
  out.clear();
  out.push_back((uint8_t)(mode | (rem << mode_bits)));
  for (uint32_t i = 1; i < orig_size; i++) {
    int c = read_lsbits(pkt, pkt_len, &bit, 8);
    if (c < 0) return false;
    out.push_back((uint8_t)c);
  }
  return true;
}

static bool parse_wave_regions(const uint8_t* file, size_t len, size_t base,
                               const Opts& opts, std::vector<Region>& regs) {
  if (base + 12 > len) return false;
  int be = memcmp(file + base, "RIFX", 4) == 0;
  if (!be && memcmp(file + base, "RIFF", 4) != 0) return false;
  auto u16 = [&](size_t o) {
    return be ? (uint16_t)((file[o] << 8) | file[o + 1]) : ld16(file + o);
  };
  auto u32 = [&](size_t o) {
    return be ? ((uint32_t)file[o] << 24) | ((uint32_t)file[o + 1] << 16) |
                    ((uint32_t)file[o + 2] << 8) | file[o + 3]
              : ld32(file + o);
  };
  if (memcmp(file + base + 8, "WAVE", 4) != 0) return false;
  uint32_t riff_sz = u32(base + 4);
  size_t riff_end = base + 8 + riff_sz;
  if (riff_end > len) riff_end = len;
  size_t o = base + 12;
  uint16_t tag = 0, ch = 0, block_align = 0, bps = 0;
  uint32_t rate = 0;
  size_t fmt_off = 0, fmt_sz = 0;
  size_t seek_off = 0, seek_sz = 0;
  size_t meta_off = 0, meta_sz = 0;
  size_t data_off = 0, data_len = 0;
  while (o + 8 <= riff_end) {
    uint32_t sz = u32(o + 4);
    if (o + 8 + sz > riff_end) return false;
    if (memcmp(file + o, "fmt ", 4) == 0 && sz >= 16) {
      fmt_off = o + 8;
      fmt_sz = sz;
      tag = u16(o + 8);
      ch = u16(o + 10);
      rate = u32(o + 12);
      block_align = u16(o + 20);
      bps = u16(o + 22);
    } else if (memcmp(file + o, "seek", 4) == 0) {
      seek_off = o + 8;
      seek_sz = sz;
    } else if (memcmp(file + o, "meta", 4) == 0) {
      meta_off = o + 8;
      meta_sz = sz;
    } else if (memcmp(file + o, "data", 4) == 0) {
      data_off = o + 8;
      data_len = sz;
    }
    o += 8 + sz + (sz & 1);
  }
  if (!data_off || !data_len) return false;
  Region r;
  r.off = data_off;
  r.len = data_len;
  r.channels = ch ? ch : 1;
  r.rate = rate ? rate : 44100;
  r.bps = 0;
  r.hdr_size = 0;
  r.kind = kSlotRaw;
  const uint8_t* data = file + data_off;
  if (opts.pcm && (tag == 1 || tag == 3) && (bps == 8 || bps == 16 || bps == 24 || bps == 32)) {
    r.bps = (uint8_t)(bps / 8);
    if (tag == 3) r.bps = 4;
    if (wavpack_pcm(data, data_len, r.channels, r.rate, r.bps, r.coded))
      r.kind = kSlotWv;
  } else if (opts.vorbis && tag == 0xFFFF) {
    /* Try aoTuV 6.03 first (modern Wwise), then fall back to classic
     * packed_codebooks.bin for older titles. Decode never touches codebooks,
     * so WWAV v1 stays 100% unchanged. */
    for (int use_classic = 0; use_classic <= 1 && r.kind == kSlotRaw; use_classic++) {
      std::vector<uint8_t> ogg;
      WwiseMap map;
      if (wwise_wem_to_ogg(file + base, len - base, ogg, &map, use_classic) &&
          map.header_size >= 2 &&
          (size_t)map.data_off + map.data_size <= len - base) {
        size_t audio = (size_t)map.data_off + map.first_audio;
        std::vector<uint16_t> psz;
        std::vector<uint32_t> gran;
        std::vector<std::vector<uint8_t> > rawpk;
        int hdr = map.header_size;
        bool walked = false;
        if (hdr == 2 || hdr == 6) {
          size_t o = audio;
          size_t end = (size_t)map.data_off + map.data_size;
          walked = true;
          while (o + (size_t)hdr <= end) {
            uint32_t sz = ld16(file + base + o);
            uint32_t g = hdr == 6 ? ld32(file + base + o + 2) : 0;
            if (sz == 0 || o + (size_t)hdr + sz > end) {
              walked = false;
              break;
            }
            psz.push_back((uint16_t)sz);
            gran.push_back(g);
            rawpk.push_back(std::vector<uint8_t>(file + base + o + hdr,
                                                 file + base + o + hdr + sz));
            o += (size_t)hdr + sz;
          }
          if (o != end) walked = false;
        }
        std::vector<std::vector<uint8_t> > pkts;
        if (walked && ogg_packets(ogg.data(), ogg.size(), pkts) && pkts.size() == psz.size()) {
          bool same = true;
          for (size_t i = 0; same && i < pkts.size(); i++) {
            if (!map.mod_packets) {
              if (pkts[i].size() != psz[i] ||
                  memcmp(pkts[i].data(), rawpk[i].data(), psz[i]) != 0)
                same = false;
            } else {
              std::vector<uint8_t> restored;
              if (!restore_mod(pkts[i].data(), pkts[i].size(), map.mode_bits, map.mode_flag,
                               map.mode_count, psz[i], restored) ||
                  restored.size() != rawpk[i].size() ||
                  memcmp(restored.data(), rawpk[i].data(), restored.size()) != 0)
                same = false;
            }
          }
          std::vector<uint8_t> packed;
          if (same && balrogg_pack(ogg, packed)) {
            std::vector<uint8_t> wrapped;
            wrapped.push_back(map.mod_packets ? 1 : 0);
            if (map.mod_packets) {
              wrapped.push_back((uint8_t)map.mode_bits);
              wrapped.push_back((uint8_t)map.mode_count);
              for (int i = 0; i < map.mode_count && i < 64; i++)
                wrapped.push_back(map.mode_flag[i]);
            }
            wrapped.insert(wrapped.end(), packed.begin(), packed.end());
            r.off = base + audio;
            r.len = ((size_t)map.data_off + map.data_size) - audio;
            r.hdr_size = (uint8_t)hdr;
            r.pkt_size.swap(psz);
            r.granule.swap(gran);
            r.coded.swap(wrapped);
            r.kind = kSlotVorbis;
          }
        }
      }
    }
    (void)data;
  } else if (opts.opus && tag == 0x3040 && block_align == 0 && bps == 0) {
    size_t skip_meta = 0;
    if (meta_off && meta_sz >= 8) {
      uint32_t ms = u32(meta_off + 4);
      if (ms < data_len) skip_meta = ms;
    }
    size_t ogg_len = data_len - skip_meta;
    if (ogg_len >= 28 && memcmp(file + data_off + skip_meta, "OggS", 4) == 0) {
      std::vector<uint8_t> ogg(file + data_off + skip_meta, file + data_off + data_len);
      std::vector<uint8_t> packed;
      if (balrogg_pack_fmt(ogg, BLR_FMT_OPUS, packed) && packed.size() + 36 < ogg_len) {
        r.off = data_off + skip_meta;
        r.len = ogg_len;
        r.hdr_size = 1; /* 1 = standard Ogg Opus stream verbatim */
        r.coded.swap(packed);
        r.kind = kSlotOpus;
      }
    }
  } else if (opts.opus && tag == 0x3041 && block_align == 0 && bps == 0 &&
             fmt_off && fmt_sz >= 0x24 && seek_off && seek_sz >= 2 && (seek_sz & 1) == 0) {
    uint16_t spf = u16(fmt_off + 0x12);
    uint32_t table_count = u32(fmt_off + 0x1c);
    uint16_t pre_skip = u16(fmt_off + 0x20);
    uint8_t ver = file[fmt_off + 0x22];
    uint8_t mapping = file[fmt_off + 0x23];
    uint16_t extra_sz = u16(fmt_off + 0x10);
    uint32_t ch_layout = 0, ch_type = 0;
    if (extra_sz >= 6 && fmt_sz >= 0x18) {
      ch_layout = u32(fmt_off + 0x14);
      if ((ch_layout & 0xFFu) == ch) {
        ch_type = (ch_layout >> 8) & 0x0Fu;
        ch_layout >>= 12;
      }
    }
    if (ver == 1 && !be && table_count == seek_sz / 2u) {
      std::vector<uint8_t> ogg;
      std::vector<std::vector<uint8_t> > check_pkts;
      std::vector<uint8_t> packed;
      if (build_wwise_opus_ogg(data, data_len, file + seek_off, table_count, ch, pre_skip,
                               spf, mapping, ch_type, ch_layout, ogg) &&
          ogg_packets_skip(ogg.data(), ogg.size(), 2, check_pkts) &&
          check_pkts.size() == table_count &&
          balrogg_pack_fmt(ogg, BLR_FMT_OPUS, packed) &&
          packed.size() + 36 < data_len) {
        bool same = true;
        size_t pos = 0;
        for (size_t i = 0; same && i < table_count; i++) {
          uint16_t psz = ld16(file + seek_off + i * 2u);
          if (check_pkts[i].size() != psz || pos + psz > data_len ||
              memcmp(check_pkts[i].data(), data + pos, psz) != 0)
            same = false;
          pos += psz;
        }
        if (same && pos == data_len) {
          r.off = data_off;
          r.len = data_len;
          r.hdr_size = 0; /* 0 = concatenated raw Opus packets from Ogg Opus */
          r.coded.swap(packed);
          r.kind = kSlotOpus;
        }
      }
    }
  }
  if (r.kind != kSlotRaw) regs.push_back(std::move(r));
  return true;
}

static void collect_ranges(const uint8_t* file, size_t len, const Opts& opts,
                           std::vector<Region>& regs) {
  if (len >= 12 && (memcmp(file, "RIFF", 4) == 0 || memcmp(file, "RIFX", 4) == 0))
    parse_wave_regions(file, len, 0, opts, regs);
  if (len >= 8 && memcmp(file, "BKHD", 4) == 0) {
    size_t o = 0;
    size_t data_payload = 0;
    std::vector<std::pair<uint32_t, uint32_t> > idx;
    while (o + 8 <= len) {
      uint32_t clen = ld32(file + o + 4);
      if (o + 8 + clen > len) break;
      if (memcmp(file + o, "DIDX", 4) == 0) {
        for (uint32_t i = 0; i + 12 <= clen; i += 12) {
          uint32_t rel = ld32(file + o + 8 + i + 4);
          uint32_t sz = ld32(file + o + 8 + i + 8);
          idx.push_back(std::make_pair(rel, sz));
        }
      } else if (memcmp(file + o, "DATA", 4) == 0) {
        data_payload = o + 8;
      }
      o += 8 + clen;
    }
    if (data_payload != 0) {
      for (size_t i = 0; i < idx.size(); i++) {
        size_t abs = data_payload + idx[i].first;
        if (abs + idx[i].second <= len)
          parse_wave_regions(file, abs + idx[i].second, abs, opts, regs);
      }
    }
  }
  if (len >= 24 && memcmp(file, "AKPK", 4) == 0) {
    uint32_t header = ld32(file + 4);
    if (header >= 24 && header <= len) {
      size_t o = header;
      while (o + 4 <= len) {
        if (o + 12 <= len &&
            (memcmp(file + o, "RIFF", 4) == 0 || memcmp(file + o, "RIFX", 4) == 0)) {
          uint32_t sz = ld32(file + o + 4);
          size_t end = o + 8 + sz;
          if (end <= len) parse_wave_regions(file, end, o, opts, regs);
        }
        o++;
      }
    }
  }
  if (len >= 60 && memcmp(file, "FSB5", 4) == 0 && ld32(file + 4) == 1) {
    uint32_t sh = ld32(file + 12);
    uint32_t names = ld32(file + 16);
    uint32_t data = ld32(file + 20);
    uint32_t codec = ld32(file + 24);
    size_t data_off = 60u + sh + names;
    if (data_off + data <= len && opts.pcm && codec == 2 && (data % 2) == 0) {
      uint16_t ch = 1;
      uint32_t rate = 44100;
      if (sh >= 8 && 60 + 8 <= len) {
        uint64_t raw = ld64(file + 60);
        int next = (int)(raw & 1u);
        unsigned freq = (unsigned)((raw >> 1) & 0xFu);
        static const uint32_t kRates[10] = {0,     8000,  11000, 11025, 16000,
                                            22050, 24000, 32000, 44100, 48000};
        ch = (uint16_t)(((raw >> 5) & 1u) + 1u);
        if (freq < 10 && kRates[freq]) rate = kRates[freq];
        size_t o = 68;
        size_t sh_end = 60u + sh;
        if (sh_end > len) sh_end = len;
        while (next && o + 4 <= sh_end) {
          uint32_t c = ld32(file + o);
          o += 4;
          next = (int)(c & 1u);
          uint32_t csize = (c >> 1) & 0xFFFFFFu;
          uint32_t ctype = (c >> 25) & 0x7Fu;
          if (csize > sh_end - o) break;
          if (ctype == 1 && csize >= 1 && file[o] >= 1 && file[o] <= 64)
            ch = file[o];
          else if (ctype == 2 && csize >= 4) {
            uint32_t r = ld32(file + o);
            if (r >= 1000 && r <= 384000) rate = r;
          }
          o += csize;
        }
        if (ch == 0 || data % ((size_t)ch * 2u) != 0) ch = 1;
      }
      Region r;
      r.off = data_off;
      r.len = data;
      r.channels = ch;
      r.rate = rate;
      r.bps = 2;
      r.hdr_size = 0;
      r.kind = kSlotRaw;
      if (wavpack_pcm(file + data_off, data, ch, rate, 2, r.coded)) {
        r.kind = kSlotWv;
        regs.push_back(std::move(r));
      }
    }
  }
}

static bool build_payload(const uint8_t* file, size_t len, const std::vector<Region>& regs,
                          std::vector<uint8_t>& pay) {
  std::vector<uint8_t> cover(len, 0);
  for (size_t i = 0; i < regs.size(); i++) {
    if (regs[i].off + regs[i].len > len) return false;
    memset(cover.data() + regs[i].off, 1, (size_t)regs[i].len);
  }
  pay.clear();
  append32(pay, (uint32_t)len);
  append32(pay, (uint32_t)regs.size());
  size_t span_at = pay.size();
  append32(pay, 0);
  uint32_t nspan = 0;
  size_t i = 0;
  while (i < len) {
    if (cover[i]) {
      i++;
      continue;
    }
    size_t j = i + 1;
    while (j < len && !cover[j]) j++;
    append32(pay, (uint32_t)i);
    append32(pay, (uint32_t)(j - i));
    pay.insert(pay.end(), file + i, file + j);
    nspan++;
    i = j;
  }
  st32(pay.data() + span_at, nspan);
  for (size_t r = 0; r < regs.size(); r++) {
    const Region& g = regs[r];
    append64(pay, g.off);
    append64(pay, g.len);
    pay.push_back(g.kind);
    pay.push_back(g.bps);
    pay.push_back(g.hdr_size);
    pay.push_back(0);
    append32(pay, g.channels);
    append32(pay, g.rate);
    append32(pay, (uint32_t)g.pkt_size.size());
    for (size_t k = 0; k < g.pkt_size.size(); k++) {
      uint8_t b[2] = {(uint8_t)g.pkt_size[k], (uint8_t)(g.pkt_size[k] >> 8)};
      pay.insert(pay.end(), b, b + 2);
      append32(pay, g.granule[k]);
    }
    append32(pay, (uint32_t)g.coded.size());
    pay.insert(pay.end(), g.coded.begin(), g.coded.end());
  }
  return pay.size() < len;
}

static bool rebuild(const uint8_t* pay, size_t pay_len, std::vector<uint8_t>& out) {
  if (pay_len < 12) return false;
  size_t pos = 0;
  uint32_t orig = ld32(pay + pos);
  pos += 4;
  uint32_t nreg = ld32(pay + pos);
  pos += 4;
  uint32_t nspan = ld32(pay + pos);
  pos += 4;
  if (orig == 0 || orig > kMaxFile) return false;
  out.assign(orig, 0);
  std::vector<uint8_t> got(orig, 0);
  for (uint32_t s = 0; s < nspan; s++) {
    if (pos + 8 > pay_len) return false;
    uint32_t off = ld32(pay + pos);
    uint32_t ln = ld32(pay + pos + 4);
    pos += 8;
    if (ln > pay_len - pos || (uint64_t)off + ln > orig) return false;
    memcpy(out.data() + off, pay + pos, ln);
    memset(got.data() + off, 1, ln);
    pos += ln;
  }
  for (uint32_t r = 0; r < nreg; r++) {
    if (pos + 28 > pay_len) return false;
    uint64_t off = (uint64_t)ld32(pay + pos) | ((uint64_t)ld32(pay + pos + 4) << 32);
    uint64_t ln = (uint64_t)ld32(pay + pos + 8) | ((uint64_t)ld32(pay + pos + 12) << 32);
    uint8_t kind = pay[pos + 16];
    uint8_t bps = pay[pos + 17];
    uint8_t hdr = pay[pos + 18];
    uint32_t ch = ld32(pay + pos + 20);
    uint32_t rate = ld32(pay + pos + 24);
    pos += 28;
    if (pos + 4 > pay_len) return false;
    uint32_t np = ld32(pay + pos);
    pos += 4;
    if (np > (pay_len - pos) / 6u) return false;
    std::vector<uint16_t> psz(np);
    std::vector<uint32_t> gran(np);
    for (uint32_t k = 0; k < np; k++) {
      psz[k] = ld16(pay + pos);
      gran[k] = ld32(pay + pos + 2);
      pos += 6;
    }
    if (pos + 4 > pay_len) return false;
    uint32_t coded_len = ld32(pay + pos);
    pos += 4;
    if (coded_len > pay_len - pos || ln > orig || off > orig - ln) return false;
    const uint8_t* coded = pay + pos;
    pos += coded_len;
    std::vector<uint8_t> body;
    if (kind == kSlotWv) {
      if (ch == 0 || ch > 65535u || bps < 1 || bps > 4) return false;
      uint64_t frame = (uint64_t)ch * bps;
      if (ln % frame != 0) return false;
      uint64_t frames64 = ln / frame;
      if (frames64 > 0xffffffffu) return false;
      if (!unwavpack(coded, coded_len, (uint16_t)ch, bps, (uint32_t)frames64, body) ||
          body.size() != ln)
        return false;
    } else if (kind == kSlotVorbis) {
      if (coded_len < 1) return false;
      int mod = coded[0];
      size_t cpos = 1;
      int mode_bits = 0, mode_count = 0;
      uint8_t mode_flag[64];
      memset(mode_flag, 0, sizeof(mode_flag));
      if (mod == 1) {
        if (cpos + 2 > coded_len) return false;
        mode_bits = coded[cpos++];
        mode_count = coded[cpos++];
        if (mode_count < 1 || mode_count > 64 || cpos + (size_t)mode_count > coded_len)
          return false;
        memcpy(mode_flag, coded + cpos, (size_t)mode_count);
        cpos += (size_t)mode_count;
      } else if (mod != 0)
        return false;
      std::vector<uint8_t> ogg;
      if (!balrogg_unpack(coded + cpos, coded_len - (uint32_t)cpos, ogg)) return false;
      std::vector<std::vector<uint8_t> > pkts;
      if (!ogg_packets(ogg.data(), ogg.size(), pkts) || pkts.size() != np)
        return false;
      for (uint32_t k = 0; k < np; k++) {
        std::vector<uint8_t> payload;
        if (mod) {
          if (!restore_mod(pkts[k].data(), pkts[k].size(), mode_bits, mode_flag,
                           mode_count, psz[k], payload))
            return false;
        } else {
          if (pkts[k].size() != psz[k]) return false;
          payload = pkts[k];
        }
        if (hdr == 2) {
          body.push_back((uint8_t)psz[k]);
          body.push_back((uint8_t)(psz[k] >> 8));
        } else if (hdr == 6) {
          body.push_back((uint8_t)psz[k]);
          body.push_back((uint8_t)(psz[k] >> 8));
          append32(body, gran[k]);
        } else
          return false;
        body.insert(body.end(), payload.begin(), payload.end());
      }
      (void)rate;
      if (body.size() != ln) return false;
    } else if (kind == kSlotOpus) {
      std::vector<uint8_t> ogg;
      if (!balrogg_unpack(coded, coded_len, ogg)) return false;
      if (hdr == 1) {
        body.swap(ogg);
      } else if (hdr == 0) {
        std::vector<std::vector<uint8_t> > pkts;
        if (!ogg_packets_skip(ogg.data(), ogg.size(), 2, pkts) || pkts.empty())
          return false;
        body.reserve((size_t)ln);
        for (size_t k = 0; k < pkts.size(); k++)
          body.insert(body.end(), pkts[k].begin(), pkts[k].end());
      } else
        return false;
      if (body.size() != ln) return false;
    } else
      return false;
    memcpy(out.data() + off, body.data(), (size_t)ln);
    memset(got.data() + off, 1, (size_t)ln);
  }
  for (uint32_t i = 0; i < orig; i++)
    if (!got[i]) return false;
  return true;
}

static bool encode_one(const uint8_t* file, size_t len, const Opts& opts,
                       std::vector<uint8_t>& pay, std::vector<uint8_t>& check) {
  std::vector<Region> regs;
  collect_ranges(file, len, opts, regs);
  if (regs.empty()) return false;
  if (!build_payload(file, len, regs, pay)) return false;
  if (opts.verify) {
    if (!rebuild(pay.data(), pay.size(), check) || check.size() != len ||
        memcmp(check.data(), file, len) != 0)
      return false;
  }
  return true;
}

/* AKPK: header_size covers the fields after magic+header_size, plus the LUT.
 * File offsets of entries are start_block * max(block_size, 1). */
static bool akpk_span(const uint8_t* p, size_t n, size_t* need, bool* complete) {
  *complete = false;
  if (n < 4 || memcmp(p, "AKPK", 4) != 0) return false;
  if (n < 24) {
    *need = 24;
    return true;
  }
  uint32_t header = ld32(p + 4);
  uint32_t lang = ld32(p + 12);
  uint32_t banks = ld32(p + 16);
  uint32_t streams = ld32(p + 20);
  if (header < 16 || (uint64_t)header > kMaxFile) return false;
  uint64_t tables = (uint64_t)lang + banks + streams;
  bool has_ext = false;
  uint32_t ext_sz = 0;
  size_t base = 24;
  if (header != tables + 16) {
    if (n < 28) {
      *need = 28;
      return true;
    }
    ext_sz = ld32(p + 24);
    if ((uint64_t)ext_sz > kMaxFile || header != tables + ext_sz + 20) return false;
    has_ext = true;
    base = 28;
  }
  uint64_t abs_header = 8ull + header;
  if (abs_header > kMaxFile) return false;
  if (n < abs_header) {
    *need = (size_t)abs_header;
    return true;
  }
  size_t end = (size_t)abs_header;
  auto walk = [&](size_t off, uint32_t table, int wide) -> bool {
    if (!table) return true;
    if (table < 4u || off > n || (uint64_t)table > n - off) return false;
    uint32_t count = ld32(p + off);
    uint64_t es = wide ? 24u : 20u;
    if ((uint64_t)count * es + 4u > table) return false;
    size_t e = off + 4;
    for (uint32_t i = 0; i < count; i++) {
      size_t b = e + (wide ? 8u : 4u);
      uint32_t block = ld32(p + b);
      uint32_t sz = ld32(p + b + 4);
      uint32_t start = ld32(p + b + 8);
      uint64_t mul = block ? (uint64_t)block : 1u;
      if (start && mul > UINT64_MAX / start) return false;
      uint64_t offb = (uint64_t)start * mul;
      if (offb > kMaxFile || (uint64_t)sz > (uint64_t)kMaxFile - offb) return false;
      size_t tail = (size_t)(offb + sz);
      if (tail > end) end = tail;
      e += (size_t)es;
    }
    return true;
  };
  size_t cur = base;
  if ((uint64_t)lang > n - cur) return false;
  cur += lang;
  if (!walk(cur, banks, 0)) return false;
  if ((uint64_t)banks > n - cur) return false;
  cur += banks;
  if (!walk(cur, streams, 0)) return false;
  if ((uint64_t)streams > n - cur) return false;
  cur += streams;
  if (has_ext && !walk(cur, ext_sz, 1)) return false;
  *need = end;
  *complete = true;
  return true;
}

static bool interesting(const uint8_t* p, size_t n) {
  if (n >= 4 && (memcmp(p, "BKHD", 4) == 0 || memcmp(p, "AKPK", 4) == 0 ||
                 memcmp(p, "FSB5", 4) == 0))
    return true;
  if (n >= 12 && (memcmp(p, "RIFF", 4) == 0 || memcmp(p, "RIFX", 4) == 0) &&
      memcmp(p + 8, "WAVE", 4) == 0)
    return true;
  return false;
}

static int do_compress(CLS_CALLBACK cb, void* inst, const Opts& opts) {
  uint8_t sh[12];
  memcpy(sh, kMagic, 4);
  sh[4] = kVer;
  sh[5] = sh[6] = sh[7] = 0;
  st32(sh + 8, crc32(0, sh, 8));
  int rc = cls_write(cb, inst, sh, sizeof(sh));
  if (rc != CLS_OK) return rc;
  std::vector<uint8_t> buf, pay, check;
  bool eof = false;
  uint64_t total = 0;
  uint32_t scrc = 0;
  while (!eof && buf.size() < opts.chunk) {
    size_t old = buf.size();
    buf.resize(old + 256 * 1024);
    int got = cb(inst, CLS_PARTIAL_READ, buf.data() + old, 256 * 1024);
    if (got < 0) return got;
    buf.resize(old + (size_t)(got > 0 ? got : 0));
    if (got == 0) eof = true;
  }
  while (!buf.empty() || !eof) {
    size_t pos = 0, raw = 0;
    bool more = false;
    while (pos < buf.size()) {
      if (!interesting(buf.data() + pos, buf.size() - pos)) {
        pos++;
        continue;
      }
      size_t avail = buf.size() - pos;
      bool known_end = false;
      size_t need = 0;
      if (avail >= 8 && memcmp(buf.data() + pos, "RIFF", 4) == 0) {
        need = 8ull + ld32(buf.data() + pos + 4);
        known_end = true;
      } else if (avail >= 8 && memcmp(buf.data() + pos, "RIFX", 4) == 0) {
        uint32_t sz = ld32(buf.data() + pos + 4);
        sz = (sz >> 24) | ((sz >> 8) & 0xFF00) | ((sz << 8) & 0xFF0000) | (sz << 24);
        need = 8ull + sz;
        known_end = true;
      } else if (avail >= 8 && memcmp(buf.data() + pos, "BKHD", 4) == 0) {
        size_t o = 0;
        known_end = true;
        while (o + 8 <= avail) {
          uint32_t clen = ld32(buf.data() + pos + o + 4);
          if ((uint64_t)o + 8 + clen > avail) {
            need = o + 8ull + clen;
            break;
          }
          o += 8ull + clen;
          need = o;
        }
        if (o + 8 > avail) need = avail + 8;
      } else if (avail >= 4 && memcmp(buf.data() + pos, "AKPK", 4) == 0) {
        size_t ak_need = 0;
        bool ak_done = false;
        if (akpk_span(buf.data() + pos, avail, &ak_need, &ak_done)) {
          need = ak_need;
          known_end = true;
          (void)ak_done;
        }
      } else if (avail >= 8 && memcmp(buf.data() + pos, "FSB5", 4) == 0 &&
                 avail >= 24) {
        need = 60ull + ld32(buf.data() + pos + 12) + ld32(buf.data() + pos + 16) +
               ld32(buf.data() + pos + 20);
        known_end = true;
      }
      if (known_end && need > avail && need <= kMaxFile && !eof) {
        more = true;
        break;
      }
      size_t span = known_end && need <= avail ? need : avail;
      if (encode_one(buf.data() + pos, span, opts, pay, check)) {
        if (pos > raw) {
          uint32_t c = crc32(0, buf.data() + raw, pos - raw);
          rc = emit_rec(cb, inst, kRaw, (uint32_t)(pos - raw), buf.data() + raw,
                        (uint32_t)(pos - raw), c, c);
          if (rc != CLS_OK) return rc;
          total += pos - raw;
          scrc = crc32(scrc, buf.data() + raw, pos - raw);
        }
        uint32_t rc_raw = crc32(0, buf.data() + pos, span);
        uint32_t rc_pay = crc32(0, pay.data(), pay.size());
        rc = emit_rec(cb, inst, kBank, (uint32_t)span, pay.data(), (uint32_t)pay.size(),
                      rc_raw, rc_pay);
        if (rc != CLS_OK) return rc;
        total += span;
        scrc = crc32(scrc, buf.data() + pos, span);
        pos += span;
        raw = pos;
        continue;
      }
      pos++;
    }
    if (more) {
      if (raw) buf.erase(buf.begin(), buf.begin() + (std::ptrdiff_t)raw);
      size_t old = buf.size();
      buf.resize(old + 256 * 1024);
      int got = cb(inst, CLS_PARTIAL_READ, buf.data() + old, 256 * 1024);
      if (got < 0) return got;
      buf.resize(old + (size_t)(got > 0 ? got : 0));
      if (got == 0) eof = true;
      continue;
    }
    if (!eof) {
      size_t keep = buf.size() < 16 ? buf.size() : 16;
      size_t emit = buf.size() - keep;
      if (emit > raw) {
        uint32_t c = crc32(0, buf.data() + raw, emit - raw);
        rc = emit_rec(cb, inst, kRaw, (uint32_t)(emit - raw), buf.data() + raw,
                      (uint32_t)(emit - raw), c, c);
        if (rc != CLS_OK) return rc;
        total += emit - raw;
        scrc = crc32(scrc, buf.data() + raw, emit - raw);
        raw = emit;
      }
      if (raw) buf.erase(buf.begin(), buf.begin() + (std::ptrdiff_t)raw);
      size_t old = buf.size();
      buf.resize(old + 256 * 1024);
      int got = cb(inst, CLS_PARTIAL_READ, buf.data() + old, 256 * 1024);
      if (got < 0) return got;
      buf.resize(old + (size_t)(got > 0 ? got : 0));
      if (got == 0) eof = true;
      continue;
    }
    if (buf.size() > raw) {
      uint32_t c = crc32(0, buf.data() + raw, buf.size() - raw);
      rc = emit_rec(cb, inst, kRaw, (uint32_t)(buf.size() - raw), buf.data() + raw,
                    (uint32_t)(buf.size() - raw), c, c);
      if (rc != CLS_OK) return rc;
      total += buf.size() - raw;
      scrc = crc32(scrc, buf.data() + raw, buf.size() - raw);
    }
    break;
  }
  return emit_rec(cb, inst, kEnd, (uint32_t)total, NULL, (uint32_t)(total >> 32), scrc, 0);
}

static int do_decompress(CLS_CALLBACK cb, void* inst) {
  uint8_t sh[12];
  int n = cls_read(cb, inst, sh, 12);
  if (n < 0) return n;
  if (n != 12 || memcmp(sh, kMagic, 4) || sh[4] != kVer || sh[5] || sh[6] || sh[7] ||
      ld32(sh + 8) != crc32(0, sh, 8))
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  uint64_t total = 0;
  uint32_t scrc = 0;
  for (;;) {
    uint8_t h[kRec];
    n = cls_read(cb, inst, h, kRec);
    if (n < 0) return n;
    if (n != (int)kRec || h[1] || h[2] || h[3]) return CLS_ERROR_BAD_COMPRESSED_DATA;
    uint8_t kind = h[0];
    uint32_t raw_len = ld32(h + 4), pay_len = ld32(h + 8);
    uint32_t raw_crc = ld32(h + 12), pay_crc = ld32(h + 16);
    if (kind == kEnd) {
      uint64_t expect = (uint64_t)raw_len | ((uint64_t)pay_len << 32);
      if (expect != total || raw_crc != scrc || pay_crc != 0)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      uint8_t extra = 0;
      int er = cb(inst, CLS_PARTIAL_READ, &extra, 1);
      if (er < 0) return er;
      if (er != 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
      return CLS_OK;
    }
    if (raw_len > kMaxFile || pay_len > kMaxFile) return CLS_ERROR_BAD_COMPRESSED_DATA;
    std::vector<uint8_t> pay;
    if (pay_len) {
      pay.resize(pay_len);
      n = cls_read(cb, inst, pay.data(), pay_len);
      if (n < 0) return n;
      if (n != (int)pay_len || crc32(0, pay.data(), pay_len) != pay_crc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    } else if (pay_crc != 0) {
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    std::vector<uint8_t> out;
    if (kind == kRaw) {
      if (pay_len != raw_len || raw_crc != pay_crc) return CLS_ERROR_BAD_COMPRESSED_DATA;
      out.swap(pay);
    } else if (kind == kBank) {
      if (!rebuild(pay.data(), pay.size(), out) || out.size() != raw_len)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    } else
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (crc32(0, out.data(), out.size()) != raw_crc) return CLS_ERROR_BAD_COMPRESSED_DATA;
    int wr = cls_write(cb, inst, out.data(), out.size());
    if (wr != CLS_OK) return wr;
    scrc = crc32(scrc, out.data(), out.size());
    total += out.size();
  }
}

static int parse_opts(const char* s, Opts* o) {
  o->chunk = kChunkDef;
  o->pcm = 1;
  o->vorbis = 1;
  o->opus = 1;
  o->verify = 1;
  if (!s || !*s) return CLS_OK;
  std::string str(s);
  size_t p = 0;
  while (p < str.size()) {
    size_t c = str.find(':', p);
    if (c == std::string::npos) c = str.size();
    std::string t = str.substr(p, c - p);
    p = c + 1;
    if (t.empty()) continue;
    size_t eq = t.find('=');
    if (eq == std::string::npos) return CLS_ERROR_INVALID_COMPRESSOR;
    std::string k = t.substr(0, eq), v = t.substr(eq + 1);
    if (k == "b") {
      const char* s = v.c_str();
      if (!s[0] || !isdigit((unsigned char)s[0])) return CLS_ERROR_INVALID_COMPRESSOR;
      uint64_t n = 0;
      const char* p = s;
      while (isdigit((unsigned char)*p)) {
        uint64_t d = (uint64_t)(*p - '0');
        if (n > (UINT64_MAX - d) / 10u) return CLS_ERROR_INVALID_COMPRESSOR;
        n = n * 10u + d;
        p++;
      }
      uint64_t mult = 1;
      if (*p) {
        if (p[1] != 0) return CLS_ERROR_INVALID_COMPRESSOR;
        if (*p == 'k' || *p == 'K')
          mult = 1024u;
        else if (*p == 'm' || *p == 'M')
          mult = 1024u * 1024u;
        else
          return CLS_ERROR_INVALID_COMPRESSOR;
      }
      if (n > UINT64_MAX / mult) return CLS_ERROR_INVALID_COMPRESSOR;
      n *= mult;
      if (n < kChunkMin || n > kChunkMax) return CLS_ERROR_INVALID_COMPRESSOR;
      o->chunk = (uint32_t)n;
    } else if (k == "pcm" || k == "vorbis" || k == "opus" || k == "verify") {
      if (v != "0" && v != "1") return CLS_ERROR_INVALID_COMPRESSOR;
      int b = v == "1";
      if (k == "pcm") o->pcm = b;
      else if (k == "vorbis") o->vorbis = b;
      else if (k == "opus") o->opus = b;
      else o->verify = b;
    } else
      return CLS_ERROR_INVALID_COMPRESSOR;
  }
  return CLS_OK;
}

static int do_probe(CLS_CALLBACK cb, void* inst) {
  uint8_t b[128];
  int n = cls_read(cb, inst, b, sizeof(b));
  if (n < 0) return n;
  if (n < 4) return 0;
  if (memcmp(b, "BKHD", 4) == 0 || memcmp(b, "AKPK", 4) == 0) return 100;
  if (n >= 28 && memcmp(b, "FSB5", 4) == 0 && ld32(b + 4) == 1 && ld32(b + 24) == 2)
    return 100;
  if (n >= 22 && (memcmp(b, "RIFF", 4) == 0 || memcmp(b, "RIFX", 4) == 0) &&
      memcmp(b + 8, "WAVE", 4) == 0 && memcmp(b + 12, "fmt ", 4) == 0) {
    int be = memcmp(b, "RIFX", 4) == 0;
    uint16_t tag = be ? (uint16_t)((b[20] << 8) | b[21]) : ld16(b + 20);
    if (tag == 0xFFFF || tag == 0x3040 || tag == 0x3041) return 100;
  }
  return 0;
}

}  // namespace

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void* instance) {
  if (!callback) return CLS_ERROR_GENERAL;
  try {
    switch (op) {
    case CLS_INIT:
      callback(instance, CLS_ID, (void*)"wwise.freearc-c", 0);
      callback(instance, CLS_VERSION, (void*)"1.0.0", 0);
      (void)callback(instance, CLS_DESC, (void *)"Lossless Wwise .wem Vorbis/Opus transcoder", 0);
      (void)callback(instance, CLS_HELP, (void *)"Usage: -mwwise[:verify=0|1][:b=size]", 0);
      callback(instance, CLS_THREAD_SAFE, NULL, 0);
      callback(instance, CLS_STREAM_MODE, NULL,
               CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC);
      return CLS_OK;
    case CLS_DONE:
    case CLS_FLUSH:
      return CLS_OK;
    case CLS_PROBE:
      return do_probe(callback, instance);
    case CLS_PREPARE_METHOD: {
      char raw[CLS_MAX_PARAMSTR_SIZE];
      memset(raw, 0, sizeof(raw));
      int rc = callback(instance, CLS_GET_PARAMSTR, raw, sizeof(raw));
      if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
      Opts o;
      rc = parse_opts(raw, &o);
      if (rc != CLS_OK) return rc;
      auto set = [&](int what, uint64_t val) -> int {
        int m = val > (uint64_t)INT_MAX ? INT_MAX : (int)val;
        int r = callback(instance, what, NULL, m);
        if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED) return r;
        return CLS_OK;
      };
      rc = set(CLS_BLOCK, o.chunk);
      if (rc != CLS_OK) return rc;
      rc = set(CLS_MEMORY, (uint64_t)o.chunk + kMaxFile);
      if (rc != CLS_OK) return rc;
      rc = set(CLS_DECOMPRESSION_MEMORY, (uint64_t)kMaxFile * 3u + (64ull << 20));
      if (rc != CLS_OK) return rc;
      rc = set(CLS_EXPAND_DATA, 1);
      if (rc != CLS_OK) return rc;
      return CLS_OK;
    }
    case CLS_COMPRESS: {
      char raw[CLS_MAX_PARAMSTR_SIZE];
      memset(raw, 0, sizeof(raw));
      int rc = callback(instance, CLS_GET_PARAMSTR, raw, sizeof(raw));
      if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
      Opts o;
      rc = parse_opts(raw, &o);
      if (rc != CLS_OK) return rc;
      return do_compress(callback, instance, o);
    }
    case CLS_DECOMPRESS:
      return do_decompress(callback, instance);
    default:
      return CLS_ERROR_NOT_IMPLEMENTED;
    }
  } catch (const std::bad_alloc&) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    return CLS_ERROR_GENERAL;
  }
}
