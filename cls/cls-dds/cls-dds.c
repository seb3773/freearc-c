/*
 * cls-dds.c - Pure C99 CLS v0.10 bit-exact DDS BC1-BC7 precompressor.
 *
 * Scans a byte stream for DDS containers (legacy FourCC and DX10), splits
 * BC1..BC5 blocks into homogeneous planes so a following LZMA/Zstd stage
 * sees long endpoint and index runs, and wraps the result in a DDSP v1
 * container. BC6H and BC7 keep the same 16-byte block size: mode prefixes
 * are stored first, then remaining bits are regrouped by mode (bit-planes
 * or field streams with endpoint delta). Headers, uncompressed DDS, non-DDS
 * bytes, and trailing bytes are copied verbatim.
 *
 * Thread-safe: CLS_THREAD_SAFE = 1, no mutable globals.
 * The CRC-32 stored in each REC_DDS record is IEEE CRC-32 of the original
 * block bytes (the reconstructed raw payload), not of the transformed bytes.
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

#define DDSP_MAGIC_0 'D'
#define DDSP_MAGIC_1 'D'
#define DDSP_MAGIC_2 'S'
#define DDSP_MAGIC_3 'P'
#define DDSP_VERSION 2u
#define DDSP_VERSION_MIN 1u

#define REC_LITERAL 0x00u
#define REC_DDS     0x01u
#define REC_EOF     0xFFu

#define BC_BC1 0
#define BC_BC2 1
#define BC_BC3 2
#define BC_BC4 3
#define BC_BC5 4
#define BC_BC6 5
#define BC_BC7 6
#define BC_COUNT 7

#define MODE_SPLIT    0 /* structured planes, endpoints stored as-is */
#define MODE_DELTA    1 /* structured planes + reversible endpoint delta */
#define MODE_BYTES    2 /* full byte-plane transpose of each block */
#define MODE_AUTO     3 /* pick raw / split / delta / bytesplit per plane */

/*
 * Endpoint delta is the default. Measured against plain split and byte-plane
 * transpose on gradient, photo-like, and noisy BC1..BC5 (see README.md):
 * delta produced the best ratio and the inverse is a few wrapping adds, so
 * decode cost stays negligible next to LZMA or Zstd. Override with nodelta
 * or bytesplit.
 */
#define DDSP_DEFAULT_MODE MODE_AUTO

#define DDSP_MIN_BLK (256u * 1024u)
#define DDSP_MAX_BLK (128u * 1024u * 1024u)
#define DDSP_DEF_BLK (16u * 1024u * 1024u)
#define DDSP_DEF_MIN 256u
#define DDSP_MIN_MIN 64u
#define DDSP_MAX_MIN (1024u * 1024u)

#define DDSP_MAX_PAYLOAD (128u * 1024u * 1024u)
#define DDSP_MAX_LIT     (4u * 1024u * 1024u)
#define DDSP_MAX_MIP     32u
#define DDSP_MAX_DIM     65535u
/* Known-size surfaces larger than the scan window are copied, not held. */
#define DDSP_MAX_STREAM (1024ull * 1024ull * 1024ull)

#define DDS_REJECT  0
#define DDS_NEED    1
#define DDS_LITERAL 2
#define DDS_XFORM   3

