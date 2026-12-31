/*
 * cls-pcap.c - Pure C99 CLS v0.10 bit-exact PCAP / PCAPNG precompressor.
 *
 * Scans a solid byte stream for Classic PCAP (LE/BE, us/ns) and PCAPNG
 * (LE/BE sections, SHB/IDB/EPB/SPB) captures, separates packet metadata
 * into columns (timestamps as exact 64-bit delta-of-delta, lengths), splits
 * each packet into its L2/L3/L4 header and payload, groups equal-length
 * headers and payloads, and optionally transposes small very regular
 * groups into byte planes. Everything else (non-capture bytes, unknown or
 * malformed PCAPNG blocks, trailing bytes, TLV options, padding bytes) is
 * copied verbatim. The result is wrapped in a PCPP v1 container with one
 * IEEE CRC-32 per transformed chunk.
 *
 * Thread-safe: CLS_THREAD_SAFE = 1, no mutable globals.
 */

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define PCPP_HDR0 'P'
#define PCPP_HDR1 'C'
#define PCPP_HDR2 'P'
#define PCPP_HDR3 'P'
#define PCPP_VERSION 1u

#define REC_LITERAL 0x00u
#define REC_PCAP    0x01u
#define REC_PCAPNG  0x02u
#define REC_EOF     0xFFu

#define FLAG_HAS_HDR   0x01u
#define FLAG_BIG_ENDIAN 0x02u
#define FLAG_PLAIN      0x04u

#define MODE_SPLIT 0
#define MODE_PLAIN 1

#define PCAP_MIN_BLK   (256u * 1024u)
#define PCAP_MAX_BLK   (128u * 1024u * 1024u)
#define PCAP_DEF_BLK   (16u * 1024u * 1024u)
#define PCAP_MIN_MIN   64u
#define PCAP_MAX_MIN   (1024u * 1024u)
#define PCAP_DEF_MIN   256u

#define PCAP_MAX_SNAP  (16u * 1024u * 1024u)
#define PCAP_MAX_PKT   (1024u * 1024u)
#define PCAP_MAX_LIT   (4u * 1024u * 1024u)
#define PCAP_REC_RAW_MAX (128ull * 1024ull * 1024ull + 4096ull)
#define PCAP_MAX_REC_PKTS (256u * 1024u)

/* Group transposition is used only for small, very regular groups. */
#define TR_MIN_COUNT 128u
#define TR_MAX_LEN   24u

typedef struct PcapOpts {
  uint32_t blk_size;
  uint32_t min_bytes;
  int mode;
  int allow_pcap;
  int allow_pcapng;
  int transpose;
} PcapOpts;

static const uint32_t PCPP_CRC_TABLE[256] = {
    0x00000000U, 0x77073096U, 0xEE0E612CU, 0x990951BAU, 0x076DC419U, 0x706AF48FU, 0xE963A535U, 0x9E6495A3U,
    0x0EDB8832U, 0x79DCB8A4U, 0xE0D5E91EU, 0x97D2D988U, 0x09B64C2BU, 0x7EB17CBDU, 0xE7B82D07U, 0x90BF1D91U,
    0x1DB71064U, 0x6AB020F2U, 0xF3B97148U, 0x84BE41DEU, 0x1ADAD47DU, 0x6DDDE4EBU, 0xF4D4B551U, 0x83D385C7U,
    0x136C9856U, 0x646BA8C0U, 0xFD62F97AU, 0x8A65C9ECU, 0x14015C4FU, 0x63066CD9U, 0xFA0F3D63U, 0x8D080DF5U,
    0x3B6E20C8U, 0x4C69105EU, 0xD56041E4U, 0xA2677172U, 0x3C03E4D1U, 0x4B04D447U, 0xD20D85FDU, 0xA50AB56BU,
    0x35B5A8FAU, 0x42B2986CU, 0xDBBBC9D6U, 0xACBCF940U, 0x32D86CE3U, 0x45DF5C75U, 0xDCD60DCFU, 0xABD13D59U,
    0x26D930ACU, 0x51DE003AU, 0xC8D75180U, 0xBFD06116U, 0x21B4F4B5U, 0x56B3C423U, 0xCFBA9599U, 0xB8BDA50FU,
    0x2802B89EU, 0x5F058808U, 0xC60CD9B2U, 0xB10BE924U, 0x2F6F7C87U, 0x58684C11U, 0xC1611DABU, 0xB6662D3DU,
    0x76DC4190U, 0x01DB7106U, 0x98D220BCU, 0xEFD5102AU, 0x71B18589U, 0x06B6B51FU, 0x9FBFE4A5U, 0xE8B8D433U,
    0x7807C9A2U, 0x0F00F934U, 0x9609A88EU, 0xE10E9818U, 0x7F6A0DBBU, 0x086D3D2DU, 0x91646C97U, 0xE6635C01U,
    0x6B6B51F4U, 0x1C6C6162U, 0x856530D8U, 0xF262004EU, 0x6C0695EDU, 0x1B01A57BU, 0x8208F4C1U, 0xF50FC457U,
    0x65B0D9C6U, 0x12B7E950U, 0x8BBEB8EAU, 0xFCB9887CU, 0x62DD1DDFU, 0x15DA2D49U, 0x8CD37CF3U, 0xFBD44C65U,
    0x4DB26158U, 0x3AB551CEU, 0xA3BC0074U, 0xD4BB30E2U, 0x4ADFA541U, 0x3DD895D7U, 0xA4D1C46DU, 0xD3D6F4FBU,
    0x4369E96AU, 0x346ED9FCU, 0xAD678846U, 0xDA60B8D0U, 0x44042D73U, 0x33031DE5U, 0xAA0A4C5FU, 0xDD0D7CC9U,
    0x5005713CU, 0x270241AAU, 0xBE0B1010U, 0xC90C2086U, 0x5768B525U, 0x206F85B3U, 0xB966D409U, 0xCE61E49FU,
    0x5EDEF90EU, 0x29D9C998U, 0xB0D09822U, 0xC7D7A8B4U, 0x59B33D17U, 0x2EB40D81U, 0xB7BD5C3BU, 0xC0BA6CADU,
    0xEDB88320U, 0x9ABFB3B6U, 0x03B6E20CU, 0x74B1D29AU, 0xEAD54739U, 0x9DD277AFU, 0x04DB2615U, 0x73DC1683U,
    0xE3630B12U, 0x94643B84U, 0x0D6D6A3EU, 0x7A6A5AA8U, 0xE40ECF0BU, 0x9309FF9DU, 0x0A00AE27U, 0x7D079EB1U,
    0xF00F9344U, 0x8708A3D2U, 0x1E01F268U, 0x6906C2FEU, 0xF762575DU, 0x806567CBU, 0x196C3671U, 0x6E6B06E7U,
    0xFED41B76U, 0x89D32BE0U, 0x10DA7A5AU, 0x67DD4ACCU, 0xF9B9DF6FU, 0x8EBEEFF9U, 0x17B7BE43U, 0x60B08ED5U,
    0xD6D6A3E8U, 0xA1D1937EU, 0x38D8C2C4U, 0x4FDFF252U, 0xD1BB67F1U, 0xA6BC5767U, 0x3FB506DDU, 0x48B2364BU,
    0xD80D2BDAU, 0xAF0A1B4CU, 0x36034AF6U, 0x41047A60U, 0xDF60EFC3U, 0xA867DF55U, 0x316E8EEFU, 0x4669BE79U,
    0xCB61B38CU, 0xBC66831AU, 0x256FD2A0U, 0x5268E236U, 0xCC0C7795U, 0xBB0B4703U, 0x220216B9U, 0x5505262FU,
    0xC5BA3BBEU, 0xB2BD0B28U, 0x2BB45A92U, 0x5CB36A04U, 0xC2D7FFA7U, 0xB5D0CF31U, 0x2CD99E8BU, 0x5BDEAE1DU,
    0x9B64C2B0U, 0xEC63F226U, 0x756AA39CU, 0x026D930AU, 0x9C0906A9U, 0xEB0E363FU, 0x72076785U, 0x05005713U,
    0x95BF4A82U, 0xE2B87A14U, 0x7BB12BAEU, 0x0CB61B38U, 0x92D28E9BU, 0xE5D5BE0DU, 0x7CDCEFB7U, 0x0BDBDF21U,
    0x86D3D2D4U, 0xF1D4E242U, 0x68DDB3F8U, 0x1FDA836EU, 0x81BE16CDU, 0xF6B9265BU, 0x6FB077E1U, 0x18B74777U,
    0x88085AE6U, 0xFF0F6A70U, 0x66063BCAU, 0x11010B5CU, 0x8F659EFFU, 0xF862AE69U, 0x616BFFD3U, 0x166CCF45U,
    0xA00AE278U, 0xD70DD2EEU, 0x4E048354U, 0x3903B3C2U, 0xA7672661U, 0xD06016F7U, 0x4969474DU, 0x3E6E77DBU,
    0xAED16A4AU, 0xD9D65ADCU, 0x40DF0B66U, 0x37D83BF0U, 0xA9BCAE53U, 0xDEBB9EC5U, 0x47B2CF7FU, 0x30B5FFE9U,
    0xBDBDF21CU, 0xCABAC28AU, 0x53B39330U, 0x24B4A3A6U, 0xBAD03605U, 0xCDD70693U, 0x54DE5729U, 0x23D967BFU,
    0xB3667A2EU, 0xC4614AB8U, 0x5D681B02U, 0x2A6F2B94U, 0xB40BBE37U, 0xC30C8EA1U, 0x5A05DF1BU, 0x2D02EF8DU};

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

static uint32_t rd32le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static void wr32le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static uint16_t rd16(const uint8_t *p, int be) {
  if (be)
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32e(const uint8_t *p, int be) {
  if (be)
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
  return rd32le(p);
}

static void wr32e(uint8_t *p, uint32_t v, int be) {
  if (be) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
  } else {
    wr32le(p, v);
  }
}

static uint64_t rd64le(const uint8_t *p) {
  return (uint64_t)rd32le(p) | ((uint64_t)rd32le(p + 4) << 32);
}

static void wr64le(uint8_t *p, uint64_t v) {
  wr32le(p, (uint32_t)v);
  wr32le(p + 4, (uint32_t)(v >> 32));
}

static uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
  size_t i;
  for (i = 0; i < len; i++)
    crc = PCPP_CRC_TABLE[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
  return crc;
}

static uint32_t crc32_ieee(const uint8_t *data, size_t len) {
  return crc32_update(0xFFFFFFFFu, data, len) ^ 0xFFFFFFFFu;
}

static uint64_t zz_enc(uint64_t v) {
  return (v << 1) ^ (0ull - (v >> 63));
}

static uint64_t zz_dec(uint64_t v) {
  return (v >> 1) ^ (0ull - (v & 1ull));
}

static int64_t u64_to_i64(uint64_t v) {
  if (v & (1ull << 63))
    return -(int64_t)(~v) - 1;
  return (int64_t)v;
}

static int cmp_u64(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a;
  uint64_t y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}

static uint32_t pad4_len(uint32_t n) {
  return (n + 3u) & ~3u;
}

/* ------------------------------------------------------------------------- */
/* Parameters                                                                */
/* ------------------------------------------------------------------------- */

static int parse_size_u32(const char *s, uint32_t lo, uint32_t hi,
                          uint32_t *out, int bare_small_is_mib) {
  char *end = NULL;
  unsigned long v;
  uint64_t bytes;
  if (!s || !isdigit((unsigned char)s[0]))
    return 0;
  errno = 0;
  v = strtoul(s, &end, 10);
  if (end == s || errno == ERANGE)
    return 0;
  bytes = (uint64_t)v;
  if (*end == 'k') {
    end++;
    if (*end == 'b')
      end++;
    if (*end != '\0' || bytes > (uint64_t)hi / 1024ull)
      return 0;
    bytes *= 1024ull;
  } else if (*end == 'm') {
    end++;
    if (*end == 'b')
      end++;
    if (*end != '\0' || bytes > (uint64_t)hi / (1024ull * 1024ull))
      return 0;
    bytes *= 1024ull * 1024ull;
  } else if (*end == 'b') {
    end++;
    if (*end != '\0')
      return 0;
  } else if (*end == '\0') {
    if (bare_small_is_mib && bytes <= 128ull)
      bytes *= 1024ull * 1024ull;
  } else {
    return 0;
  }
  if (bytes < (uint64_t)lo || bytes > (uint64_t)hi)
    return 0;
  *out = (uint32_t)bytes;
  return 1;
}

static int parse_opts(const char *param_str, PcapOpts *opts) {
  char copy[CLS_MAX_PARAMSTR_SIZE];
  size_t plen;
  char *p;

  opts->blk_size = PCAP_DEF_BLK;
  opts->min_bytes = PCAP_DEF_MIN;
  opts->mode = MODE_SPLIT;
  opts->allow_pcap = 1;
  opts->allow_pcapng = 1;
  opts->transpose = 1;

  if (!param_str || !param_str[0])
    return 1;
  plen = strlen(param_str);
  if (plen >= sizeof(copy))
    return 0;
  memcpy(copy, param_str, plen + 1);
  for (p = copy; *p; p++)
    *p = (char)tolower((unsigned char)*p);

  p = copy;
  while (*p) {
    char *tok;
    while (*p == ':' || *p == ' ' || *p == '\t' || *p == ',')
      p++;
    if (!*p)
      break;
    tok = p;
    while (*p && *p != ':' && *p != ' ' && *p != '\t' && *p != ',')
      p++;
    if (*p)
      *p++ = '\0';
    if (tok[0] == '-')
      tok++;
    if (tok[0] == '\0')
      continue;

    if (strcmp(tok, "split") == 0)
      opts->mode = MODE_SPLIT;
    else if (strcmp(tok, "plain") == 0)
      opts->mode = MODE_PLAIN;
    else if (strcmp(tok, "pcap") == 0)
      opts->allow_pcap = 1;
    else if (strcmp(tok, "nopcap") == 0)
      opts->allow_pcap = 0;
    else if (strcmp(tok, "pcapng") == 0)
      opts->allow_pcapng = 1;
    else if (strcmp(tok, "nopcapng") == 0)
      opts->allow_pcapng = 0;
    else if (strcmp(tok, "transpose") == 0)
      opts->transpose = 1;
    else if (strcmp(tok, "notranspose") == 0)
      opts->transpose = 0;
    else if (strncmp(tok, "b=", 2) == 0) {
      if (!parse_size_u32(tok + 2, PCAP_MIN_BLK, PCAP_MAX_BLK,
                          &opts->blk_size, 1))
        return 0;
    } else if (strncmp(tok, "min=", 4) == 0) {
      if (!parse_size_u32(tok + 4, PCAP_MIN_MIN, PCAP_MAX_MIN,
                          &opts->min_bytes, 0))
        return 0;
    } else {
      return 0;
    }
  }
  if (!opts->allow_pcap && !opts->allow_pcapng)
    return 0;
  return 1;
}

static int load_params(CLS_CALLBACK callback, void *instance, PcapOpts *opts) {
  char params[CLS_MAX_PARAMSTR_SIZE];
  int gr;
  memset(params, 0, sizeof(params));
  gr = callback(instance, CLS_GET_PARAMSTR, params, (int)sizeof(params));
  if (gr < 0 && gr != CLS_ERROR_NOT_IMPLEMENTED)
    return gr;
  params[sizeof(params) - 1] = '\0';
  if (!parse_opts(params, opts))
    return CLS_ERROR_INVALID_COMPRESSOR;
  return CLS_OK;
}

/* Single source of truth for the scan buffer and maximum record raw size. */
static uint64_t effective_buffer(const PcapOpts *opts) {
  uint64_t cap = opts->blk_size;
  uint64_t fit = (uint64_t)opts->min_bytes + PCAP_MAX_PKT + 4096ull;
  uint64_t tail = (uint64_t)PCAP_MAX_PKT + PCAP_MAX_REC_PKTS;
  if (fit > cap)
    cap = fit;
  if (tail > cap)
    cap = tail;
  if (cap > PCAP_MAX_BLK)
    cap = PCAP_MAX_BLK;
  if (cap > 0x7fffffffu)
    cap = 0x7fffffffu;
  return cap;
}

/* ------------------------------------------------------------------------- */
/* Buffered writer / reader                                                  */
/* ------------------------------------------------------------------------- */

typedef struct Writer {
  CLS_CALLBACK *cb;
  void *inst;
  uint8_t buf[65536];
  size_t len;
  int err;
} Writer;

static void w_flush(Writer *w) {
  size_t off = 0;
  if (w->err != CLS_OK)
    return;
  while (off < w->len) {
    size_t chunk = w->len - off;
    int r;
    if (chunk > (size_t)INT_MAX)
      chunk = (size_t)INT_MAX;
    r = w->cb(w->inst, CLS_FULL_WRITE, w->buf + off, (int)chunk);
    if (r < 0) {
      w->err = r;
      return;
    }
    if (r != (int)chunk) {
      w->err = CLS_ERROR_WRITE;
      return;
    }
    off += chunk;
  }
  w->len = 0;
}

static void w_put(Writer *w, const void *data, size_t len) {
  const uint8_t *p = (const uint8_t *)data;
  while (len > 0 && w->err == CLS_OK) {
    size_t room = sizeof(w->buf) - w->len;
    size_t take;
    if (room == 0) {
      w_flush(w);
      if (w->err != CLS_OK)
        return;
      room = sizeof(w->buf);
    }
    take = (len < room) ? len : room;
    memcpy(w->buf + w->len, p, take);
    w->len += take;
    p += take;
    len -= take;
  }
}

static void w_u8(Writer *w, uint8_t v) {
  w_put(w, &v, 1);
}

static void w_le32(Writer *w, uint32_t v) {
  uint8_t b[4];
  wr32le(b, v);
  w_put(w, b, 4);
}

static void w_varint(Writer *w, uint64_t v) {
  uint8_t b[10];
  size_t n = 0;
  while (v >= 0x80u) {
    b[n++] = (uint8_t)((v & 0x7fu) | 0x80u);
    v >>= 7;
  }
  b[n++] = (uint8_t)v;
  w_put(w, b, n);
}

static void w_zz(Writer *w, uint64_t v) {
  w_varint(w, zz_enc(v));
}

/* Timestamp column: first raw, then delta, then delta-of-delta. */
typedef struct TsColWriter {
  Writer *w;
  uint64_t prev_t;
  uint64_t prev_d;
  size_t count;
} TsColWriter;

static void ts_col_init(TsColWriter *tc, Writer *w) {
  tc->w = w;
  tc->prev_t = 0;
  tc->prev_d = 0;
  tc->count = 0;
}

static void ts_col_add(TsColWriter *tc, uint64_t t) {
  if (tc->count == 0) {
    uint8_t b[8];
    wr64le(b, t);
    w_put(tc->w, b, 8);
  } else {
    uint64_t d = t - tc->prev_t;
    if (tc->count == 1) {
      w_zz(tc->w, d);
      tc->prev_d = d;
    } else {
      w_zz(tc->w, d - tc->prev_d);
      tc->prev_d = d;
    }
  }
  tc->prev_t = t;
  tc->count++;
}

static void w_orig_diff(Writer *w, uint32_t cap, uint32_t orig) {
  int64_t diff = (int64_t)orig - (int64_t)cap;
  w_zz(w, (uint64_t)diff);
}

static int write_exact(CLS_CALLBACK callback, void *instance, const void *buf,
                       size_t len) {
  const uint8_t *p = (const uint8_t *)buf;
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    int r;
    if (chunk > (size_t)INT_MAX)
      chunk = (size_t)INT_MAX;
    r = callback(instance, CLS_FULL_WRITE, (void *)(p + off), (int)chunk);
    if (r < 0)
      return r;
    if (r != (int)chunk)
      return CLS_ERROR_WRITE;
    off += chunk;
  }
  return CLS_OK;
}

typedef struct BufReader {
  CLS_CALLBACK *cb;
  void *inst;
  uint8_t *buf;
  size_t cap;
  size_t start;
  size_t end;
  int eof;
} BufReader;

static size_t br_avail(const BufReader *r) {
  return r->end - r->start;
}

static uint8_t *br_data(BufReader *r) {
  return r->buf + r->start;
}

static void br_consume(BufReader *r, size_t n) {
  r->start += n;
}

static void br_compact(BufReader *r) {
  if (r->start > 0) {
    size_t rem = r->end - r->start;
    if (rem > 0)
      memmove(r->buf, r->buf + r->start, rem);
    r->end = rem;
    r->start = 0;
  }
}

static int br_fill(BufReader *r) {
  if (r->eof)
    return CLS_OK;
  while (r->end < r->cap) {
    size_t want = r->cap - r->end;
    int n;
    if (want > 1048576u)
      want = 1048576u;
    n = r->cb(r->inst, CLS_PARTIAL_READ, r->buf + r->end, (int)want);
    if (n < 0)
      return n;
    if (n == 0) {
      r->eof = 1;
      return CLS_OK;
    }
    r->end += (size_t)n;
  }
  return CLS_OK;
}

/* Make at least need bytes available from start, unless EOF or buffer full. */
static int br_need(BufReader *r, size_t need) {
  int rc;
  while (br_avail(r) < need && !r->eof && r->end < r->cap) {
    rc = br_fill(r);
    if (rc != CLS_OK)
      return rc;
  }
  return CLS_OK;
}

typedef struct Rd {
  CLS_CALLBACK *cb;
  void *inst;
  uint8_t buf[65536];
  size_t pos;
  size_t len;
} Rd;

static int rd_get(Rd *r, void *dst, size_t n) {
  uint8_t *out = (uint8_t *)dst;
  while (n > 0) {
    size_t take;
    if (r->pos == r->len) {
      int got = r->cb(r->inst, CLS_PARTIAL_READ, r->buf, (int)sizeof(r->buf));
      if (got < 0)
        return got;
      if (got == 0)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if ((size_t)got > sizeof(r->buf))
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      r->len = (size_t)got;
      r->pos = 0;
    }
    take = r->len - r->pos;
    if (take > n)
      take = n;
    if (out) {
      memcpy(out, r->buf + r->pos, take);
      out += take;
    }
    r->pos += take;
    n -= take;
  }
  return CLS_OK;
}

static int rd_u8(Rd *r, uint8_t *out) {
  return rd_get(r, out, 1);
}

static int rd_le32(Rd *r, uint32_t *out) {
  uint8_t b[4];
  int rc = rd_get(r, b, 4);
  if (rc != CLS_OK)
    return rc;
  *out = rd32le(b);
  return CLS_OK;
}

static int rd_varint(Rd *r, uint64_t *out) {
  uint64_t v = 0;
  int i;
  for (i = 0; i < 10; i++) {
    uint8_t b = 0;
    int rc = rd_u8(r, &b);
    if (rc != CLS_OK)
      return rc;
    if (i == 9) {
      if (b > 1u)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      v |= (uint64_t)(b & 0x7fu) << 63;
      *out = v;
      return CLS_OK;
    }
    v |= (uint64_t)(b & 0x7fu) << (7 * i);
    if ((b & 0x80u) == 0) {
      *out = v;
      return CLS_OK;
    }
  }
  return CLS_ERROR_BAD_COMPRESSED_DATA;
}