static const uint32_t DDSP_CRC_TABLE[256] = {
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

typedef struct DdsOpts {
  int mode;
  uint32_t blk_size;
  uint32_t min_bytes;
  int allow[BC_COUNT];
  int has_raw;
  int raw_bc;
} DdsOpts;

typedef struct DdsInfo {
  int kind;
  size_t hdr_len;
  size_t payload;
  size_t total;
  uint32_t num_blocks;
  int bc;
  int block_bytes;
  uint32_t width;
  uint32_t height;
  uint32_t depth;
  uint32_t mips;
  uint32_t slices;
} DdsInfo;

static uint32_t read_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static void write_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static int fourcc_is(const uint8_t *p, char a, char b, char c, char d) {
  return p[0] == (uint8_t)a && p[1] == (uint8_t)b && p[2] == (uint8_t)c &&
         p[3] == (uint8_t)d;
}

static int bitcount32(uint32_t x) {
  int n = 0;
  while (x) {
    n += (int)(x & 1u);
    x >>= 1;
  }
  return n;
}

static int block_bytes_of(int bc) {
  if (bc == BC_BC1 || bc == BC_BC4)
    return 8;
  if (bc == BC_BC2 || bc == BC_BC3 || bc == BC_BC5 || bc == BC_BC6 || bc == BC_BC7)
    return 16;
  return 0;
}

static uint32_t crc32_ieee(const uint8_t *data, size_t len) {
  uint32_t crc = 0xFFFFFFFFu;
  size_t i;
  for (i = 0; i < len; i++) {
    crc = DDSP_CRC_TABLE[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
  }
  return crc ^ 0xFFFFFFFFu;
}

static int parse_size_u32(const char *s, uint32_t lo, uint32_t hi, uint32_t *out,
                          int bare_small_is_mib) {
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

static int parse_raw_bc(const char *s) {
  if (strcmp(s, "bc1") == 0)
    return BC_BC1;
  if (strcmp(s, "bc2") == 0)
    return BC_BC2;
  if (strcmp(s, "bc3") == 0)
    return BC_BC3;
  if (strcmp(s, "bc4") == 0)
    return BC_BC4;
  if (strcmp(s, "bc5") == 0)
    return BC_BC5;
  if (strcmp(s, "bc6") == 0 || strcmp(s, "bc6h") == 0)
    return BC_BC6;
  if (strcmp(s, "bc7") == 0)
    return BC_BC7;
  return -1;
}

static int parse_opts(const char *param_str, DdsOpts *opts) {
  int i;
  opts->mode = DDSP_DEFAULT_MODE;
  opts->blk_size = DDSP_DEF_BLK;
  opts->min_bytes = DDSP_DEF_MIN;
  for (i = 0; i < BC_COUNT; i++)
    opts->allow[i] = 1;
  opts->has_raw = 0;
  opts->raw_bc = BC_BC1;

  if (!param_str || !param_str[0])
    return 1;

  {
    char copy[CLS_MAX_PARAMSTR_SIZE];
    size_t plen = strlen(param_str);
    char *p;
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

      if (strcmp(tok, "delta") == 0) {
        opts->mode = MODE_DELTA;
      } else if (strcmp(tok, "nodelta") == 0) {
        opts->mode = MODE_SPLIT;
      } else if (strcmp(tok, "bytesplit") == 0 || strcmp(tok, "byte") == 0) {
        opts->mode = MODE_BYTES;
      } else if (strcmp(tok, "auto") == 0) {
        opts->mode = MODE_AUTO;
      } else if (strncmp(tok, "b=", 2) == 0) {
        if (!parse_size_u32(tok + 2, DDSP_MIN_BLK, DDSP_MAX_BLK, &opts->blk_size, 1))
          return 0;
      } else if (strncmp(tok, "min=", 4) == 0) {
        if (!parse_size_u32(tok + 4, DDSP_MIN_MIN, DDSP_MAX_MIN, &opts->min_bytes, 0))
          return 0;
      } else if (strncmp(tok, "raw=", 4) == 0) {
        int bc = parse_raw_bc(tok + 4);
        if (bc < 0)
          return 0;
        opts->has_raw = 1;
        opts->raw_bc = bc;
      } else if (strcmp(tok, "bc1") == 0) {
        opts->allow[BC_BC1] = 1;
      } else if (strcmp(tok, "nobc1") == 0) {
        opts->allow[BC_BC1] = 0;
      } else if (strcmp(tok, "bc2") == 0) {
        opts->allow[BC_BC2] = 1;
      } else if (strcmp(tok, "nobc2") == 0) {
        opts->allow[BC_BC2] = 0;
      } else if (strcmp(tok, "bc3") == 0) {
        opts->allow[BC_BC3] = 1;
      } else if (strcmp(tok, "nobc3") == 0) {
        opts->allow[BC_BC3] = 0;
      } else if (strcmp(tok, "bc4") == 0) {
        opts->allow[BC_BC4] = 1;
      } else if (strcmp(tok, "nobc4") == 0) {
        opts->allow[BC_BC4] = 0;
      } else if (strcmp(tok, "bc5") == 0) {
        opts->allow[BC_BC5] = 1;
      } else if (strcmp(tok, "nobc5") == 0) {
        opts->allow[BC_BC5] = 0;
      } else if (strcmp(tok, "bc6") == 0 || strcmp(tok, "bc6h") == 0) {
        opts->allow[BC_BC6] = 1;
      } else if (strcmp(tok, "nobc6") == 0 || strcmp(tok, "nobc6h") == 0) {
        opts->allow[BC_BC6] = 0;
      } else if (strcmp(tok, "bc7") == 0) {
        opts->allow[BC_BC7] = 1;
      } else if (strcmp(tok, "nobc7") == 0) {
        opts->allow[BC_BC7] = 0;
      } else {
        return 0;
      }
    }
  }

  if (opts->has_raw && !opts->allow[opts->raw_bc])
    return 0;
  return 1;
}

static int load_params(CLS_CALLBACK callback, void *instance, DdsOpts *opts) {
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

/* ------------------------------------------------------------------------- */
/* Block transforms                                                          */
/* ------------------------------------------------------------------------- */

static void gather_bytes(const uint8_t *src, uint32_t n, uint32_t stride,
                         uint32_t off, uint32_t width, uint8_t *dst) {
  uint32_t i;
  for (i = 0; i < n; i++)
    memcpy(dst + (size_t)i * width, src + (size_t)i * stride + off, width);
}

static void scatter_bytes(const uint8_t *src, uint32_t n, uint32_t width,
                          uint8_t *dst, uint32_t stride, uint32_t off) {
  uint32_t i;
  for (i = 0; i < n; i++)
    memcpy(dst + (size_t)i * stride + off, src + (size_t)i * width, width);
}

static void split_byte_planes(const uint8_t *src, uint8_t *dst, uint32_t n,
                              uint32_t bsz) {
  uint32_t b, i;
  for (b = 0; b < bsz; b++) {
    uint8_t *plane = dst + (size_t)b * n;
    for (i = 0; i < n; i++)
      plane[i] = src[(size_t)i * bsz + b];
  }
}

static void join_byte_planes(const uint8_t *src, uint8_t *dst, uint32_t n,
                             uint32_t bsz) {
  uint32_t b, i;
  for (b = 0; b < bsz; b++) {
    const uint8_t *plane = src + (size_t)b * n;
    for (i = 0; i < n; i++)
      dst[(size_t)i * bsz + b] = plane[i];
  }
}

#include "cls-dds-bc67.inc"

static void rgb565_delta_forward(uint8_t *plane, uint32_t n) {
  int pr = 0, pg = 0, pb = 0;
  uint32_t i;
  for (i = 0; i < n; i++) {
    uint16_t v = (uint16_t)plane[i * 2u] | ((uint16_t)plane[i * 2u + 1u] << 8);
    int r = (v >> 11) & 31;
    int g = (v >> 5) & 63;
    int b = v & 31;
    int dr = (r - pr) & 31;
    int dg = (g - pg) & 63;
    int db = (b - pb) & 31;
    uint16_t d = (uint16_t)((dr << 11) | (dg << 5) | db);
    plane[i * 2u] = (uint8_t)(d & 0xFFu);
    plane[i * 2u + 1u] = (uint8_t)(d >> 8);
    pr = r;
    pg = g;
    pb = b;
  }
}

static void rgb565_delta_inverse(uint8_t *plane, uint32_t n) {
  int pr = 0, pg = 0, pb = 0;
  uint32_t i;
  for (i = 0; i < n; i++) {
    uint16_t d = (uint16_t)plane[i * 2u] | ((uint16_t)plane[i * 2u + 1u] << 8);
    int dr = (d >> 11) & 31;
    int dg = (d >> 5) & 63;
    int db = d & 31;
    int r = (pr + dr) & 31;
    int g = (pg + dg) & 63;
    int b = (pb + db) & 31;
    uint16_t v = (uint16_t)((r << 11) | (g << 5) | b);
    plane[i * 2u] = (uint8_t)(v & 0xFFu);
    plane[i * 2u + 1u] = (uint8_t)(v >> 8);
    pr = r;
    pg = g;
    pb = b;
  }
}

static void u8_delta_forward(uint8_t *plane, uint32_t n) {
  uint8_t prev = 0;
  uint32_t i;
  for (i = 0; i < n; i++) {
    uint8_t v = plane[i];
    plane[i] = (uint8_t)(v - prev);
    prev = v;
  }
}

static void u8_delta_inverse(uint8_t *plane, uint32_t n) {
  uint8_t prev = 0;
  uint32_t i;
  for (i = 0; i < n; i++) {
    prev = (uint8_t)(prev + plane[i]);
    plane[i] = prev;
  }
}

static void split_structured(int bc, const uint8_t *src, uint8_t *dst, uint32_t n) {
  uint32_t stride = (uint32_t)block_bytes_of(bc);
  if (bc == BC_BC1) {
    gather_bytes(src, n, stride, 0, 2, dst);
    gather_bytes(src, n, stride, 2, 2, dst + (size_t)2u * n);
    gather_bytes(src, n, stride, 4, 4, dst + (size_t)4u * n);
  } else if (bc == BC_BC2) {
    gather_bytes(src, n, stride, 0, 8, dst);
    gather_bytes(src, n, stride, 8, 2, dst + (size_t)8u * n);
    gather_bytes(src, n, stride, 10, 2, dst + (size_t)10u * n);
    gather_bytes(src, n, stride, 12, 4, dst + (size_t)12u * n);
  } else if (bc == BC_BC3) {
    gather_bytes(src, n, stride, 0, 1, dst);
    gather_bytes(src, n, stride, 1, 1, dst + n);
    gather_bytes(src, n, stride, 2, 6, dst + (size_t)2u * n);
    gather_bytes(src, n, stride, 8, 2, dst + (size_t)8u * n);
    gather_bytes(src, n, stride, 10, 2, dst + (size_t)10u * n);
    gather_bytes(src, n, stride, 12, 4, dst + (size_t)12u * n);
  } else if (bc == BC_BC4) {
    gather_bytes(src, n, stride, 0, 1, dst);
    gather_bytes(src, n, stride, 1, 1, dst + n);
    gather_bytes(src, n, stride, 2, 6, dst + (size_t)2u * n);
  } else {
    gather_bytes(src, n, stride, 0, 1, dst);
    gather_bytes(src, n, stride, 1, 1, dst + n);
    gather_bytes(src, n, stride, 2, 6, dst + (size_t)2u * n);
    gather_bytes(src, n, stride, 8, 1, dst + (size_t)8u * n);
    gather_bytes(src, n, stride, 9, 1, dst + (size_t)9u * n);
    gather_bytes(src, n, stride, 10, 6, dst + (size_t)10u * n);
  }
}

static void join_structured(int bc, const uint8_t *src, uint8_t *dst, uint32_t n) {
  uint32_t stride = (uint32_t)block_bytes_of(bc);
  if (bc == BC_BC1) {
    scatter_bytes(src, n, 2, dst, stride, 0);
    scatter_bytes(src + (size_t)2u * n, n, 2, dst, stride, 2);
    scatter_bytes(src + (size_t)4u * n, n, 4, dst, stride, 4);
  } else if (bc == BC_BC2) {
    scatter_bytes(src, n, 8, dst, stride, 0);
    scatter_bytes(src + (size_t)8u * n, n, 2, dst, stride, 8);
    scatter_bytes(src + (size_t)10u * n, n, 2, dst, stride, 10);
    scatter_bytes(src + (size_t)12u * n, n, 4, dst, stride, 12);
  } else if (bc == BC_BC3) {
    scatter_bytes(src, n, 1, dst, stride, 0);
    scatter_bytes(src + n, n, 1, dst, stride, 1);
    scatter_bytes(src + (size_t)2u * n, n, 6, dst, stride, 2);
    scatter_bytes(src + (size_t)8u * n, n, 2, dst, stride, 8);
    scatter_bytes(src + (size_t)10u * n, n, 2, dst, stride, 10);
    scatter_bytes(src + (size_t)12u * n, n, 4, dst, stride, 12);
  } else if (bc == BC_BC4) {
    scatter_bytes(src, n, 1, dst, stride, 0);
    scatter_bytes(src + n, n, 1, dst, stride, 1);
    scatter_bytes(src + (size_t)2u * n, n, 6, dst, stride, 2);
  } else {
    scatter_bytes(src, n, 1, dst, stride, 0);
    scatter_bytes(src + n, n, 1, dst, stride, 1);
    scatter_bytes(src + (size_t)2u * n, n, 6, dst, stride, 2);
    scatter_bytes(src + (size_t)8u * n, n, 1, dst, stride, 8);
    scatter_bytes(src + (size_t)9u * n, n, 1, dst, stride, 9);
    scatter_bytes(src + (size_t)10u * n, n, 6, dst, stride, 10);
  }
}

static void delta_planes(int bc, uint8_t *buf, uint32_t n, int inverse) {
  if (bc == BC_BC1 || bc == BC_BC2) {
    uint8_t *c0 = buf + ((bc == BC_BC2) ? (size_t)8u * n : 0u);
    uint8_t *c1 = c0 + (size_t)2u * n;
    if (inverse) {
      rgb565_delta_inverse(c0, n);
      rgb565_delta_inverse(c1, n);
    } else {
      rgb565_delta_forward(c0, n);
      rgb565_delta_forward(c1, n);
    }
  } else if (bc == BC_BC3) {
    if (inverse) {
      u8_delta_inverse(buf, n);
      u8_delta_inverse(buf + n, n);
      rgb565_delta_inverse(buf + (size_t)8u * n, n);
      rgb565_delta_inverse(buf + (size_t)10u * n, n);
    } else {
      u8_delta_forward(buf, n);
      u8_delta_forward(buf + n, n);
      rgb565_delta_forward(buf + (size_t)8u * n, n);
      rgb565_delta_forward(buf + (size_t)10u * n, n);
    }
  } else if (bc == BC_BC4) {
    if (inverse) {
      u8_delta_inverse(buf, n);
      u8_delta_inverse(buf + n, n);
    } else {
      u8_delta_forward(buf, n);
      u8_delta_forward(buf + n, n);
    }
  } else {
    if (inverse) {
      u8_delta_inverse(buf, n);
      u8_delta_inverse(buf + n, n);
      u8_delta_inverse(buf + (size_t)8u * n, n);
      u8_delta_inverse(buf + (size_t)9u * n, n);
    } else {
      u8_delta_forward(buf, n);
      u8_delta_forward(buf + n, n);
      u8_delta_forward(buf + (size_t)8u * n, n);
      u8_delta_forward(buf + (size_t)9u * n, n);
    }
  }
}

/* Forward: raw blocks -> transformed. Inverse: transformed -> raw blocks. */
static void xform_blocks(int bc, int mode, int inverse, const uint8_t *src,
                         uint8_t *dst, uint32_t n) {
  int bsz = block_bytes_of(bc);
  if (bc == BC_BC6 || bc == BC_BC7) {
    (void)xform_bc67(bc, mode, inverse, src, dst, n, 0);
    return;
  }
  if (mode == MODE_BYTES) {
    if (inverse)
      join_byte_planes(src, dst, n, (uint32_t)bsz);
    else
      split_byte_planes(src, dst, n, (uint32_t)bsz);
    return;
  }
  if (!inverse) {
    split_structured(bc, src, dst, n);
    if (mode == MODE_DELTA)
      delta_planes(bc, dst, n, 0);
    return;
  }
  /* Inverse delta needs a side buffer; callers use xform_blocks_safe(). */
  join_structured(bc, src, dst, n);
  (void)bsz;
}

/*
 * MODE_DELTA inverse currently joins in place through dst after copying src
 * into dst. join_structured() does not tolerate full overlap: each scatter
 * reads planes while writing interleaved blocks. Use a side buffer.
 */
static int xform_blocks_safe_w(int bc, int mode, int inverse, const uint8_t *src,
                               uint8_t *dst, uint32_t n, uint32_t blocks_wide) {
  int bsz = block_bytes_of(bc);
  size_t nbytes;
  if (bsz <= 0 || n == 0)
    return -1;
  nbytes = (size_t)n * (size_t)bsz;
  if (bc == BC_BC6 || bc == BC_BC7)
    return xform_bc67(bc, mode, inverse, src, dst, n, blocks_wide);
  if (mode == MODE_DELTA && inverse) {
    uint8_t *tmp = (uint8_t *)malloc(nbytes);
    if (!tmp)
      return -1;
    memcpy(tmp, src, nbytes);
    delta_planes(bc, tmp, n, 1);
    join_structured(bc, tmp, dst, n);
    free(tmp);
    return 0;
  }
  xform_blocks(bc, mode, inverse, src, dst, n);
  return 0;
}

/* ------------------------------------------------------------------------- */
/* DDS geometry                                                              */
/* ------------------------------------------------------------------------- */

static int calc_bc_bytes(uint32_t width, uint32_t height, uint32_t depth,
                         uint32_t mips, uint32_t slices, int block_bytes,
                         uint64_t *out_bytes, uint32_t *out_blocks) {
  uint64_t blocks = 0;
  uint32_t mw, mh, md, mip;
  if (width == 0 || height == 0 || depth == 0 || mips == 0 || slices == 0 ||
      block_bytes <= 0 || mips > DDSP_MAX_MIP)
    return 0;
  mw = width;
  mh = height;
  md = depth;
  for (mip = 0; mip < mips; mip++) {
    uint32_t bw = (mw + 3u) / 4u;
    uint32_t bh = (mh + 3u) / 4u;
    uint64_t add;
    if (bw == 0)
      bw = 1;
    if (bh == 0)
      bh = 1;
    if ((uint64_t)bw > UINT64_MAX / (uint64_t)bh)
      return 0;
    add = (uint64_t)bw * (uint64_t)bh;
    if (add > UINT64_MAX / (uint64_t)md)
      return 0;
    add *= (uint64_t)md;
    if (blocks > UINT64_MAX - add)
      return 0;
    blocks += add;
    mw = (mw > 1u) ? (mw >> 1) : 1u;
    mh = (mh > 1u) ? (mh >> 1) : 1u;
    md = (md > 1u) ? (md >> 1) : 1u;
  }
  if (blocks > UINT64_MAX / (uint64_t)slices)
    return 0;
  blocks *= (uint64_t)slices;
  if (blocks == 0 || blocks > 0xFFFFFFFFull)
    return 0;
  if (blocks > UINT64_MAX / (uint64_t)block_bytes)
    return 0;
  {
    uint64_t bytes = blocks * (uint64_t)block_bytes;
    if (bytes == 0 || bytes > (uint64_t)DDSP_MAX_PAYLOAD)
      return 0;
    *out_bytes = bytes;
    *out_blocks = (uint32_t)blocks;
  }
  return 1;
}

static int calc_raw_bytes(uint32_t width, uint32_t height, uint32_t depth,
                          uint32_t mips, uint32_t slices, uint32_t bpp,
                          uint64_t *out_bytes) {
  uint64_t total = 0;
  uint32_t mw, mh, md, mip;
  if (width == 0 || height == 0 || depth == 0 || mips == 0 || slices == 0 ||
      mips > DDSP_MAX_MIP)
    return 0;
  if (bpp != 8u && bpp != 16u && bpp != 24u && bpp != 32u)
    return 0;
  mw = width;
  mh = height;
  md = depth;
  for (mip = 0; mip < mips; mip++) {
    uint64_t row = ((uint64_t)mw * (uint64_t)bpp + 7ull) / 8ull;
    uint64_t plane;
    row = (row + 3ull) & ~3ull;
    if (row > UINT64_MAX / (uint64_t)mh)
      return 0;
    plane = row * (uint64_t)mh;
    if (plane > UINT64_MAX / (uint64_t)md)
      return 0;
    plane *= (uint64_t)md;
    if (total > UINT64_MAX - plane)
      return 0;
    total += plane;
    mw = (mw > 1u) ? (mw >> 1) : 1u;
    mh = (mh > 1u) ? (mh >> 1) : 1u;
    md = (md > 1u) ? (md >> 1) : 1u;
  }
  if (total > UINT64_MAX / (uint64_t)slices)
    return 0;
  total *= (uint64_t)slices;
  if (total == 0 || total > DDSP_MAX_STREAM)
    return 0;
  *out_bytes = total;
  return 1;
}

static int map_fourcc(const uint8_t *fcc, int *bc_out, int *unsupported_out) {
  *unsupported_out = 0;
  if (fourcc_is(fcc, 'D', 'X', 'T', '1')) {
    *bc_out = BC_BC1;
    return 1;
  }
  if (fourcc_is(fcc, 'D', 'X', 'T', '2') || fourcc_is(fcc, 'D', 'X', 'T', '3')) {
    *bc_out = BC_BC2;
    return 1;
  }
  if (fourcc_is(fcc, 'D', 'X', 'T', '4') || fourcc_is(fcc, 'D', 'X', 'T', '5')) {
    *bc_out = BC_BC3;
    return 1;
  }
  if (fourcc_is(fcc, 'A', 'T', 'I', '1') || fourcc_is(fcc, 'B', 'C', '4', 'U') ||
      fourcc_is(fcc, 'B', 'C', '4', 'S')) {
    *bc_out = BC_BC4;
    return 1;
  }
  if (fourcc_is(fcc, 'A', 'T', 'I', '2') || fourcc_is(fcc, 'B', 'C', '5', 'U') ||
      fourcc_is(fcc, 'B', 'C', '5', 'S')) {
    *bc_out = BC_BC5;
    return 1;
  }
  if (fourcc_is(fcc, 'D', 'X', '1', '0')) {
    *bc_out = -1;
    return 1;
  }
  return 0;
}

static int map_dxgi(uint32_t fmt, int *bc_out, int *unsupported_16) {
  *unsupported_16 = 0;
  if (fmt >= 70u && fmt <= 72u) {
    *bc_out = BC_BC1;
    return 1;
  }
  if (fmt >= 73u && fmt <= 75u) {
    *bc_out = BC_BC2;
    return 1;
  }
  if (fmt >= 76u && fmt <= 78u) {
    *bc_out = BC_BC3;
    return 1;
  }
  if (fmt >= 79u && fmt <= 81u) {
    *bc_out = BC_BC4;
    return 1;
  }
  if (fmt >= 82u && fmt <= 84u) {
    *bc_out = BC_BC5;
    return 1;
  }
  /* DXGI_FORMAT_BC6H_* = 94..96, DXGI_FORMAT_BC7_* = 97..99. */
  if (fmt >= 94u && fmt <= 96u) {
    *bc_out = BC_BC6;
    return 1;
  }
  if (fmt >= 97u && fmt <= 99u) {
    *bc_out = BC_BC7;
    return 1;
  }
  (void)unsupported_16;
  return 0;
}

static int geometry_from_header(const uint8_t *p, int is_dx10, uint32_t *slices_out,
                                uint32_t *depth_out, uint32_t *mips_out) {
  uint32_t flags = read_le32(p + 8);
  uint32_t depth_field = read_le32(p + 24);
  uint32_t mip = 1;
  uint32_t slices = 1;
  uint32_t depth = 1;

  if (flags & 0x20000u) {
    uint32_t count = read_le32(p + 28);
    if (count > DDSP_MAX_MIP)
      return 0;
    if (count > 0u)
      mip = count;
  }

  if (is_dx10) {
    uint32_t dim = read_le32(p + 132);
    uint32_t misc = read_le32(p + 136);
    uint32_t array = read_le32(p + 140);
    if (array == 0u)
      return 0;
    if (dim == 4u) {
      if ((misc & 0x4u) != 0u || array != 1u || depth_field == 0u)
        return 0;
      depth = depth_field;
      slices = 1u;
    } else if (dim == 2u || dim == 3u) {
      uint64_t s = array;
      if ((misc & 0x4u) != 0u) {
        if (s > (UINT64_MAX / 6ull))
          return 0;
        s *= 6ull;
      }
      if (s == 0u || s > 0xFFFFFFFFull)
        return 0;
      slices = (uint32_t)s;
      depth = 1u;
    } else {
      return 0;
    }
  } else {
    uint32_t caps2 = read_le32(p + 112);
    int cube = (caps2 & 0x200u) != 0;
    int volume = ((flags & 0x800000u) != 0u) && depth_field > 1u;
    if (cube && volume)
      return 0;
    if (cube) {
      int faces = bitcount32(caps2 & 0xFC00u);
      if (faces <= 0)
        return 0;
      slices = (uint32_t)faces;
    }
    if (volume)
      depth = depth_field;
    if ((flags & 0x800000u) != 0u && depth_field == 0u)
      return 0;
  }

  *slices_out = slices;
  *depth_out = depth;
  *mips_out = mip;
  return 1;
}

/*
 * Inspect a buffer that already starts with "DDS ".
 * Returns DDS_REJECT when this is not a header we can size,
 * DDS_NEED when more bytes are required, otherwise LITERAL or XFORM.
 */
static int inspect_dds(const uint8_t *p, size_t avail, const DdsOpts *opts, DdsInfo *info) {
  uint32_t width, height, slices, depth, mips;
  uint32_t pf_flags;
  int is_dx10 = 0;
  int bc = -1;
  int unsupported_16 = 0;
  int have_format = 0;
  uint64_t payload = 0;
  uint32_t blocks = 0;
  size_t hdr_len = 128;

  memset(info, 0, sizeof(*info));
  info->kind = DDS_REJECT;
  if (avail < 4 || !fourcc_is(p, 'D', 'D', 'S', ' '))
    return DDS_REJECT;
  if (avail < 128) {
    info->kind = DDS_NEED;
    info->total = 128;
    return DDS_NEED;
  }
  if (read_le32(p + 4) != 124u || read_le32(p + 76) != 32u)
    return DDS_REJECT;

  width = read_le32(p + 16);
  height = read_le32(p + 12);
  if (width == 0u || height == 0u || width > DDSP_MAX_DIM || height > DDSP_MAX_DIM)
    return DDS_REJECT;

  pf_flags = read_le32(p + 80);
  if ((pf_flags & 0x4u) != 0u) {
    int known = map_fourcc(p + 84, &bc, &unsupported_16);
    if (!known)
      return DDS_REJECT;
    if (bc < 0 && fourcc_is(p + 84, 'D', 'X', '1', '0')) {
      is_dx10 = 1;
      hdr_len = 148;
      if (avail < 148) {
        info->kind = DDS_NEED;
        info->hdr_len = 148;
        info->total = 148;
        return DDS_NEED;
      }
      if (!map_dxgi(read_le32(p + 128), &bc, &unsupported_16)) {
        /* Sized only when we know the block footprint. Otherwise keep scanning. */
        return DDS_REJECT;
      }
      have_format = 1;
    } else if (bc >= 0) {
      have_format = 1;
    } else {
      return DDS_REJECT;
    }
  } else if ((pf_flags & 0x40u) != 0u) {
    uint32_t bpp = read_le32(p + 88);
    uint64_t raw_bytes = 0;
    if (!geometry_from_header(p, 0, &slices, &depth, &mips))
      return DDS_REJECT;
    if (!calc_raw_bytes(width, height, depth, mips, slices, bpp, &raw_bytes))
      return DDS_REJECT;
    info->hdr_len = 128;
    info->payload = (size_t)raw_bytes;
    info->total = 128u + (size_t)raw_bytes;
    info->bc = -1;
    info->kind = (avail < info->total) ? DDS_NEED : DDS_LITERAL;
    return info->kind;
  } else {
    return DDS_REJECT;
  }

  if (!geometry_from_header(p, is_dx10, &slices, &depth, &mips))
    return DDS_REJECT;

  if (unsupported_16) {
    if (!calc_bc_bytes(width, height, depth, mips, slices, 16, &payload, &blocks))
      return DDS_REJECT;
    info->hdr_len = hdr_len;
    info->payload = (size_t)payload;
    info->total = hdr_len + (size_t)payload;
    info->num_blocks = blocks;
    info->bc = -1;
    info->block_bytes = 16;
    info->kind = (avail < info->total) ? DDS_NEED : DDS_LITERAL;
    return info->kind;
  }

  if (!have_format || bc < 0 || bc >= BC_COUNT)
    return DDS_REJECT;

  {
    int bsz = block_bytes_of(bc);
    if (!calc_bc_bytes(width, height, depth, mips, slices, bsz, &payload, &blocks))
      return DDS_REJECT;
    info->hdr_len = hdr_len;
    info->payload = (size_t)payload;
    info->total = hdr_len + (size_t)payload;
    info->num_blocks = blocks;
    info->bc = bc;
    info->block_bytes = bsz;
    info->width = width;
    info->height = height;
    info->depth = depth;
    info->mips = mips;
    info->slices = slices;
    if (avail < info->total) {
      info->kind = DDS_NEED;
      return DDS_NEED;
    }
    if (opts->allow[bc] && payload >= (uint64_t)opts->min_bytes)
      info->kind = DDS_XFORM;
    else
      info->kind = DDS_LITERAL;
    return info->kind;
  }
}

/* ------------------------------------------------------------------------- */
/* I/O                                                                       */
/* ------------------------------------------------------------------------- */

static int write_exact(CLS_CALLBACK callback, void *instance, const void *buf, size_t len) {
  const uint8_t *p = (const uint8_t *)buf;
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    int w;
    if (chunk > (size_t)INT_MAX)
      chunk = (size_t)INT_MAX;
    w = callback(instance, CLS_FULL_WRITE, (void *)(p + off), (int)chunk);
    if (w != (int)chunk)
      return (w < 0) ? w : CLS_ERROR_WRITE;
    off += chunk;
  }
  return CLS_OK;
}

static int read_exact(CLS_CALLBACK callback, void *instance, void *buf, size_t len) {
  uint8_t *p = (uint8_t *)buf;
  size_t off = 0;
  while (off < len) {
    size_t want = len - off;
    int n;
    if (want > (size_t)INT_MAX)
      want = (size_t)INT_MAX;
    if (want > 1048576u)
      want = 1048576u;
    n = callback(instance, CLS_PARTIAL_READ, p + off, (int)want);
    if (n < 0)
      return n;
    if (n == 0)
      return (off == 0) ? CLS_ERROR_BAD_COMPRESSED_DATA : CLS_ERROR_BAD_COMPRESSED_DATA;
    off += (size_t)n;
  }
  return CLS_OK;
}

/* Like read_exact, but a clean EOF before any byte is reported via *eof_clean. */
static int read_exact_hdr(CLS_CALLBACK callback, void *instance, void *buf, size_t len,
                          int *eof_clean) {
  uint8_t *p = (uint8_t *)buf;
  size_t off = 0;
  *eof_clean = 0;
  while (off < len) {
    size_t want = len - off;
    int n;
    if (want > 1048576u)
      want = 1048576u;
    n = callback(instance, CLS_PARTIAL_READ, p + off, (int)want);
    if (n < 0)
      return n;
    if (n == 0) {
      if (off == 0) {
        *eof_clean = 1;
        return CLS_OK;
      }
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    off += (size_t)n;
  }
  return CLS_OK;
}

static int emit_literal(CLS_CALLBACK callback, void *instance, const uint8_t *data, size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    uint8_t hdr[5];
    int rc;
    if (chunk > DDSP_MAX_LIT)
      chunk = DDSP_MAX_LIT;
    hdr[0] = REC_LITERAL;
    write_le32(hdr + 1, (uint32_t)chunk);
    rc = write_exact(callback, instance, hdr, sizeof(hdr));
    if (rc != CLS_OK)
      return rc;
    rc = write_exact(callback, instance, data + off, chunk);
    if (rc != CLS_OK)
      return rc;
    off += chunk;
  }
  return CLS_OK;
}

/* Cheap stand-in for the following LZ stage: emit a greedy LZ77 stream and
 * return its byte size. Lower is better. */
static uint32_t lz77_score(const uint8_t *p, size_t n) {
  uint32_t *prev;
  uint32_t score = 0;
  size_t i = 0;
  prev = (uint32_t *)malloc(65536u * sizeof(uint32_t));
  if (!prev)
    return 0xFFFFFFFFu;
  memset(prev, 0xFF, 65536u * sizeof(uint32_t));
  while (i < n) {
    uint32_t best = 1;
    if (i + 2u < n) {
      uint32_t h = (uint32_t)p[i] | ((uint32_t)p[i + 1u] << 8) |
                   ((uint32_t)p[i + 2u] << 16);
      uint32_t pos;
      uint32_t steps = 0;
      h = (h * 2654435761u) >> 16;
      pos = prev[h];
      prev[h] = (uint32_t)i;
      while (pos != 0xFFFFFFFFu && i - (size_t)pos <= 65535u && steps < 4u) {
        uint32_t m = 0;
        while (i + (size_t)m < n && m < 258u && p[(size_t)pos + m] == p[i + m])
          m++;
        if (m > best)
          best = m;
        if (pos == 0u)
          break;
        pos = prev[h]; /* overwritten; fall back to a single probe */
        break;
      }
    }
    if (best >= 3u) {
      score += 3u; /* flag + dist16 + len */
      i += best;
    } else {
      score += 2u; /* flag + literal */
      i++;
    }
  }
  free(prev);
  return score;
}

static uint32_t ilog2_u32(uint32_t x) {
  uint32_t n = 0;
  while (x > 1u) {
    x >>= 1;
    n++;
  }
  return n;
}

static uint32_t entropy_score(const uint8_t *p, size_t n) {
  uint32_t hist[256];
  uint32_t i, bits = 0;
  uint32_t ln;
  if (n == 0)
    return 0;
  memset(hist, 0, sizeof(hist));
  for (i = 0; i < (uint32_t)n; i++)
    hist[p[i]]++;
  ln = ilog2_u32((uint32_t)n) + 1u;
  for (i = 0; i < 256u; i++) {
    if (hist[i])
      bits += hist[i] * (ln - ilog2_u32(hist[i]));
  }
  return (bits + 7u) / 8u;
}

static uint32_t plane_score(const uint8_t *p, size_t n) {
  uint32_t a = lz77_score(p, n);
  uint32_t b = entropy_score(p, n);
  if (a == 0xFFFFFFFFu || b == 0xFFFFFFFFu)
    return 0xFFFFFFFFu;
  return a + b;
}

static int emit_dds_record(CLS_CALLBACK callback, void *instance, int bc, int mode,
                           const uint8_t *raw, uint32_t num_blocks,
                           uint32_t blocks_wide) {
  int bsz = block_bytes_of(bc);
  size_t nbytes;
  uint8_t *dst;
  uint8_t hdr[17];
  uint32_t crc;
  int rc;
  if (bsz <= 0 || num_blocks == 0 || mode < MODE_SPLIT || mode > MODE_BYTES)
    return CLS_ERROR_GENERAL;
  if (blocks_wide > 0xFFFFu)
    blocks_wide = 0;
  nbytes = (size_t)num_blocks * (size_t)bsz;
  if (nbytes > (size_t)DDSP_MAX_PAYLOAD)
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  if ((bc == BC_BC6 || bc == BC_BC7) && mode == MODE_DELTA) {
    size_t cap = (size_t)num_blocks * (size_t)BC67_BYTE_CAP_PER_BLOCK;
    size_t out_len = 0;
    if (cap > (size_t)DDSP_MAX_PAYLOAD * 2u)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    dst = (uint8_t *)malloc(cap);
    if (!dst)
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    if (xform_bc67_delta_bytes(bc, 0, raw, nbytes, dst, cap, &out_len, num_blocks,
                               blocks_wide) != 0) {
      free(dst);
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    }
    crc = crc32_ieee(raw, nbytes);
    hdr[0] = REC_DDS;
    hdr[1] = (uint8_t)bc;
    hdr[2] = (uint8_t)mode;
    hdr[3] = (uint8_t)(blocks_wide & 0xFFu);
    hdr[4] = (uint8_t)((blocks_wide >> 8) & 0xFFu);
    write_le32(hdr + 5, num_blocks);
    write_le32(hdr + 9, (uint32_t)out_len);
    write_le32(hdr + 13, crc);
    rc = write_exact(callback, instance, hdr, sizeof(hdr));
    if (rc == CLS_OK)
      rc = write_exact(callback, instance, dst, out_len);
    free(dst);
    return rc;
  }
  dst = (uint8_t *)malloc(nbytes);
  if (!dst)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  if (xform_blocks_safe_w(bc, mode, 0, raw, dst, num_blocks, blocks_wide) != 0) {
    free(dst);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }
  crc = crc32_ieee(raw, nbytes);
  hdr[0] = REC_DDS;
  hdr[1] = (uint8_t)bc;
  hdr[2] = (uint8_t)mode;
  hdr[3] = (uint8_t)(blocks_wide & 0xFFu);
  hdr[4] = (uint8_t)((blocks_wide >> 8) & 0xFFu);
  write_le32(hdr + 5, num_blocks);
  write_le32(hdr + 9, (uint32_t)nbytes);
  write_le32(hdr + 13, crc);
  rc = write_exact(callback, instance, hdr, sizeof(hdr));
  if (rc == CLS_OK)
    rc = write_exact(callback, instance, dst, nbytes);
  free(dst);
  return rc;
}

/* Returns MODE_SPLIT/DELTA/BYTES, or -1 to keep the raw plane. */
static int choose_plane_mode(int bc, int requested, const uint8_t *raw,
                             uint32_t num_blocks, uint32_t blocks_wide) {
  int bsz = block_bytes_of(bc);
  size_t nbytes;
  uint8_t *tmp;
  uint32_t best_score, raw_score;
  size_t cand_len;
  int best_mode = -1;
  int cand[3];
  int nc = 0, i;

  if (requested != MODE_AUTO)
    return requested;
  if (bsz <= 0 || num_blocks == 0)
    return -1;
  nbytes = (size_t)num_blocks * (size_t)bsz;
  raw_score = plane_score(raw, nbytes);
  best_score = raw_score;
  tmp = (uint8_t *)malloc(nbytes);
  if (!tmp)
    return MODE_DELTA;
  cand[nc++] = MODE_DELTA;
  cand[nc++] = MODE_SPLIT;
  cand[nc++] = MODE_BYTES;
  for (i = 0; i < nc; i++) {
    uint32_t score;
    cand_len = nbytes;
    if ((bc == BC_BC6 || bc == BC_BC7) && cand[i] == MODE_DELTA) {
      size_t cap = (size_t)num_blocks * (size_t)BC67_BYTE_CAP_PER_BLOCK;
      size_t out_len = 0;
      uint8_t *big = (uint8_t *)malloc(cap);
      if (!big)
        continue;
      if (xform_bc67_delta_bytes(bc, 0, raw, nbytes, big, cap, &out_len, num_blocks,
                                 blocks_wide) != 0) {
        free(big);
        continue;
      }
      score = plane_score(big, out_len);
      free(big);
      cand_len = out_len;
    } else {
      if (xform_blocks_safe_w(bc, cand[i], 0, raw, tmp, num_blocks, blocks_wide) != 0)
        continue;
      score = plane_score(tmp, nbytes);
      cand_len = nbytes;
    }
    /* Expanded streams must beat the current best by a wider margin. */
    {
      uint32_t need = (cand_len > nbytes) ? 88u : 99u;
      if (score < best_score &&
          (uint64_t)score * 100ull < (uint64_t)best_score * (uint64_t)need) {
        best_score = score;
        best_mode = cand[i];
      }
    }
  }
  free(tmp);
  return best_mode;
}

static int emit_plane(CLS_CALLBACK callback, void *instance, int bc, int requested,
                      const uint8_t *raw, uint32_t num_blocks, uint32_t blocks_wide) {
  int mode = choose_plane_mode(bc, requested, raw, num_blocks, blocks_wide);
  int bsz = block_bytes_of(bc);
  if (mode < 0)
    return emit_literal(callback, instance, raw, (size_t)num_blocks * (size_t)bsz);
  return emit_dds_record(callback, instance, bc, mode, raw, num_blocks, blocks_wide);
}

static int choose_surface_mode(const DdsInfo *info, int requested, const uint8_t *payload) {
  int cand[3] = {MODE_DELTA, MODE_SPLIT, MODE_BYTES};
  uint8_t *tmp;
  uint32_t best_score, raw_score;
  int best_mode = -1;
  int i;
  if (requested != MODE_AUTO)
    return requested;
  if (!payload || info->payload == 0)
    return -1;
  raw_score = plane_score(payload, info->payload);
  best_score = raw_score;
  tmp = (uint8_t *)malloc(info->payload);
  if (!tmp)
    return MODE_DELTA;
  for (i = 0; i < 3; i++) {
    uint32_t mw = info->width, mh = info->height, md = info->depth;
    uint32_t mip, slice, z;
    size_t off = 0, tout = 0;
    int ok = 1;
    int delta_bytes = (info->bc == BC_BC6 || info->bc == BC_BC7) && cand[i] == MODE_DELTA;
    if (delta_bytes &&
        (uint64_t)info->num_blocks * (uint64_t)BC67_BYTE_CAP_PER_BLOCK > (uint64_t)DDSP_MAX_PAYLOAD * 2u) {
      continue;
    }
    size_t tcap = delta_bytes ? (size_t)info->num_blocks * (size_t)BC67_BYTE_CAP_PER_BLOCK
                              : info->payload;
    uint8_t *out = delta_bytes ? (uint8_t *)malloc(tcap) : tmp;
    if (!out) {
      ok = 0;
    }
    for (slice = 0; slice < info->slices && ok; slice++) {
      mw = info->width;
      mh = info->height;
      md = info->depth;
      for (mip = 0; mip < info->mips && ok; mip++) {
        uint32_t bw = (mw + 3u) / 4u;
        uint32_t bh = (mh + 3u) / 4u;
        if (bw == 0)
          bw = 1;
        if (bh == 0)
          bh = 1;
        for (z = 0; z < md; z++) {
          uint32_t nblk = bw * bh;
          size_t nbytes = (size_t)nblk * (size_t)info->block_bytes;
          if (off + nbytes > info->payload) {
            ok = 0;
            break;
          }
          if (delta_bytes) {
            size_t got = 0;
            if (tout >= tcap ||
                xform_bc67_delta_bytes(info->bc, 0, payload + off, nbytes, out + tout,
                                       tcap - tout, &got, nblk, bw) != 0) {
              ok = 0;
              break;
            }
            tout += got;
          } else if (xform_blocks_safe_w(info->bc, cand[i], 0, payload + off, out + off,
                                         nblk, bw) != 0) {
            ok = 0;
            break;
          }
          off += nbytes;
        }
        mw = (mw > 1u) ? (mw >> 1) : 1u;
        mh = (mh > 1u) ? (mh >> 1) : 1u;
        md = (md > 1u) ? (md >> 1) : 1u;
      }
    }
    if (ok && off == info->payload) {
      size_t cand_len = delta_bytes ? tout : info->payload;
      uint32_t score = plane_score(out, cand_len);
      uint32_t need = (cand_len > info->payload) ? 88u : 99u;
      if (score < best_score &&
          (uint64_t)score * 100ull < (uint64_t)best_score * (uint64_t)need) {
        best_score = score;
        best_mode = cand[i];
      }
    }
    if (delta_bytes)
      free(out);
  }
  free(tmp);
  return best_mode;
}

static int emit_dds_planes(CLS_CALLBACK callback, void *instance, const DdsInfo *info,
                           int requested, const uint8_t *payload) {
  uint32_t mw = info->width, mh = info->height, md = info->depth;
  uint32_t mip, slice, z;
  size_t off = 0;
  int bsz = info->block_bytes;
  int surface_mode = choose_surface_mode(info, requested, payload);
  if (info->width == 0 || info->mips == 0 || info->slices == 0 || bsz <= 0)
    return emit_plane(callback, instance, info->bc, requested, payload,
                      info->num_blocks, 0);
  if (surface_mode < 0)
    return emit_literal(callback, instance, payload, info->payload);
  for (slice = 0; slice < info->slices; slice++) {
    mw = info->width;
    mh = info->height;
    md = info->depth;
    for (mip = 0; mip < info->mips; mip++) {
      uint32_t bw = (mw + 3u) / 4u;
      uint32_t bh = (mh + 3u) / 4u;
      if (bw == 0)
        bw = 1;
      if (bh == 0)
        bh = 1;
      for (z = 0; z < md; z++) {
        uint32_t nblk = bw * bh;
        size_t nbytes = (size_t)nblk * (size_t)bsz;
        int rc;
        if (off + nbytes > info->payload)
          return CLS_ERROR_GENERAL;
        rc = emit_plane(callback, instance, info->bc, surface_mode, payload + off, nblk,
                        bw);
        if (rc != CLS_OK)
          return rc;
        off += nbytes;
      }
      mw = (mw > 1u) ? (mw >> 1) : 1u;
      mh = (mh > 1u) ? (mh >> 1) : 1u;
      md = (md > 1u) ? (md >> 1) : 1u;
    }
  }
  if (off != info->payload)
    return CLS_ERROR_GENERAL;
  return CLS_OK;
}

static int consume_window(uint8_t *win, size_t *avail, size_t consumed) {
  if (consumed > *avail)
    return -1;
  *avail -= consumed;
  if (*avail > 0)
    memmove(win, win + consumed, *avail);
  return 0;
}

static int stream_literal_span(CLS_CALLBACK callback, void *instance, uint8_t *win,
                               size_t *avail, size_t pos, uint64_t total, int *eof) {
  size_t rem;
  size_t take;
  uint64_t left;
  uint8_t *tmp;
  int rc;
  if (pos > *avail)
    return CLS_ERROR_GENERAL;
  if (pos > 0) {
    rc = emit_literal(callback, instance, win, pos);
    if (rc != CLS_OK)
      return rc;
  }
  rem = *avail - pos;
  take = rem;
  if ((uint64_t)take > total)
    take = (size_t)total;
  if (take > 0) {
    rc = emit_literal(callback, instance, win + pos, take);
    if (rc != CLS_OK)
      return rc;
  }
  left = total - (uint64_t)take;
  if (consume_window(win, avail, pos + take) != 0)
    return CLS_ERROR_GENERAL;

  tmp = (uint8_t *)malloc(65536u);
  if (!tmp)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  while (left > 0 && !*eof) {
    size_t want = (left > 65536ull) ? 65536u : (size_t)left;
    int n = callback(instance, CLS_PARTIAL_READ, tmp, (int)want);
    if (n < 0) {
      free(tmp);
      return n;
    }
    if (n == 0) {
      *eof = 1;
      break;
    }
    rc = emit_literal(callback, instance, tmp, (size_t)n);
    if (rc != CLS_OK) {
      free(tmp);
      return rc;
    }
    left -= (uint64_t)n;
  }
  free(tmp);
  return CLS_OK;
}

static int compress_raw(CLS_CALLBACK callback, void *instance, const DdsOpts *opts) {
  int bsz = block_bytes_of(opts->raw_bc);
  size_t cap;
  size_t fill = 0;
  int eof = 0;
  uint8_t *buf;
  int rc = CLS_OK;
  if (bsz <= 0)
    return CLS_ERROR_INVALID_COMPRESSOR;
  cap = (size_t)opts->blk_size;
  if (cap > (size_t)DDSP_MAX_PAYLOAD)
    cap = (size_t)DDSP_MAX_PAYLOAD;
  cap -= cap % (size_t)bsz;
  if (cap < (size_t)bsz)
    return CLS_ERROR_INVALID_COMPRESSOR;
  buf = (uint8_t *)malloc(cap);
  if (!buf)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  while (!eof && rc == CLS_OK) {
    while (fill < cap && !eof) {
      size_t want = cap - fill;
      int n;
      if (want > 1048576u)
        want = 1048576u;
      n = callback(instance, CLS_PARTIAL_READ, buf + fill, (int)want);
      if (n < 0) {
        rc = n;
        break;
      }
      if (n == 0) {
        eof = 1;
        break;
      }
      fill += (size_t)n;
    }
    if (rc != CLS_OK)
      break;
    {
      size_t whole = fill - (fill % (size_t)bsz);
      size_t rem = fill - whole;
      if (whole > 0) {
        if (whole >= (size_t)opts->min_bytes) {
          rc = emit_plane(callback, instance, opts->raw_bc, opts->mode, buf,
                          (uint32_t)(whole / (size_t)bsz), 0);
        } else {
          rc = emit_literal(callback, instance, buf, whole);
        }
      }
      if (rc != CLS_OK)
        break;
      if (rem > 0)
        memmove(buf, buf + whole, rem);
      fill = rem;
      if (eof) {
        if (fill > 0)
          rc = emit_literal(callback, instance, buf, fill);
        break;
      }
    }
  }
  free(buf);
  return rc;
}

static int compress_scan(CLS_CALLBACK callback, void *instance, const DdsOpts *opts) {
  size_t win_cap = (size_t)opts->blk_size;
  size_t avail = 0;
  int eof = 0;
  int rc = CLS_OK;
  uint8_t *win = (uint8_t *)malloc(win_cap);
  if (!win)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  while (rc == CLS_OK) {
    size_t pos = 0;
    int need_refill = 0;

    while (avail < win_cap && !eof) {
      size_t want = win_cap - avail;
      int n;
      if (want > 1048576u)
        want = 1048576u;
      n = callback(instance, CLS_PARTIAL_READ, win + avail, (int)want);
      if (n < 0) {
        rc = n;
        break;
      }
      if (n == 0) {
        eof = 1;
        break;
      }
      avail += (size_t)n;
    }
    if (rc != CLS_OK)
      break;
    if (avail == 0 && eof)
      break;

    while (pos < avail && rc == CLS_OK && !need_refill) {
      size_t rem = avail - pos;
      DdsInfo info;
      int kind;

      if (win[pos] != (uint8_t)'D') {
        pos++;
        continue;
      }
      if (rem < 4u) {
        if (eof)
          pos = avail;
        break;
      }
      if (!fourcc_is(win + pos, 'D', 'D', 'S', ' ')) {
        pos++;
        continue;
      }

      kind = inspect_dds(win + pos, rem, opts, &info);
      if (kind == DDS_REJECT) {
        pos++;
        continue;
      }
      if (kind == DDS_NEED) {
        if (eof) {
          pos++;
          continue;
        }
        if (info.total > win_cap) {
          if ((uint64_t)info.total > DDSP_MAX_STREAM) {
            pos++;
            continue;
          }
          rc = stream_literal_span(callback, instance, win, &avail, pos,
                                   (uint64_t)info.total, &eof);
          need_refill = 1;
          break;
        }
        if (pos > 0) {
          rc = emit_literal(callback, instance, win, pos);
          if (rc == CLS_OK && consume_window(win, &avail, pos) != 0)
            rc = CLS_ERROR_GENERAL;
        }
        need_refill = 1;
        break;
      }

      if (info.total > rem || info.hdr_len == 0 || info.hdr_len > info.total) {
        pos++;
        continue;
      }

      if (kind == DDS_XFORM) {
        rc = emit_literal(callback, instance, win, pos + info.hdr_len);
        if (rc == CLS_OK) {
          rc = emit_dds_planes(callback, instance, &info, opts->mode,
                               win + pos + info.hdr_len);
        }
      } else {
        rc = emit_literal(callback, instance, win, pos + info.total);
      }
      if (rc != CLS_OK)
        break;
      if (consume_window(win, &avail, pos + info.total) != 0) {
        rc = CLS_ERROR_GENERAL;
        break;
      }
      pos = 0;
    }

    if (rc != CLS_OK)
      break;
    if (need_refill)
      continue;

    if (eof) {
      if (avail > 0)
        rc = emit_literal(callback, instance, win, avail);
      break;
    }

    if (pos > 0) {
      rc = emit_literal(callback, instance, win, pos);
      if (rc != CLS_OK)
        break;
      if (consume_window(win, &avail, pos) != 0) {
        rc = CLS_ERROR_GENERAL;
        break;
      }
    } else if (avail == win_cap) {
      rc = emit_literal(callback, instance, win, 1u);
      if (rc != CLS_OK)
        break;
      if (consume_window(win, &avail, 1u) != 0) {
        rc = CLS_ERROR_GENERAL;
        break;
      }
    }
  }

  free(win);
  return rc;
}

static int cls_compress(CLS_CALLBACK callback, void *instance, const DdsOpts *opts) {
  uint8_t file_hdr[8] = {DDSP_MAGIC_0, DDSP_MAGIC_1, DDSP_MAGIC_2, DDSP_MAGIC_3,
                         DDSP_VERSION, 0, 0, 0};
  uint8_t eof_rec = REC_EOF;
  int rc = write_exact(callback, instance, file_hdr, sizeof(file_hdr));
  if (rc != CLS_OK)
    return rc;
  if (opts->has_raw)
    rc = compress_raw(callback, instance, opts);
  else
    rc = compress_scan(callback, instance, opts);
  if (rc != CLS_OK)
    return rc;
  return write_exact(callback, instance, &eof_rec, 1u);
}

/* ------------------------------------------------------------------------- */
/* Decompress                                                                */
/* ------------------------------------------------------------------------- */

static int cls_decompress(CLS_CALLBACK callback, void *instance) {
  uint8_t hdr[8];
  uint8_t *scratch;
  int eof_clean = 0;
  int rc;
  int saw_eof = 0;

  rc = read_exact_hdr(callback, instance, hdr, sizeof(hdr), &eof_clean);
  if (rc != CLS_OK)
    return rc;
  if (eof_clean)
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (hdr[0] != DDSP_MAGIC_0 || hdr[1] != DDSP_MAGIC_1 || hdr[2] != DDSP_MAGIC_2 ||
      hdr[3] != DDSP_MAGIC_3 || hdr[4] < DDSP_VERSION_MIN || hdr[4] > DDSP_VERSION ||
      hdr[5] != 0 || hdr[6] != 0 || hdr[7] != 0)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  scratch = (uint8_t *)malloc(65536u);
  if (!scratch)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  for (;;) {
    uint8_t rec = 0;
    rc = read_exact_hdr(callback, instance, &rec, 1u, &eof_clean);
    if (rc != CLS_OK)
      goto done;
    if (eof_clean) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto done;
    }

    if (rec == REC_EOF) {
      uint8_t extra = 0;
      int extra_n = callback(instance, CLS_PARTIAL_READ, &extra, 1);
      if (extra_n < 0) {
        rc = extra_n;
        goto done;
      }
      if (extra_n != 0) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto done;
      }
      saw_eof = 1;
      rc = CLS_OK;
      break;
    }

    if (rec == REC_LITERAL) {
      uint8_t lb[4];
      uint32_t len;
      size_t rem;
      rc = read_exact(callback, instance, lb, 4u);
      if (rc != CLS_OK)
        goto done;
      len = read_le32(lb);
      if (len > DDSP_MAX_PAYLOAD) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto done;
      }
      rem = (size_t)len;
      while (rem > 0) {
        size_t chunk = (rem > 65536u) ? 65536u : rem;
        rc = read_exact(callback, instance, scratch, chunk);
        if (rc != CLS_OK)
          goto done;
        rc = write_exact(callback, instance, scratch, chunk);
        if (rc != CLS_OK)
          goto done;
        rem -= chunk;
      }
      continue;
    }

    if (rec == REC_DDS) {
      uint8_t rh[16];
      uint32_t reserved, num_blocks, payload_len, expect_crc, got_crc;
      int bc, mode, bsz;
      uint64_t expect;
      uint8_t *comp = NULL;
      uint8_t *raw = NULL;
      rc = read_exact(callback, instance, rh, sizeof(rh));
      if (rc != CLS_OK)
        goto done;
      bc = (int)rh[0];
      mode = (int)rh[1];
      reserved = (uint32_t)rh[2] | ((uint32_t)rh[3] << 8);
      num_blocks = read_le32(rh + 4);
      payload_len = read_le32(rh + 8);
      expect_crc = read_le32(rh + 12);
      bsz = block_bytes_of(bc);
      if (mode < MODE_SPLIT || mode > MODE_BYTES || bsz <= 0 || num_blocks == 0u ||
          (reserved != 0u && (num_blocks % reserved) != 0u)) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto done;
      }
      expect = (uint64_t)num_blocks * (uint64_t)bsz;
      if (expect == 0u || expect > DDSP_MAX_PAYLOAD || payload_len == 0u ||
          payload_len > DDSP_MAX_PAYLOAD * 2u) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto done;
      }
      if (!((bc == BC_BC6 || bc == BC_BC7) && mode == MODE_DELTA) &&
          expect != (uint64_t)payload_len) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto done;
      }
      if ((bc == BC_BC6 || bc == BC_BC7) && mode == MODE_DELTA &&
          payload_len > (uint32_t)num_blocks * BC67_BYTE_CAP_PER_BLOCK) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto done;
      }
      comp = (uint8_t *)malloc(payload_len);
      raw = (uint8_t *)malloc((size_t)expect);
      if (!comp || !raw) {
        free(comp);
        free(raw);
        rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto done;
      }
      rc = read_exact(callback, instance, comp, payload_len);
      if (rc != CLS_OK) {
        free(comp);
        free(raw);
        goto done;
      }
      {
        int xr;
        if ((bc == BC_BC6 || bc == BC_BC7) && mode == MODE_DELTA) {
          size_t got = 0;
          xr = xform_bc67_delta_bytes(bc, 1, comp, payload_len, raw, (size_t)expect, &got,
                                      num_blocks, reserved);
        } else {
          xr = xform_blocks_safe_w(bc, mode, 1, comp, raw, num_blocks, reserved);
        }
        if (xr != 0) {
          free(comp);
          free(raw);
          rc = (xr == -1) ? CLS_ERROR_NOT_ENOUGH_MEMORY
                        : CLS_ERROR_BAD_COMPRESSED_DATA;
          goto done;
        }
      }
      free(comp);
      comp = NULL;
      got_crc = crc32_ieee(raw, (size_t)expect);
      if (got_crc != expect_crc) {
        free(raw);
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto done;
      }
      rc = write_exact(callback, instance, raw, (size_t)expect);
      free(raw);
      if (rc != CLS_OK)
        goto done;
      continue;
    }

    rc = CLS_ERROR_BAD_COMPRESSED_DATA;
    goto done;
  }

  if (!saw_eof)
    rc = CLS_ERROR_BAD_COMPRESSED_DATA;