static int rd_zz(Rd *r, uint64_t *out) {
  uint64_t v;
  int rc = rd_varint(r, &v);
  if (rc != CLS_OK)
    return rc;
  *out = zz_dec(v);
  return CLS_OK;
}

static int rd_varint_le(Rd *r, uint64_t max, uint64_t *out) {
  uint64_t v;
  int rc = rd_varint(r, &v);
  if (rc != CLS_OK)
    return rc;
  if (v > max)
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  *out = v;
  return CLS_OK;
}

/* Shared timestamp column reader. kind NULL means every entry is a packet;
 * otherwise only entries with kind == 0 (EPB) carry timestamps. */
static int decode_ts_column(Rd *r, uint64_t *ts, size_t n,
                            const uint8_t *kind) {
  size_t i;
  size_t cnt = 0;
  size_t ep = 0;
  uint64_t t0;
  uint64_t prev_t = 0;
  uint64_t prev_d = 0;
  uint8_t t0b[8];
  int rc;

  if (n == 0)
    return CLS_OK;
  if (kind) {
    for (i = 0; i < n; i++)
      if (kind[i] == 0u)
        cnt++;
  } else {
    cnt = n;
  }
  if (cnt == 0)
    return CLS_OK;
  rc = rd_get(r, t0b, 8);
  if (rc != CLS_OK)
    return rc;
  t0 = rd64le(t0b);
  for (i = 0; i < n; i++) {
    if (kind && kind[i] != 0u)
      continue;
    if (ep == 0) {
      ts[i] = t0;
    } else {
      uint64_t v;
      rc = rd_zz(r, &v);
      if (rc != CLS_OK)
        return rc;
      if (ep == 1) {
        ts[i] = prev_t + v;
        prev_d = v;
      } else {
        uint64_t di = prev_d + v;
        ts[i] = prev_t + di;
        prev_d = di;
      }
    }
    prev_t = ts[i];
    ep++;
  }
  return CLS_OK;
}

static int r_orig_diff(Rd *r, uint32_t cap, uint32_t *orig_out) {
  uint64_t z;
  int64_t diff, o;
  int rc = rd_zz(r, &z);
  if (rc != CLS_OK)
    return rc;
  diff = u64_to_i64(z);
  if (diff < -(int64_t)PCAP_MAX_PKT || diff > (int64_t)0xffffffffu)
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  o = (int64_t)cap + diff;
  if (o < 0 || o > (int64_t)0xffffffffu)
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  *orig_out = (uint32_t)o;
  return CLS_OK;
}

static void w_rec_head(Writer *w, uint8_t tag, uint32_t crc,
                       uint64_t raw_len, uint8_t flags) {
  w_u8(w, tag);
  w_le32(w, crc);
  w_le32(w, (uint32_t)raw_len);
  w_u8(w, flags);
}

static int r_rec_head(Rd *r, uint8_t allowed_flags, uint64_t raw_cap,
                      uint32_t *crc_out, uint32_t *raw_len_out,
                      uint8_t *flags_out) {
  int rc;
  rc = rd_le32(r, crc_out);
  if (rc != CLS_OK)
    return rc;
  rc = rd_le32(r, raw_len_out);
  if (rc != CLS_OK)
    return rc;
  rc = rd_u8(r, flags_out);
  if (rc != CLS_OK)
    return rc;
  if ((*flags_out & (uint8_t)~allowed_flags) != 0u || *raw_len_out == 0u ||
      (uint64_t)*raw_len_out > PCAP_REC_RAW_MAX ||
      (uint64_t)*raw_len_out > raw_cap)
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  return CLS_OK;
}

static int emit_decoded(CLS_CALLBACK cb, void *inst, const uint8_t *raw,
                        uint32_t raw_len, uint32_t crc_field) {
  if (crc32_ieee(raw, raw_len) != crc_field)
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  return write_exact(cb, inst, raw, raw_len);
}

static int stream_write_literal(CLS_CALLBACK cb, void *inst, Rd *r,
                                uint32_t len) {
  uint8_t tmp[65536];
  uint32_t rem = len;
  while (rem > 0) {
    size_t chunk = (rem > sizeof(tmp)) ? sizeof(tmp) : (size_t)rem;
    int rc = rd_get(r, tmp, chunk);
    if (rc != CLS_OK)
      return rc;
    rc = write_exact(cb, inst, tmp, chunk);
    if (rc != CLS_OK)
      return rc;
    rem -= (uint32_t)chunk;
  }
  return CLS_OK;
}

/* ------------------------------------------------------------------------- */
/* Header length parser (L2/L3/L4)                                           */
/* ------------------------------------------------------------------------- */

static uint32_t parse_l4(const uint8_t *p, uint32_t len, uint32_t l4,
                         uint8_t proto) {
  if (l4 > len)
    return len;
  if (proto == 6) { /* TCP */
    uint32_t thl;
    if (len < l4 + 20u)
      return len;
    thl = (uint32_t)(p[l4 + 12] >> 4) * 4u;
    if (thl < 20u || len < l4 + thl)
      return len;
    return l4 + thl;
  }
  if (proto == 17 || proto == 1) { /* UDP / ICMP */
    if (len < l4 + 8u)
      return len;
    return l4 + 8u;
  }
  return l4;
}

static uint32_t parse_l3(const uint8_t *p, uint32_t len, uint32_t off,
                         uint16_t ethertype) {
  if (ethertype == 0x0800u) { /* IPv4 */
    uint32_t ihl, frag, l4;
    uint8_t proto;
    if (len < off + 20u)
      return len;
    ihl = (uint32_t)(p[off] & 0x0fu) * 4u;
    if (ihl < 20u || len < off + ihl)
      return len;
    proto = p[off + 9u];
    frag = (uint32_t)rd16(p + off + 6u, 1) & 0x1fffu;
    l4 = off + ihl;
    if (frag != 0u)
      return l4;
    return parse_l4(p, len, l4, proto);
  }
  if (ethertype == 0x86ddu) { /* IPv6 */
    uint32_t l4;
    if (len < off + 40u)
      return len;
    l4 = off + 40u;
    return parse_l4(p, len, l4, p[off + 6u]);
  }
  return off;
}

static uint32_t compute_hlen(const uint8_t *p, uint32_t len,
                             uint32_t linktype) {
  if (len == 0u)
    return 0u;
  if (linktype == 1u) { /* Ethernet */
    uint32_t off = 14u;
    uint16_t eth;
    int tags = 0;
    if (len < 14u)
      return len;
    eth = rd16(p + 12u, 1);
    while ((eth == 0x8100u || eth == 0x88a8u || eth == 0x9100u) &&
           tags < 2 && len >= off + 4u) {
      eth = rd16(p + off + 2u, 1);
      off += 4u;
      tags++;
    }
    if (eth == 0x0800u || eth == 0x86ddu)
      return parse_l3(p, len, off, eth);
    return off;
  }
  if (linktype == 113u) { /* Linux cooked SLL */
    uint16_t proto;
    if (len < 16u)
      return len;
    proto = rd16(p + 14u, 1);
    if (proto == 0x0800u || proto == 0x86ddu)
      return parse_l3(p, len, 16u, proto);
    return 16u;
  }
  if (linktype == 101u) { /* Raw IP */
    if ((p[0] >> 4) == 4u)
      return parse_l3(p, len, 0u, 0x0800u);
    if ((p[0] >> 4) == 6u)
      return parse_l3(p, len, 0u, 0x86ddu);
    return (len < 14u) ? len : 14u;
  }
  if (linktype == 227u) { /* SocketCAN */
    return (len < 8u) ? len : 8u;
  }
  return (len < 14u) ? len : 14u;
}

/* ------------------------------------------------------------------------- */
/* Group writer (shared by PCAP and PCAPNG encoders)                         */
/* ------------------------------------------------------------------------- */

static int want_transpose_group(const uint8_t *base, const uint32_t *offs,
                                const uint64_t *pairs, size_t gstart,
                                size_t gcount, uint32_t key, int enabled) {
  uint64_t runs_raw = 0;
  uint64_t runs_tr = 0;
  size_t j;
  uint32_t b;
  int prev;
  if (!enabled || gcount < TR_MIN_COUNT || key == 0u || key > TR_MAX_LEN)
    return 0;
  prev = -1;
  for (j = gstart; j < gstart + gcount; j++) {
    uint32_t idx = (uint32_t)(pairs[j] & 0xffffffffu);
    const uint8_t *row = base + offs[idx];
    for (b = 0; b < key; b++) {
      if ((int)row[b] != prev) {
        runs_raw++;
        prev = (int)row[b];
      }
    }
  }
  for (b = 0; b < key; b++) {
    prev = -1;
    for (j = gstart; j < gstart + gcount; j++) {
      uint32_t idx = (uint32_t)(pairs[j] & 0xffffffffu);
      int v = (int)base[offs[idx] + b];
      if (v != prev) {
        runs_tr++;
        prev = v;
      }
    }
  }
  return runs_tr * 4ull < runs_raw;
}

typedef struct GroupSpan {
  uint32_t key;
  size_t start;
  size_t count;
} GroupSpan;

/* Shared group iteration used by encoder and decoder. Pairs are sorted by
 * (key << 32 | index), so every equal-key group is one contiguous span. */
static int group_next(const uint64_t *pairs, size_t np, size_t *pos,
                      GroupSpan *out) {
  size_t i = *pos;
  uint32_t key;
  size_t start;
  if (i >= np)
    return 0;
  key = (uint32_t)(pairs[i] >> 32);
  start = i;
  while (i < np && (uint32_t)(pairs[i] >> 32) == key)
    i++;
  out->key = key;
  out->start = start;
  out->count = i - start;
  *pos = i;
  return 1;
}

static int build_pairs(const uint32_t *keys, size_t n, uint64_t **pairs_out,
                       size_t *np_out) {
  uint64_t *pairs;
  size_t np = 0;
  size_t i;
  *pairs_out = NULL;
  *np_out = 0;
  if (n == 0)
    return CLS_OK;
  pairs = (uint64_t *)malloc(n * sizeof(uint64_t));
  if (!pairs)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  for (i = 0; i < n; i++) {
    if (keys[i] > 0u)
      pairs[np++] = ((uint64_t)keys[i] << 32) | (uint64_t)(uint32_t)i;
  }
  if (np == 0) {
    free(pairs);
    return CLS_OK;
  }
  qsort(pairs, np, sizeof(uint64_t), cmp_u64);
  *pairs_out = pairs;
  *np_out = np;
  return CLS_OK;
}

static int write_groups(Writer *w, const uint8_t *base, const uint32_t *offs,
                        const uint32_t *keys, size_t n, int transpose) {
  uint64_t *pairs = NULL;
  size_t np = 0;
  size_t ngroups = 0;
  uint8_t *flags = NULL;
  size_t g = 0;
  size_t pos;
  GroupSpan gs;
  int rc;

  if (n == 0)
    return CLS_OK;
  rc = build_pairs(keys, n, &pairs, &np);
  if (rc != CLS_OK)
    return rc;
  if (np == 0)
    return CLS_OK;

  pos = 0;
  while (group_next(pairs, np, &pos, &gs))
    ngroups++;
  flags = (uint8_t *)malloc(ngroups);
  if (!flags) {
    free(pairs);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  /* Pass 1: decide and write group flags. */
  pos = 0;
  g = 0;
  while (group_next(pairs, np, &pos, &gs)) {
    int tr = want_transpose_group(base, offs, pairs, gs.start, gs.count,
                                  gs.key, transpose);
    flags[g++] = (uint8_t)tr;
    w_u8(w, (uint8_t)tr);
    if (w->err != CLS_OK) {
      rc = w->err;
      free(flags);
      free(pairs);
      return rc;
    }
  }

  /* Pass 2: emit group data. */
  pos = 0;
  g = 0;
  while (group_next(pairs, np, &pos, &gs)) {
    int tr = (int)flags[g++];
    size_t j;
    if (!tr) {
      for (j = gs.start; j < gs.start + gs.count; j++) {
        uint32_t idx = (uint32_t)(pairs[j] & 0xffffffffu);
        w_put(w, base + offs[idx], gs.key);
      }
    } else {
      uint32_t b;
      for (b = 0; b < gs.key; b++) {
        for (j = gs.start; j < gs.start + gs.count; j++) {
          uint32_t idx = (uint32_t)(pairs[j] & 0xffffffffu);
          w_u8(w, base[offs[idx] + b]);
        }
      }
    }
    if (w->err != CLS_OK) {
      rc = w->err;
      free(flags);
      free(pairs);
      return rc;
    }
  }
  free(flags);
  free(pairs);
  return CLS_OK;
}

static int emit_literal_chunks(Writer *w, const uint8_t *data, size_t len);

/* ------------------------------------------------------------------------- */
/* Classic PCAP detection / decoding helpers                                 */
/* ------------------------------------------------------------------------- */

/* ------------------------------------------------------------------------- */
/* Shared metadata column schema (Classic PCAP and PCAPNG)                   */
/* ------------------------------------------------------------------------- */

typedef struct PktDesc {
  uint32_t off;
  uint32_t incl;
  uint32_t orig;
  uint32_t hlen;
  uint64_t ts;
} PktDesc;

typedef struct NgDesc {
  uint32_t off;
  uint32_t iface;
  uint32_t cap;
  uint32_t orig;
  uint32_t optlen;
  uint64_t ts;
  uint8_t kind;
} NgDesc;

typedef struct PcapCols {
  uint8_t *mem;
  uint64_t *ts;
  uint32_t *incl;
  uint32_t *orig;
  uint32_t *hlen;
  uint32_t *plen;
  uint32_t *off;
} PcapCols;

typedef struct NgCols {
  uint8_t *mem;
  uint64_t *ts;
  uint32_t *iface;
  uint32_t *optlen;
  uint32_t *caplen;
  uint32_t *orig;
  uint32_t *off;
  uint32_t *poff;
  uint32_t *padoff;
  uint32_t *optoff;
} NgCols;

/* The one canonical metadata column order for both formats and both
 * directions. A format skips the columns it does not use: Classic PCAP
 * skips IFACE/OPTLEN and skips HLEN in plain mode; PCAPNG skips HLEN. */
enum {
  META_COL_TS,
  META_COL_IFACE,
  META_COL_OPTLEN,
  META_COL_CAP,
  META_COL_ORIG,
  META_COL_HLEN
};

static const uint8_t META_COL_ORDER[] = {
  META_COL_TS, META_COL_IFACE, META_COL_OPTLEN,
  META_COL_CAP, META_COL_ORIG, META_COL_HLEN
};

typedef struct MetaIO {
  int write;
  int ng;
  int plain;
  size_t n;
  Writer *w;
  Rd *r;
  const PktDesc *pd;
  const NgDesc *nd;
  PcapCols *pc;
  NgCols *nc;
  const uint8_t *kind;
  uint32_t raw_len;
  uint64_t sum;
} MetaIO;

static int meta_io(MetaIO *m) {
  size_t ci, i;
  for (ci = 0; ci < sizeof(META_COL_ORDER) / sizeof(META_COL_ORDER[0]); ci++) {
    switch (META_COL_ORDER[ci]) {
    case META_COL_TS:
      if (m->write) {
        TsColWriter tc;
        ts_col_init(&tc, m->w);
        if (m->ng) {
          for (i = 0; i < m->n; i++)
            if (m->nd[i].kind == 0u)
              ts_col_add(&tc, m->nd[i].ts);
        } else {
          for (i = 0; i < m->n; i++)
            ts_col_add(&tc, m->pd[i].ts);
        }
        if (m->w->err != CLS_OK)
          return m->w->err;
      } else {
        int rc = decode_ts_column(m->r, m->ng ? m->nc->ts : m->pc->ts,
                                  m->n, m->ng ? m->kind : NULL);
        if (rc != CLS_OK)
          return rc;
      }
      break;

    case META_COL_IFACE:
      if (!m->ng)
        break;
      if (m->write) {
        for (i = 0; i < m->n; i++)
          if (m->nd[i].kind == 0u)
            w_varint(m->w, m->nd[i].iface);
        if (m->w->err != CLS_OK)
          return m->w->err;
      } else {
        for (i = 0; i < m->n; i++) {
          if (m->kind[i] == 0u) {
            uint64_t v;
            int rc = rd_varint_le(m->r, 0xffffffffu, &v);
            if (rc != CLS_OK)
              return rc;
            m->nc->iface[i] = (uint32_t)v;
          }
        }
      }
      break;

    case META_COL_OPTLEN:
      if (!m->ng)
        break;
      if (m->write) {
        for (i = 0; i < m->n; i++)
          if (m->nd[i].kind == 0u)
            w_varint(m->w, m->nd[i].optlen);
        if (m->w->err != CLS_OK)
          return m->w->err;
      } else {
        for (i = 0; i < m->n; i++) {
          if (m->kind[i] == 0u) {
            uint64_t v;
            int rc = rd_varint_le(m->r, (uint64_t)m->raw_len, &v);
            if (rc != CLS_OK)
              return rc;
            m->nc->optlen[i] = (uint32_t)v;
          }
        }
      }
      break;

    case META_COL_CAP:
      if (m->write) {
        if (m->ng) {
          for (i = 0; i < m->n; i++)
            w_varint(m->w, m->nd[i].cap);
        } else {
          for (i = 0; i < m->n; i++)
            w_varint(m->w, m->pd[i].incl);
        }
        if (m->w->err != CLS_OK)
          return m->w->err;
      } else if (m->ng) {
        for (i = 0; i < m->n; i++) {
          uint64_t v;
          int rc = rd_varint_le(m->r, PCAP_MAX_PKT, &v);
          if (rc != CLS_OK)
            return rc;
          m->nc->caplen[i] = (uint32_t)v;
        }
      } else {
        for (i = 0; i < m->n; i++) {
          uint64_t v;
          int rc = rd_varint_le(m->r, PCAP_MAX_PKT, &v);
          if (rc != CLS_OK)
            return rc;
          m->pc->incl[i] = (uint32_t)v;
          m->sum += 16ull + v;
          if (m->sum > (uint64_t)m->raw_len)
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        }
      }
      break;

    case META_COL_ORIG:
      if (m->write) {
        if (m->ng) {
          for (i = 0; i < m->n; i++)
            if (m->nd[i].kind == 0u || m->nd[i].kind == 2u)
              w_orig_diff(m->w, m->nd[i].cap, m->nd[i].orig);
        } else {
          for (i = 0; i < m->n; i++)
            w_orig_diff(m->w, m->pd[i].incl, m->pd[i].orig);
        }
        if (m->w->err != CLS_OK)
          return m->w->err;
      } else if (m->ng) {
        for (i = 0; i < m->n; i++) {
          if (m->kind[i] == 0u || m->kind[i] == 2u) {
            int rc = r_orig_diff(m->r, m->nc->caplen[i], &m->nc->orig[i]);
            if (rc != CLS_OK)
              return rc;
          } else {
            m->nc->orig[i] = m->nc->caplen[i];
          }
        }
      } else {
        for (i = 0; i < m->n; i++) {
          int rc = r_orig_diff(m->r, m->pc->incl[i], &m->pc->orig[i]);
          if (rc != CLS_OK)
            return rc;
        }
      }
      break;

    case META_COL_HLEN:
      if (m->ng || m->plain)
        break;
      if (m->write) {
        for (i = 0; i < m->n; i++)
          w_varint(m->w, m->pd[i].hlen);
        if (m->w->err != CLS_OK)
          return m->w->err;
      } else {
        for (i = 0; i < m->n; i++) {
          uint64_t v;
          int rc = rd_varint_le(m->r, (uint64_t)m->pc->incl[i], &v);
          if (rc != CLS_OK)
            return rc;
          m->pc->hlen[i] = (uint32_t)v;
          m->pc->plen[i] = m->pc->incl[i] - (uint32_t)v;
        }
      }
      break;
    }
  }
  if (!m->write && !m->ng && m->sum != (uint64_t)m->raw_len)
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  return CLS_OK;
}

static int pcap_meta_write(Writer *w, const PktDesc *d, size_t n, int plain) {
  MetaIO m;
  memset(&m, 0, sizeof(m));
  m.write = 1;
  m.plain = plain;
  m.n = n;
  m.w = w;
  m.pd = d;
  return meta_io(&m);
}

static int ng_meta_write(Writer *w, const NgDesc *d, size_t n) {
  MetaIO m;
  memset(&m, 0, sizeof(m));
  m.write = 1;
  m.ng = 1;
  m.n = n;
  m.w = w;
  m.nd = d;
  return meta_io(&m);
}

static int pcap_meta_read(Rd *r, PcapCols *c, size_t n, int plain,
                          uint64_t base_sum, uint32_t raw_len) {
  MetaIO m;
  memset(&m, 0, sizeof(m));
  m.plain = plain;
  m.n = n;
  m.r = r;
  m.pc = c;
  m.raw_len = raw_len;
  m.sum = base_sum;
  return meta_io(&m);
}

static int ng_meta_read(Rd *r, NgCols *c, const uint8_t *kind, size_t n,
                        uint32_t raw_len) {
  MetaIO m;
  memset(&m, 0, sizeof(m));
  m.ng = 1;
  m.n = n;
  m.r = r;
  m.nc = c;
  m.kind = kind;
  m.raw_len = raw_len;
  return meta_io(&m);
}

static int pcap_magic_kind(const uint8_t *p, int *be_out) {
  if (p[0] == 0xd4u && p[1] == 0xc3u && p[2] == 0xb2u && p[3] == 0xa1u) {
    if (be_out) *be_out = 0;
    return 1;
  }
  if (p[0] == 0xa1u && p[1] == 0xb2u && p[2] == 0xc3u && p[3] == 0xd4u) {
    if (be_out) *be_out = 1;
    return 1;
  }
  if (p[0] == 0x4du && p[1] == 0x3cu && p[2] == 0xb2u && p[3] == 0xa1u) {
    if (be_out) *be_out = 0;
    return 1;
  }
  if (p[0] == 0xa1u && p[1] == 0xb2u && p[2] == 0x3cu && p[3] == 0x4du) {
    if (be_out) *be_out = 1;
    return 1;
  }
  return 0;
}

static int validate_pcap_hdr(const uint8_t *h, int be, uint32_t *snap_out,
                             uint32_t *lt_out) {
  uint16_t vmaj = rd16(h + 4, be);
  uint16_t vmin = rd16(h + 6, be);
  uint32_t snap = rd32e(h + 16, be);
  if (vmaj != 2u || vmin != 4u)
    return 0;
  if (snap == 0u || snap > PCAP_MAX_SNAP)
    return 0;
  if (snap_out)
    *snap_out = snap;
  if (lt_out)
    *lt_out = rd32e(h + 20, be);
  return 1;
}

static void write_pcap_pkt_hdr(uint8_t *p, int be, uint64_t ts, uint32_t incl,
                               uint32_t orig) {
  wr32e(p, (uint32_t)(ts >> 32), be);
  wr32e(p + 4, (uint32_t)ts, be);
  wr32e(p + 8, incl, be);
  wr32e(p + 12, orig, be);
}

static int emit_pcap_record(Writer *w, BufReader *r, const PktDesc *d,
                            size_t n, const uint8_t *hdr, int has_hdr, int be,
                            const PcapOpts *opts) {
  const uint8_t *base = br_data(r);
  uint64_t raw_len = has_hdr ? 24ull : 0ull;
  uint32_t crc;
  size_t i;
  int rc;
  uint64_t crc_seed = 0xFFFFFFFFu;
  uint8_t ph[16];

  if (n == 0 || n > (size_t)PCAP_MAX_REC_PKTS)
    return CLS_ERROR_GENERAL;
  for (i = 0; i < n; i++) {
    raw_len += 16ull + (uint64_t)d[i].incl;
    if (raw_len > PCAP_REC_RAW_MAX)
      return CLS_ERROR_GENERAL;
  }
  if (raw_len > effective_buffer(opts))
    return CLS_ERROR_GENERAL;
  if (has_hdr)
    crc_seed = crc32_update(crc_seed, hdr, 24);
  for (i = 0; i < n; i++) {
    write_pcap_pkt_hdr(ph, be, d[i].ts, d[i].incl, d[i].orig);
    crc_seed = crc32_update(crc_seed, ph, 16);
    crc_seed = crc32_update(crc_seed, base + d[i].off + 16u, d[i].incl);
  }
  crc = crc_seed ^ 0xFFFFFFFFu;

  w_rec_head(w, REC_PCAP, crc, raw_len,
             (uint8_t)((has_hdr ? FLAG_HAS_HDR : 0u) |
                       (be ? FLAG_BIG_ENDIAN : 0u) |
                       (opts->mode == MODE_PLAIN ? FLAG_PLAIN : 0u)));
  if (has_hdr)
    w_put(w, hdr, 24);
  w_varint(w, (uint64_t)n);
  rc = pcap_meta_write(w, d, n, opts->mode == MODE_PLAIN);
  if (rc != CLS_OK)
    return rc;

  if (opts->mode == MODE_PLAIN) {
    for (i = 0; i < n; i++)
      w_put(w, base + d[i].off + 16u, d[i].incl);
    if (w->err != CLS_OK)
      return w->err;
    return CLS_OK;
  }

  {
    uint32_t *offs_h = NULL;
    uint32_t *keys_h = NULL;
    uint32_t *offs_p = NULL;
    uint32_t *keys_p = NULL;

    rc = CLS_OK;
    offs_h = (uint32_t *)malloc(n * sizeof(uint32_t));
    keys_h = (uint32_t *)malloc(n * sizeof(uint32_t));
    offs_p = (uint32_t *)malloc(n * sizeof(uint32_t));
    keys_p = (uint32_t *)malloc(n * sizeof(uint32_t));
    if (!offs_h || !keys_h || !offs_p || !keys_p) {
      rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
      goto done;
    }
    for (i = 0; i < n; i++) {
      offs_h[i] = d[i].off + 16u;
      keys_h[i] = d[i].hlen;
      offs_p[i] = d[i].off + 16u + d[i].hlen;
      keys_p[i] = d[i].incl - d[i].hlen;
    }
    if (w->err != CLS_OK) {
      rc = w->err;
      goto done;
    }
    rc = write_groups(w, base, offs_h, keys_h, n, opts->transpose);
    if (rc != CLS_OK)
      goto done;
    rc = write_groups(w, base, offs_p, keys_p, n, opts->transpose);
  done:
    free(offs_h);
    free(keys_h);
    free(offs_p);
    free(keys_p);
    if (rc != CLS_OK)
      return rc;
    if (w->err != CLS_OK)
      return w->err;
  }
  return CLS_OK;
}

static int try_detect_pcap(BufReader *r, const PcapOpts *opts, int *matched) {
  uint8_t *d;
  int be = 0;
  uint32_t snap = 0;
  uint64_t total;
  size_t off;
  int rc;

  *matched = 0;
  rc = br_need(r, 24);
  if (rc != CLS_OK)
    return rc;
  if (br_avail(r) < 24)
    return CLS_OK;
  d = br_data(r);
  if (!pcap_magic_kind(d, &be))
    return CLS_OK;
  if (!validate_pcap_hdr(d, be, &snap, NULL))
    return CLS_OK;

  total = 24;
  off = 24;
  while (total < (uint64_t)opts->min_bytes) {
    uint32_t incl;
    rc = br_need(r, off + 16u);
    if (rc != CLS_OK)
      return rc;
    if (br_avail(r) < off + 16u)
      return CLS_OK; /* EOF or window exhausted */
    d = br_data(r);
    incl = rd32e(d + off + 8u, be);
    if (incl > snap || incl > PCAP_MAX_PKT)
      return CLS_OK;
    if ((uint64_t)off + 16ull + (uint64_t)incl > (uint64_t)r->cap) {
      /* Cannot validate within the window: reject. */
      return CLS_OK;
    }
    rc = br_need(r, off + 16u + incl);
    if (rc != CLS_OK)
      return rc;
    if (br_avail(r) < off + 16u + incl)
      return CLS_OK;
    off += 16u + incl;
    total += 16ull + incl;
  }
  *matched = 1;
  return CLS_OK;
}

static int process_pcap(BufReader *r, Writer *w, const PcapOpts *opts) {
  uint8_t hdr[24];
  int be = 0;
  uint32_t snap = 0, lt = 0;
  int first = 1;
  int done = 0;
  int rc = CLS_OK;
  PktDesc *descs = NULL;
  size_t desc_cap = 0;

  br_compact(r);
  if (br_avail(r) < 24)
    return CLS_ERROR_GENERAL;
  memcpy(hdr, br_data(r), 24);
  if (!pcap_magic_kind(hdr, &be))
    return CLS_ERROR_GENERAL;
  if (!validate_pcap_hdr(hdr, be, &snap, &lt))
    return CLS_ERROR_GENERAL;

  while (!done) {
    size_t pos;
    size_t n = 0;
    uint64_t chunk_raw;
    const uint8_t *base;

    if (r->start > 0)
      br_compact(r);
    base = br_data(r);
    pos = first ? 24u : 0u;
    chunk_raw = first ? 24ull : 0ull;

    while (1) {
      uint32_t incl, orig;
      uint64_t ts;

      rc = br_need(r, pos + 16u);
      if (rc != CLS_OK)
        goto done;
      if (br_avail(r) < pos + 16u) {
        if (r->eof)
          done = 1;
        break;
      }
      base = br_data(r); /* may not change here, but safe */
      incl = rd32e(base + pos + 8u, be);
      orig = rd32e(base + pos + 12u, be);
      ts = ((uint64_t)rd32e(base + pos, be) << 32) | (uint64_t)rd32e(base + pos + 4u, be);
      if (incl > snap || incl > PCAP_MAX_PKT) {
        done = 1;
        break;
      }
      if (n > 0 && (n >= (size_t)PCAP_MAX_REC_PKTS ||
                    chunk_raw + 16ull + incl > (uint64_t)opts->blk_size))
        break;
      if ((uint64_t)pos + 16ull + incl > (uint64_t)r->cap) {
        /* Single packet larger than window: should not happen (cap bound). */
        done = 1;
        break;
      }
      rc = br_need(r, pos + 16u + incl);
      if (rc != CLS_OK)
        goto done;
      if (br_avail(r) < pos + 16u + incl) {
        if (r->eof)
          done = 1;
        break;
      }
      base = br_data(r);
      if (n == desc_cap) {
        size_t ncap = desc_cap ? desc_cap * 2u : 256u;
        PktDesc *nd = (PktDesc *)realloc(descs, ncap * sizeof(PktDesc));
        if (!nd) {
          rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
          goto done;
        }
        descs = nd;
        desc_cap = ncap;
      }
      {
        uint32_t hlen = compute_hlen(base + pos + 16u, incl, lt);
        if (hlen > incl)
          hlen = incl;
        descs[n].off = (uint32_t)pos;
        descs[n].incl = incl;
        descs[n].orig = orig;
        descs[n].hlen = hlen;
        descs[n].ts = ts;
        n++;
      }
      pos += 16u + incl;
      chunk_raw += 16ull + incl;
    }

    if (n > 0) {
      rc = emit_pcap_record(w, r, descs, n, hdr, first, be, opts);
      if (rc != CLS_OK)
        goto done;
      br_consume(r, pos);
      first = 0;
      if (done)
        break;
      continue;
    }
    if (done)
      break;
    /* Chunk boundary with no packets yet but need refill: compact and retry. */
    if (r->eof)
      break;
    if (r->start > 0)
      br_compact(r);
    if (br_avail(r) == r->cap) {
      /* Cannot progress (single packet too large): end capture here. */
      break;
    }
  }
  rc = CLS_OK;

done:
  free(descs);
  return rc;
}

/* ------------------------------------------------------------------------- */
/* PCAPNG                                                                     */
/* ------------------------------------------------------------------------- */

static int parse_bom(const uint8_t *p) {
  if (p[0] == 0x4du && p[1] == 0x3cu && p[2] == 0x2bu && p[3] == 0x1au)
    return 0; /* little endian */
  if (p[0] == 0x1au && p[1] == 0x2bu && p[2] == 0x3cu && p[3] == 0x4du)
    return 1; /* big endian */
  return -1;
}

static int is_shb_magic(const uint8_t *p) {
  return p[0] == 0x0au && p[1] == 0x0du && p[2] == 0x0du && p[3] == 0x0au;
}

/* Validate an SHB at offset off. Returns 1 valid, 0 invalid/short, <0 error. */
static int check_shb(BufReader *r, size_t off, int *be_out, uint32_t *blen_out) {
  const uint8_t *p;
  int be, rc;
  uint32_t blen;
  rc = br_need(r, off + 12u);
  if (rc != CLS_OK)
    return rc;
  if (br_avail(r) < off + 12u)
    return 0;
  p = br_data(r) + off;
  if (!is_shb_magic(p))
    return 0;
  be = parse_bom(p + 8u);
  if (be < 0)
    return 0;
  blen = rd32e(p + 4u, be);
  if (blen < 28u || (blen & 3u) != 0u || blen > r->cap)
    return 0;
  rc = br_need(r, off + blen);
  if (rc != CLS_OK)
    return rc;
  if (br_avail(r) < off + blen)
    return 0;
  p = br_data(r) + off;
  if (rd16(p + 12u, be) != 1u || rd16(p + 14u, be) != 0u)
    return 0;
  if (rd32e(p + blen - 4u, be) != blen)
    return 0;
  *be_out = be;
  *blen_out = blen;
  return 1;
}

/* Check packet block validity. kind: 0 = EPB, 1 = SPB. */
static int parse_packet_block(const uint8_t *bp, uint32_t blen, int be,
                              int *kind_out, uint32_t *iface_out,
                              uint64_t *ts_out, uint32_t *cap_out,
                              uint32_t *orig_out, uint32_t *optlen_out) {
  uint32_t typ = rd32e(bp, be);
  if (typ == 6u && blen >= 32u) {
    uint32_t iface = rd32e(bp + 8u, be);
    uint32_t tshi = rd32e(bp + 12u, be);
    uint32_t tslo = rd32e(bp + 16u, be);
    uint32_t cap = rd32e(bp + 20u, be);
    uint32_t orig = rd32e(bp + 24u, be);
    uint32_t pad;
    uint32_t optlen;
    if (cap > PCAP_MAX_PKT)
      return 0;
    pad = pad4_len(cap);
    if (32ull + (uint64_t)pad > (uint64_t)blen)
      return 0;
    optlen = blen - 32u - pad;
    if ((optlen & 3u) != 0u)
      return 0;
    *kind_out = 0;
    *iface_out = iface;
    *ts_out = ((uint64_t)tshi << 32) | (uint64_t)tslo;
    *cap_out = cap;
    *orig_out = orig;
    *optlen_out = optlen;
    return 1;
  }
  if (typ == 3u && blen >= 16u) {
    uint32_t orig = rd32e(bp + 8u, be);
    if (orig <= PCAP_MAX_PKT &&
        16ull + (uint64_t)pad4_len(orig) == (uint64_t)blen) {
      *kind_out = 1;
      *iface_out = 0u;
      *ts_out = 0ull;
      *cap_out = orig;
      *orig_out = orig;
      *optlen_out = 0u;
      return 1;
    }
    /* Truncated SPB: keep all tail bytes as payload and preserve orig. */
    if ((uint64_t)orig > (uint64_t)(blen - 16u) &&
        (uint64_t)(blen - 16u) <= (uint64_t)PCAP_MAX_PKT) {
      *kind_out = 2;
      *iface_out = 0u;
      *ts_out = 0ull;
      *cap_out = blen - 16u;
      *orig_out = orig;
      *optlen_out = 0u;
      return 1;
    }
    return 0;
  }
  return 0;
}

static int flush_ng_batch(BufReader *r, Writer *w, const PcapOpts *opts,
                          size_t batch_len, uint32_t npkt, int be) {
  const uint8_t *base = br_data(r);
  NgDesc *ds = NULL;
  uint32_t *offs = NULL;
  uint32_t *keys = NULL;
  size_t i;
  size_t pos = 0;
  uint32_t crc;
  int rc = CLS_OK;

  if (npkt == 0 || batch_len == 0)
    return CLS_OK;
  if (npkt > PCAP_MAX_REC_PKTS)
    return CLS_ERROR_GENERAL;
  ds = (NgDesc *)malloc((size_t)npkt * sizeof(NgDesc));
  if (!ds)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  for (i = 0; i < npkt; i++) {
    const uint8_t *bp;
    uint32_t blen;
    int kind = 0;
    uint32_t iface = 0, cap = 0, orig = 0, optlen = 0;
    uint64_t ts = 0;
    if (pos + 12u > batch_len) {
      rc = CLS_ERROR_GENERAL;
      goto done;
    }
    blen = rd32e(base + pos + 4u, be);
    if (blen < 12u || pos + blen > batch_len) {
      rc = CLS_ERROR_GENERAL;
      goto done;
    }
    bp = base + pos;
    if (!parse_packet_block(bp, blen, be, &kind, &iface, &ts, &cap, &orig,
                            &optlen)) {
      rc = CLS_ERROR_GENERAL;
      goto done;
    }
    ds[i].off = (uint32_t)pos;
    ds[i].kind = (uint8_t)kind;
    ds[i].iface = iface;
    ds[i].cap = cap;
    ds[i].orig = orig;
    ds[i].optlen = optlen;
    ds[i].ts = ts;
    pos += blen;
  }
  if (pos != batch_len) {
    rc = CLS_ERROR_GENERAL;
    goto done;
  }

  if ((uint64_t)batch_len > effective_buffer(opts)) {
    rc = CLS_ERROR_GENERAL;
    goto done;
  }
  crc = crc32_ieee(base, batch_len);
  w_rec_head(w, REC_PCAPNG, crc, batch_len,
             (uint8_t)((be ? FLAG_BIG_ENDIAN : 0u) |
                       (opts->mode == MODE_PLAIN ? FLAG_PLAIN : 0u)));
  w_varint(w, (uint64_t)npkt);

  /* kind bytes */
  for (i = 0; i < npkt; i++)
    w_u8(w, ds[i].kind);

  rc = ng_meta_write(w, ds, npkt);
  if (rc != CLS_OK)
    goto done;
  /* pad bytes, packet order */
  for (i = 0; i < npkt; i++) {
    uint32_t pad = pad4_len(ds[i].cap) - ds[i].cap;
    uint32_t pay_off = ds[i].off + (ds[i].kind == 0 ? 28u : 12u);
    if (pad > 0u)
      w_put(w, base + pay_off + ds[i].cap, pad);
  }
  /* option bytes, EPB order */
  for (i = 0; i < npkt; i++) {
    if (ds[i].kind == 0 && ds[i].optlen > 0u) {
      uint32_t opt_off = ds[i].off + 28u + pad4_len(ds[i].cap);
      w_put(w, base + opt_off, ds[i].optlen);
    }
  }
  if (w->err != CLS_OK) {
    rc = w->err;
    goto done;
  }

  if (opts->mode == MODE_PLAIN) {
    for (i = 0; i < npkt; i++) {
      uint32_t pay_off = ds[i].off + (ds[i].kind == 0 ? 28u : 12u);
      w_put(w, base + pay_off, ds[i].cap);
    }
    if (w->err != CLS_OK)
      rc = w->err;
    goto done;
  }

  offs = (uint32_t *)malloc((size_t)npkt * sizeof(uint32_t));
  keys = (uint32_t *)malloc((size_t)npkt * sizeof(uint32_t));
  if (!offs || !keys) {
    rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
    goto done;
  }
  for (i = 0; i < npkt; i++) {
    offs[i] = ds[i].off + (ds[i].kind == 0 ? 28u : 12u);
    keys[i] = ds[i].cap;
  }
  rc = write_groups(w, base, offs, keys, (size_t)npkt, opts->transpose);
  if (rc == CLS_OK && w->err != CLS_OK)
    rc = w->err;

done:
  free(offs);
  free(keys);
  free(ds);
  return rc;
}

static int ng_flush(BufReader *r, Writer *w, const PcapOpts *opts,
                    size_t *batch_len, uint32_t *batch_npkt, int be) {
  int rc;
  if (*batch_npkt == 0)
    return CLS_OK;
  rc = flush_ng_batch(r, w, opts, *batch_len, *batch_npkt, be);
  if (rc == CLS_OK) {
    br_consume(r, *batch_len);
    *batch_len = 0;
    *batch_npkt = 0;
  }
  return rc;
}

static int try_detect_ng(BufReader *r, const PcapOpts *opts, int *matched) {
  int be = 0;
  uint32_t blen = 0;
  uint64_t total;
  size_t off;
  int have_pkt = 0;
  int ok;
  int rc;

  *matched = 0;
  ok = check_shb(r, 0, &be, &blen);
  if (ok < 0)
    return ok;
  if (!ok)
    return CLS_OK;
  off = blen;
  total = off;

  while (1) {
    const uint8_t *d;
    const uint8_t *bp;
    uint32_t bl;
    rc = br_need(r, off + 12u);
    if (rc != CLS_OK)
      return rc;
    if (br_avail(r) < off + 12u)
      break;
    d = br_data(r);
    bp = d + off;
    if (is_shb_magic(bp)) {
      int nb = 0;
      uint32_t nbl = 0;
      ok = check_shb(r, off, &nb, &nbl);
      if (ok < 0)
        return ok;
      if (!ok)
        break;
      be = nb;
      off += nbl;
      total = off;
    } else {
      bl = rd32e(bp + 4u, be);
      if (bl < 12u || (bl & 3u) != 0u || bl > r->cap)
        break;
      if ((uint64_t)off + (uint64_t)bl > (uint64_t)r->cap)
        break;
      rc = br_need(r, off + bl);
      if (rc != CLS_OK)
        return rc;
      if (br_avail(r) < off + bl)
        break;
      d = br_data(r);
      bp = d + off;
      if (rd32e(bp + bl - 4u, be) != bl)
        break;
      {
        int kind;
        uint32_t iface, cap, orig, optlen;
        uint64_t ts;
        if (parse_packet_block(bp, bl, be, &kind, &iface, &ts, &cap, &orig,
                               &optlen))
          have_pkt = 1;
      }
      off += bl;
      total = off;
    }
    if (total >= (uint64_t)opts->min_bytes && have_pkt) {
      *matched = 1;
      return CLS_OK;
    }
  }
  if (total >= (uint64_t)opts->min_bytes && have_pkt)
    *matched = 1;
  return CLS_OK;
}

static int process_ng(BufReader *r, Writer *w, const PcapOpts *opts) {
  int be = 0;
  uint32_t blen = 0;
  int rc;
  size_t batch_len = 0;
  uint32_t batch_npkt = 0;
  int stop = 0;
  int ok;

  if (r->start > 0)
    br_compact(r);
  ok = check_shb(r, 0, &be, &blen);
  if (ok < 0)
    return ok;
  if (!ok)
    return CLS_ERROR_GENERAL;
  rc = emit_literal_chunks(w, br_data(r), blen);
  if (rc != CLS_OK)
    return rc;
  br_consume(r, blen);

  while (!stop) {
    size_t cur_off;
    const uint8_t *d;
    const uint8_t *bp;
    uint32_t cur_bl;

    if (r->start > 0)
      br_compact(r);
    cur_off = batch_len;
    rc = br_need(r, cur_off + 12u);
    if (rc != CLS_OK)
      goto done;
    if (br_avail(r) < cur_off + 12u) {
      if (r->eof) {
        stop = 1;
        break;
      }
      if (batch_npkt > 0) {
        rc = ng_flush(r, w, opts, &batch_len, &batch_npkt, be);
        if (rc != CLS_OK)
          goto done;
        continue;
      }
      stop = 1;
      break;
    }
    d = br_data(r);
    bp = d + cur_off;
    if (is_shb_magic(bp)) {
      int nb = 0;
      uint32_t nbl = 0;
      ok = check_shb(r, cur_off, &nb, &nbl);
      if (ok < 0) {
        rc = ok;
        goto done;
      }
      if (!ok) {
        if (batch_npkt > 0) {
          rc = ng_flush(r, w, opts, &batch_len, &batch_npkt, be);
          if (rc != CLS_OK)
            goto done;
          continue;
        }
        stop = 1;
        break;
      }
      if (batch_npkt > 0) {
        rc = ng_flush(r, w, opts, &batch_len, &batch_npkt, be);
        if (rc != CLS_OK)
          goto done;
        continue;
      }
      rc = emit_literal_chunks(w, br_data(r) + cur_off, nbl);
      if (rc != CLS_OK)
        goto done;
      br_consume(r, nbl);
      be = nb;
      continue;
    }
    cur_bl = rd32e(bp + 4u, be);
    if (cur_bl < 12u || (cur_bl & 3u) != 0u || cur_bl > r->cap) {
      stop = 1;
      break;
    }
    rc = br_need(r, cur_off + cur_bl);
    if (rc != CLS_OK)
      goto done;
    if (br_avail(r) < cur_off + cur_bl) {
      if (r->eof) {
        stop = 1;
        break;
      }
      if (batch_npkt > 0) {
        rc = ng_flush(r, w, opts, &batch_len, &batch_npkt, be);
        if (rc != CLS_OK)
          goto done;
        continue;
      }
      stop = 1;
      break;
    }
    d = br_data(r);
    bp = d + cur_off;
    if (rd32e(bp + cur_bl - 4u, be) != cur_bl) {
      stop = 1;
      break;
    }
    {
      int kind;
      uint32_t iface, cap, orig, optlen;
      uint64_t ts;
      if (parse_packet_block(bp, cur_bl, be, &kind, &iface, &ts, &cap, &orig,
                             &optlen)) {
        if (batch_npkt > 0 &&
            (batch_npkt >= PCAP_MAX_REC_PKTS ||
             (uint64_t)batch_len + (uint64_t)cur_bl > (uint64_t)opts->blk_size)) {
          rc = ng_flush(r, w, opts, &batch_len, &batch_npkt, be);
          if (rc != CLS_OK)
            goto done;
          continue;
        }
        batch_len += cur_bl;
        batch_npkt++;
        continue;
      }
      if (batch_npkt > 0) {
        rc = ng_flush(r, w, opts, &batch_len, &batch_npkt, be);
        if (rc != CLS_OK)
          goto done;
        continue;
      }
      rc = emit_literal_chunks(w, bp, cur_bl);
      if (rc != CLS_OK)
        goto done;
      br_consume(r, cur_bl);
      continue;
    }
  }

  rc = ng_flush(r, w, opts, &batch_len, &batch_npkt, be);
  if (rc != CLS_OK)
    goto done;
  rc = CLS_OK;

done:
  return rc;
}

/* ------------------------------------------------------------------------- */
/* Literal emission                                                          */
/* ------------------------------------------------------------------------- */

static int emit_literal_chunks(Writer *w, const uint8_t *data, size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > PCAP_MAX_LIT)
      chunk = PCAP_MAX_LIT;
    w_u8(w, REC_LITERAL);
    w_le32(w, (uint32_t)chunk);
    w_put(w, data + off, chunk);
    if (w->err != CLS_OK)
      return w->err;
    off += chunk;
  }
  return CLS_OK;
}