done:
  free(scratch);
  return rc;
}

/* ------------------------------------------------------------------------- */
/* CLS v0.10/v0.11 entry                                                     */
/* ------------------------------------------------------------------------- */

static int do_probe(CLS_CALLBACK callback, void *instance) {
  uint8_t buf[160];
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
  if (got < 128)
    return 0;
  DdsOpts opts;
  DdsInfo info;
  memset(&opts, 0, sizeof(opts));
  opts.mode = MODE_DELTA;
  opts.min_bytes = 0;
  for (int i = 0; i < BC_COUNT; i++)
    opts.allow[i] = 1;
  opts.blk_size = DDSP_DEF_BLK;
  int kind = inspect_dds(buf, (size_t)got, &opts, &info);
  return ((kind == DDS_XFORM || kind == DDS_NEED) && info.bc >= 0) ? 95 : 0;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  DdsOpts opts;
  int rc;

  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"dds.bc1-bc7", 0);
    callback(instance, CLS_VERSION, (void *)"1.3.0", 0);
    (void)callback(instance, CLS_DESC, (void *)"Lossless DDS BC1-BC7 texture preprocessor", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mdds[:b=size][:min=size][:auto|delta|nodelta|bytesplit][:bc1..bc7|nobc1..nobc7]", 0);
    callback(instance, CLS_THREAD_SAFE, NULL, 1);
    rc = callback(instance, CLS_STREAM_MODE, NULL,
                  CLS_MODE_STREAMING | CLS_MODE_BLOCK_SAFE | CLS_MODE_DETERMINISTIC);
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;
    return CLS_OK;
  case CLS_PROBE:
    return do_probe(callback, instance);
  case CLS_DONE:
  case CLS_FLUSH:
    return CLS_OK;
  case CLS_PREPARE_METHOD:
    rc = load_params(callback, instance, &opts);
    if (rc != CLS_OK)
      return rc;
    {
      uint64_t cmem_u = (uint64_t)opts.blk_size * 6ULL;
      uint64_t dmem_u = (uint64_t)opts.blk_size * 5ULL;
      int cmem_i = cmem_u > (uint64_t)INT_MAX ? INT_MAX : (int)cmem_u;
      int dmem_i = dmem_u > (uint64_t)INT_MAX ? INT_MAX : (int)dmem_u;
      callback(instance, CLS_MEMORY, NULL, cmem_i);
      callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, dmem_i);
    }
    callback(instance, CLS_BLOCK, NULL, (int)opts.blk_size);
    callback(instance, CLS_EXPAND_DATA, NULL, 1);
    return CLS_OK;
  case CLS_COMPRESS:
    rc = load_params(callback, instance, &opts);
    if (rc != CLS_OK)
      return rc;
    return cls_compress(callback, instance, &opts);
  case CLS_DECOMPRESS:
    return cls_decompress(callback, instance);
  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