/* ------------------------------------------------------------------------- */
/* Compression driver                                                        */
/* ------------------------------------------------------------------------- */

static int is_cand_start(uint8_t b) {
  return b == 0xd4u || b == 0xa1u || b == 0x4du || b == 0x0au;
}

static int cls_compress(CLS_CALLBACK callback, void *instance,
                        const PcapOpts *opts) {
  uint64_t cap64 = effective_buffer(opts);
  BufReader r;
  Writer w;
  uint8_t fh[8];
  int rc;

  memset(&r, 0, sizeof(r));
  memset(&w, 0, sizeof(w));
  r.cb = callback;
  r.inst = instance;
  r.cap = (size_t)cap64;
  r.buf = (uint8_t *)malloc(r.cap);
  w.cb = callback;
  w.inst = instance;
  w.err = CLS_OK;
  if (!r.buf)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  fh[0] = PCPP_HDR0;
  fh[1] = PCPP_HDR1;
  fh[2] = PCPP_HDR2;
  fh[3] = PCPP_HDR3;
  fh[4] = PCPP_VERSION;
  fh[5] = 0;
  fh[6] = 0;
  fh[7] = 0;
  w_put(&w, fh, 8);
  if (w.err != CLS_OK) {
    rc = w.err;
    goto fail;
  }

  for (;;) {
    size_t avail;
    const uint8_t *d;
    int matched = 0;
    size_t k;
    size_t take;
    size_t keep = 0;

    if (r.start > 0)
      br_compact(&r);
    rc = br_need(&r, 4);
    if (rc != CLS_OK)
      goto fail;
    avail = br_avail(&r);
    if (avail == 0)
      break;
    if (avail < 4) {
      rc = emit_literal_chunks(&w, br_data(&r), avail);
      if (rc != CLS_OK)
        goto fail;
      br_consume(&r, avail);
      continue;
    }
    d = br_data(&r);
    if (is_cand_start(d[0])) {
      if (opts->allow_pcap && d[0] != 0x0au) {
        rc = try_detect_pcap(&r, opts, &matched);
        if (rc != CLS_OK)
          goto fail;
      } else if (opts->allow_pcapng && d[0] == 0x0au) {
        rc = try_detect_ng(&r, opts, &matched);
        if (rc != CLS_OK)
          goto fail;
      }
      if (matched) {
        d = br_data(&r);
        if (opts->allow_pcap && d[0] != 0x0au &&
            pcap_magic_kind(d, NULL)) {
          rc = process_pcap(&r, &w, opts);
        } else {
          rc = process_ng(&r, &w, opts);
        }
        if (rc != CLS_OK)
          goto fail;
        continue;
      }
    }

    d = br_data(&r);
    avail = br_avail(&r);
    k = 1;
    while (k < avail) {
      if (is_cand_start(d[k])) {
        if (k + 4u > avail) {
          if (!r.eof) {
            keep = avail - k;
            break;
          }
        } else if ((opts->allow_pcap && d[k] != 0x0au &&
                    pcap_magic_kind(d + k, NULL)) ||
                   (opts->allow_pcapng && d[k] == 0x0au &&
                    d[k + 1] == 0x0du && d[k + 2] == 0x0du &&
                    d[k + 3] == 0x0au)) {
          break;
        }
      }
      k++;
    }
    if (k == avail && !r.eof)
      keep = (avail >= 3) ? 3 : avail;
    take = (k < avail && keep == 0) ? k : (avail - keep);
    if (take == 0)
      take = 1;
    rc = emit_literal_chunks(&w, d, take);
    if (rc != CLS_OK)
      goto fail;
    br_consume(&r, take);
  }

  w_u8(&w, REC_EOF);
  w_flush(&w);
  if (w.err != CLS_OK) {
    rc = w.err;
    goto fail;
  }
  free(r.buf);
  return CLS_OK;

fail:
  free(r.buf);
  return rc;
}

/* ------------------------------------------------------------------------- */
/* Decoding helpers                                                          */
/* ------------------------------------------------------------------------- */

static int read_group_flags(Rd *r, const uint64_t *pairs, size_t np,
                            uint8_t **flags_out, size_t *g_out) {
  size_t ng = 0;
  size_t i = 0;
  size_t g = 0;
  uint8_t *flags;
  GroupSpan gs;
  *flags_out = NULL;
  *g_out = 0;
  while (group_next(pairs, np, &i, &gs))
    ng++;
  if (ng == 0)
    return CLS_OK;
  flags = (uint8_t *)malloc(ng);
  if (!flags)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  i = 0;
  while (group_next(pairs, np, &i, &gs)) {
    uint8_t f = 0;
    int rc = rd_u8(r, &f);
    if (rc != CLS_OK) {
      free(flags);
      return rc;
    }
    if (f > 1u) {
      free(flags);
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    flags[g++] = f;
  }
  *flags_out = flags;
  *g_out = ng;
  return CLS_OK;
}

static int scatter_groups(Rd *r, uint8_t *raw, const uint32_t *offs,
                          const uint64_t *pairs, size_t np,
                          const uint8_t *flags) {
  size_t i = 0;
  size_t g = 0;
  GroupSpan gs;
  while (group_next(pairs, np, &i, &gs)) {
    uint8_t f = flags[g++];
    if (f == 0u) {
      size_t j;
      for (j = gs.start; j < gs.start + gs.count; j++) {
        uint32_t idx = (uint32_t)(pairs[j] & 0xffffffffu);
        int rc = rd_get(r, raw + offs[idx], gs.key);
        if (rc != CLS_OK)
          return rc;
      }
    } else {
      uint32_t b;
      for (b = 0; b < gs.key; b++) {
        size_t j;
        for (j = gs.start; j < gs.start + gs.count; j++) {
          uint32_t idx = (uint32_t)(pairs[j] & 0xffffffffu);
          uint8_t v = 0;
          int rc = rd_u8(r, &v);
          if (rc != CLS_OK)
            return rc;
          raw[offs[idx] + b] = v;
        }
      }
    }
  }
  return CLS_OK;
}

static int scatter_field(Rd *r, uint8_t *raw, const uint32_t *offs,
                         const uint32_t *keys, size_t n) {
  uint64_t *pairs = NULL;
  uint8_t *flags = NULL;
  size_t np = 0, ng = 0;
  int rc = build_pairs(keys, n, &pairs, &np);
  if (rc == CLS_OK)
    rc = read_group_flags(r, pairs, np, &flags, &ng);
  if (rc == CLS_OK)
    rc = scatter_groups(r, raw, offs, pairs, np, flags);
  free(pairs);
  free(flags);
  return rc;
}

static int pcap_cols_alloc(PcapCols *c, size_t n) {
  size_t stride = sizeof(uint64_t) + 5u * sizeof(uint32_t);
  uint8_t *p;
  memset(c, 0, sizeof(*c));
  if (n == 0 || n > (size_t)-1 / stride)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  p = (uint8_t *)calloc(n, stride);
  if (!p)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  c->mem = p;
  c->ts = (uint64_t *)(void *)p;
  p += n * sizeof(uint64_t);
  c->incl = (uint32_t *)(void *)p;
  p += n * sizeof(uint32_t);
  c->orig = (uint32_t *)(void *)p;
  p += n * sizeof(uint32_t);
  c->hlen = (uint32_t *)(void *)p;
  p += n * sizeof(uint32_t);
  c->plen = (uint32_t *)(void *)p;
  p += n * sizeof(uint32_t);
  c->off = (uint32_t *)(void *)p;
  return CLS_OK;
}

static void pcap_cols_free(PcapCols *c) {
  free(c->mem);
  memset(c, 0, sizeof(*c));
}

static int ng_cols_alloc(NgCols *c, size_t n) {
  size_t stride = sizeof(uint64_t) + 8u * sizeof(uint32_t);
  uint8_t *p;
  memset(c, 0, sizeof(*c));
  if (n == 0 || n > (size_t)-1 / stride)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  p = (uint8_t *)calloc(n, stride);
  if (!p)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  c->mem = p;
  c->ts = (uint64_t *)(void *)p;
  p += n * sizeof(uint64_t);
  c->iface = (uint32_t *)(void *)p;
  p += n * sizeof(uint32_t);
  c->optlen = (uint32_t *)(void *)p;
  p += n * sizeof(uint32_t);
  c->caplen = (uint32_t *)(void *)p;
  p += n * sizeof(uint32_t);
  c->orig = (uint32_t *)(void *)p;
  p += n * sizeof(uint32_t);
  c->off = (uint32_t *)(void *)p;
  p += n * sizeof(uint32_t);
  c->poff = (uint32_t *)(void *)p;
  p += n * sizeof(uint32_t);
  c->padoff = (uint32_t *)(void *)p;
  p += n * sizeof(uint32_t);
  c->optoff = (uint32_t *)(void *)p;
  return CLS_OK;
}

static void ng_cols_free(NgCols *c) {
  free(c->mem);
  memset(c, 0, sizeof(*c));
}

static int decode_pcap_record(Rd *r, CLS_CALLBACK cb, void *inst,
                              uint64_t raw_cap) {
  uint32_t crc_field, raw_len;
  uint8_t flags;
  int rc;
  int be, has_hdr, plain;
  uint8_t hdr[24];
  uint64_t nv = 0;
  size_t n;
  PcapCols c;
  uint8_t *raw = NULL;
  size_t i;

  memset(&c, 0, sizeof(c));

  rc = r_rec_head(r, 0x07u, raw_cap, &crc_field, &raw_len, &flags);
  if (rc != CLS_OK)
    return rc;
  has_hdr = (flags & FLAG_HAS_HDR) ? 1 : 0;
  be = (flags & FLAG_BIG_ENDIAN) ? 1 : 0;
  plain = (flags & FLAG_PLAIN) ? 1 : 0;

  if (has_hdr) {
    int mb = 0;
    rc = rd_get(r, hdr, 24);
    if (rc != CLS_OK)
      return rc;
    if (!pcap_magic_kind(hdr, &mb) || mb != be)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (!validate_pcap_hdr(hdr, be, NULL, NULL))
      return CLS_ERROR_BAD_COMPRESSED_DATA;
  }

  rc = rd_varint(r, &nv);
  if (rc != CLS_OK)
    return rc;
  if (nv == 0 || nv > (uint64_t)PCAP_MAX_REC_PKTS ||
      nv > (uint64_t)(raw_len / 16u))
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  n = (size_t)nv;

  rc = pcap_cols_alloc(&c, n);
  if (rc != CLS_OK)
    goto done;
  rc = pcap_meta_read(r, &c, n, plain, has_hdr ? 24ull : 0ull, raw_len);
  if (rc != CLS_OK)
    goto done;

  raw = (uint8_t *)malloc(raw_len);
  if (!raw) {
    rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
    goto done;
  }
  {
    uint64_t pos = 0;
    if (has_hdr) {
      memcpy(raw, hdr, 24);
      pos = 24;
    }
    for (i = 0; i < n; i++) {
      c.off[i] = (uint32_t)pos;
      write_pcap_pkt_hdr(raw + pos, be, c.ts[i], c.incl[i], c.orig[i]);
      pos += 16ull + c.incl[i];
    }
    if (pos != (uint64_t)raw_len)
      goto bad;
  }

  if (plain) {
    for (i = 0; i < n; i++) {
      rc = rd_get(r, raw + c.off[i] + 16u, c.incl[i]);
      if (rc != CLS_OK)
        goto done;
    }
  } else {
    uint32_t *offs = (uint32_t *)malloc(n * sizeof(uint32_t));
    if (!offs) {
      rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
      goto done;
    }
    for (i = 0; i < n; i++)
      offs[i] = c.off[i] + 16u;
    rc = scatter_field(r, raw, offs, c.hlen, n);
    if (rc == CLS_OK) {
      for (i = 0; i < n; i++)
        offs[i] = c.off[i] + 16u + c.hlen[i];
      rc = scatter_field(r, raw, offs, c.plen, n);
    }
    free(offs);
    if (rc != CLS_OK)
      goto done;
  }

  rc = emit_decoded(cb, inst, raw, raw_len, crc_field);
  goto done;

bad:
  rc = CLS_ERROR_BAD_COMPRESSED_DATA;
done:
  pcap_cols_free(&c);
  free(raw);
  return rc;
}

static int decode_ng_record(Rd *r, CLS_CALLBACK cb, void *inst,
                            uint64_t raw_cap) {
  uint32_t crc_field, raw_len;
  uint8_t flags;
  int rc;
  int be, plain;
  uint64_t nv = 0;
  size_t n;
  uint8_t *kind = NULL;
  NgCols c;
  uint8_t *raw = NULL;
  uint64_t total = 0;
  size_t i;

  memset(&c, 0, sizeof(c));

  rc = r_rec_head(r, 0x06u, raw_cap, &crc_field, &raw_len, &flags);
  if (rc != CLS_OK)
    return rc;
  be = (flags & FLAG_BIG_ENDIAN) ? 1 : 0;
  plain = (flags & FLAG_PLAIN) ? 1 : 0;

  rc = rd_varint(r, &nv);
  if (rc != CLS_OK)
    return rc;
  if (nv == 0 || nv > (uint64_t)PCAP_MAX_REC_PKTS ||
      nv > (uint64_t)(raw_len / 16u))
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  n = (size_t)nv;

  /* Read and validate kind bytes before allocating the larger columns. */
  kind = (uint8_t *)malloc(n);
  if (!kind) {
    rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
    goto done;
  }
  rc = rd_get(r, kind, n);
  if (rc != CLS_OK)
    goto done;
  for (i = 0; i < n; i++) {
    if (kind[i] > 2u)
      goto bad;
  }
  rc = ng_cols_alloc(&c, n);
  if (rc != CLS_OK)
    goto done;
  rc = ng_meta_read(r, &c, kind, n, raw_len);
  if (rc != CLS_OK)
    goto done;

  /* Block sizes and offsets */
  total = 0;
  for (i = 0; i < n; i++) {
    uint64_t blen;
    if (kind[i] == 0u) {
      if ((c.optlen[i] & 3u) != 0u)
        goto bad;
      blen = 32ull + (uint64_t)pad4_len(c.caplen[i]) + (uint64_t)c.optlen[i];
    } else {
      if (c.optlen[i] != 0u)
        goto bad;
      blen = 16ull + (uint64_t)pad4_len(c.caplen[i]);
    }
    if (total + blen > (uint64_t)raw_len || blen > 0xffffffffull)
      goto bad;
    c.off[i] = (uint32_t)total;
    if (kind[i] == 0u) {
      c.poff[i] = c.off[i] + 28u;
      c.padoff[i] = c.poff[i] + c.caplen[i];
      c.optoff[i] = c.off[i] + 28u + pad4_len(c.caplen[i]);
    } else {
      c.poff[i] = c.off[i] + 12u;
      c.padoff[i] = c.poff[i] + c.caplen[i];
      c.optoff[i] = c.off[i];
    }
    total += blen;
  }
  if (total != (uint64_t)raw_len)
    goto bad;

  raw = (uint8_t *)malloc(raw_len);
  if (!raw) {
    rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
    goto done;
  }
  /* Write fixed fields */
  for (i = 0; i < n; i++) {
    uint32_t payend = c.poff[i] + c.caplen[i];
    uint8_t *bp = raw + c.off[i];
    uint64_t blen = (uint64_t)payend +
                    (uint64_t)(pad4_len(c.caplen[i]) - c.caplen[i]) +
                    (uint64_t)(kind[i] == 0u ? c.optlen[i] : 0u) +
                    4ull - (uint64_t)c.off[i];
    if (kind[i] == 0u) {
      wr32e(bp, 6u, be);
      wr32e(bp + 4u, (uint32_t)blen, be);
      wr32e(bp + 8u, c.iface[i], be);
      wr32e(bp + 12u, (uint32_t)(c.ts[i] >> 32), be);
      wr32e(bp + 16u, (uint32_t)c.ts[i], be);
      wr32e(bp + 20u, c.caplen[i], be);
      wr32e(bp + 24u, c.orig[i], be);
    } else {
      wr32e(bp, 3u, be);
      wr32e(bp + 4u, (uint32_t)blen, be);
      wr32e(bp + 8u, kind[i] == 1u ? c.caplen[i] : c.orig[i], be);
    }
    wr32e(raw + c.off[i] + (uint32_t)blen - 4u, (uint32_t)blen, be);
  }
  /* pad bytes */
  for (i = 0; i < n; i++) {
    uint32_t pad = pad4_len(c.caplen[i]) - c.caplen[i];
    if (pad > 0u) {
      rc = rd_get(r, raw + c.padoff[i], pad);
      if (rc != CLS_OK)
        goto done;
    }
  }
  /* option bytes */
  for (i = 0; i < n; i++) {
    if (kind[i] == 0u && c.optlen[i] > 0u) {
      rc = rd_get(r, raw + c.optoff[i], c.optlen[i]);
      if (rc != CLS_OK)
        goto done;
    }
  }
  /* payloads */
  if (plain) {
    for (i = 0; i < n; i++) {
      rc = rd_get(r, raw + c.poff[i], c.caplen[i]);
      if (rc != CLS_OK)
        goto done;
    }
  } else {
    rc = scatter_field(r, raw, c.poff, c.caplen, n);
    if (rc != CLS_OK)
      goto done;
  }

  rc = emit_decoded(cb, inst, raw, raw_len, crc_field);
  goto done;

bad:
  rc = CLS_ERROR_BAD_COMPRESSED_DATA;
done:
  free(kind);
  ng_cols_free(&c);
  free(raw);
  return rc;
}

static int cls_decompress(CLS_CALLBACK callback, void *instance,
                          uint64_t raw_cap) {
  Rd r;
  uint8_t hdr[8];
  int rc;

  memset(&r, 0, sizeof(r));
  r.cb = callback;
  r.inst = instance;
  rc = rd_get(&r, hdr, 8);
  if (rc != CLS_OK)
    return rc;
  if (hdr[0] != (uint8_t)PCPP_HDR0 || hdr[1] != (uint8_t)PCPP_HDR1 ||
      hdr[2] != (uint8_t)PCPP_HDR2 || hdr[3] != (uint8_t)PCPP_HDR3 ||
      hdr[4] != PCPP_VERSION || hdr[5] != 0 || hdr[6] != 0 || hdr[7] != 0)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  for (;;) {
    uint8_t tag = 0;
    rc = rd_u8(&r, &tag);
    if (rc != CLS_OK)
      return rc;
    if (tag == REC_EOF) {
      int extra;
      if (r.pos < r.len)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      extra = callback(instance, CLS_PARTIAL_READ, hdr, 1);
      if (extra < 0)
        return extra;
      if (extra != 0)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      return CLS_OK;
    }
    if (tag == REC_LITERAL) {
      uint32_t len = 0;
      rc = rd_le32(&r, &len);
      if (rc != CLS_OK)
        return rc;
      if (len > PCAP_MAX_LIT)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      rc = stream_write_literal(callback, instance, &r, len);
      if (rc != CLS_OK)
        return rc;
      continue;
    }
    if (tag == REC_PCAP) {
      rc = decode_pcap_record(&r, callback, instance, raw_cap);
      if (rc != CLS_OK)
        return rc;
      continue;
    }
    if (tag == REC_PCAPNG) {
      rc = decode_ng_record(&r, callback, instance, raw_cap);
      if (rc != CLS_OK)
        return rc;
      continue;
    }
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }
}

/* ------------------------------------------------------------------------- */
/* CLS v0.10/v0.11 entry                                                     */
/* ------------------------------------------------------------------------- */

static int do_probe(CLS_CALLBACK callback, void *instance) {
  uint8_t buf[32];
  int got = 0;
  while (got < (int)sizeof(buf)) {
    int n = callback(instance, CLS_PARTIAL_READ, buf + got, (int)sizeof(buf) - got);
    if (n == CLS_ERROR_NOT_IMPLEMENTED && got == 0) {
      n = callback(instance, CLS_FULL_READ, buf, (int)sizeof(buf));
      if (n < 0)
        return n;
      got = n;
      break;
    }
    if (n < 0)
      return n;
    if (n == 0)
      break;
    got += n;
  }
  if (got >= 24) {
    int be = 0;
    if (pcap_magic_kind(buf, &be))
      return 95;
  }
  if (got >= 12 && is_shb_magic(buf)) {
    const uint8_t *bom = buf + 8;
    if ((bom[0] == 0x4Du && bom[1] == 0x3Cu && bom[2] == 0x2Bu && bom[3] == 0x1Au) ||
        (bom[0] == 0x1Au && bom[1] == 0x2Bu && bom[2] == 0x3Cu && bom[3] == 0x4Du)) {
      return 95;
    }
  }
  return 0;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  PcapOpts opts;
  int rc;

  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"pcap.stream", 0);
    callback(instance, CLS_VERSION, (void *)"1.0.0", 0);
    (void)callback(instance, CLS_DESC, (void *)"Lossless PCAP/PCAPNG packet preprocessor", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mpcap[:b=256k..128m][:min=n][:split|plain|transpose|pcap|pcapng]", 0);
    callback(instance, CLS_THREAD_SAFE, NULL, 1);
    rc = callback(instance, CLS_STREAM_MODE, NULL,
                  CLS_MODE_STREAMING | CLS_MODE_DETERMINISTIC);
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;
    return CLS_OK;
  case CLS_PROBE:
    return do_probe(callback, instance);
  case CLS_DONE:
  case CLS_FLUSH:
    return CLS_OK;
  case CLS_PREPARE_METHOD: {
    uint64_t cap64;
    rc = load_params(callback, instance, &opts);
    if (rc != CLS_OK)
      return rc;
    cap64 = effective_buffer(&opts);
    callback(instance, CLS_MEMORY, NULL, (int)(cap64 * 2ull));
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL,
             (int)((uint64_t)opts.blk_size * 4ull + 8ull * 1024ull * 1024ull));
    callback(instance, CLS_BLOCK, NULL, (int)opts.blk_size);
    callback(instance, CLS_EXPAND_DATA, NULL, 1);
    return CLS_OK;
  }
  case CLS_COMPRESS:
    rc = load_params(callback, instance, &opts);
    if (rc != CLS_OK)
      return rc;
    return cls_compress(callback, instance, &opts);
  case CLS_DECOMPRESS:
    rc = load_params(callback, instance, &opts);
    if (rc != CLS_OK)
      return rc;
    return cls_decompress(callback, instance, effective_buffer(&opts));
  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
