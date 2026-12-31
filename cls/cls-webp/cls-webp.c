/*
 * cls-webp.c - 64-bit FreeArc CLS v0.10 streaming lossless image container &
 * VP8L compressor (BMP / TGA / raw RGB/RGBA/BGR/BGRA) powered by libwebp 1.6.0
 * (BSD-3-Clause, lossless-only build).
 *
 * Scans solid streams for uncompressed 24/32-bit BMP and TGA images (or encodes
 * headerless raw textures via raw=<w>x<h>,<fmt>), preserves every BMP/TGA header,
 * color-mask/profile metadata, line alignment padding, and non-image bytes
 * verbatim via REC_LITERAL (100% bit-exact, exact=1), and compresses pixel
 * data losslessly with WebP VP8L (automatic literal fallback if not smaller).
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"
#include "src/dec/alphai_dec.h"
#include "src/dec/vp8_dec.h"
#include "src/dec/webpi_dec.h"
#include "src/dsp/dsp.h"
#include "src/dsp/yuv.h"
#include "src/enc/vp8i_enc.h"
#include "src/enc/vp8li_enc.h"
#include "src/utils/rescaler_utils.h"
#include "src/utils/thread_utils.h"
#include "src/utils/utils.h"
#include "src/webp/decode.h"
#include "src/webp/encode.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

/* =========================================================================
 * Lossless-only WebPPicture / Worker / Stub helpers (zero VP8 lossy / YUV)
 * ========================================================================= */

int WebPReportProgress(const WebPPicture *const pic, int percent,
                       int *const percent_store) {
  (void)pic;
  (void)percent;
  (void)percent_store;
  return 1;
}

int WebPEncodingSetError(const WebPPicture *const pic, WebPEncodingError error) {
  ((WebPPicture *)pic)->error_code = error;
  return 0;
}

int WebPValidatePicture(const WebPPicture *const picture) {
  return (picture != NULL && picture->width > 0 && picture->height > 0);
}

int WebPValidateAllocatedPicture(const WebPPicture *const picture) {
  return WebPValidatePicture(picture) && picture->use_argb &&
         picture->argb != NULL;
}

int WebPPictureInitInternal(WebPPicture *picture, int version) {
  if (WEBP_ABI_IS_INCOMPATIBLE(version, WEBP_ENCODER_ABI_VERSION))
    return 0;
  if (picture != NULL) {
    memset(picture, 0, sizeof(*picture));
    WebPEncodingSetError(picture, VP8_ENC_OK);
  }
  return 1;
}

int WebPPictureAlloc(WebPPicture *picture) {
  if (picture == NULL)
    return 1;
  WebPPictureFree(picture);
  if (!picture->use_argb || picture->width <= 0 || picture->height <= 0)
    return WebPEncodingSetError(picture, VP8_ENC_ERROR_INVALID_CONFIGURATION);
  uint64_t argb_size = (uint64_t)picture->width * (uint64_t)picture->height;
  void *mem = WebPSafeMalloc(argb_size + WEBP_ALIGN_CST, sizeof(*picture->argb));
  if (mem == NULL)
    return WebPEncodingSetError(picture, VP8_ENC_ERROR_OUT_OF_MEMORY);
  picture->memory_argb_ = mem;
  picture->argb = (uint32_t *)WEBP_ALIGN(mem);
  picture->argb_stride = picture->width;
  return 1;
}

void WebPPictureFree(WebPPicture *picture) {
  if (picture != NULL) {
    WebPSafeFree(picture->memory_);
    WebPSafeFree(picture->memory_argb_);
    picture->memory_ = NULL;
    picture->memory_argb_ = NULL;
    picture->argb = NULL;
    picture->argb_stride = 0;
  }
}

int WebPPictureView(const WebPPicture *src, int left, int top, int width,
                    int height, WebPPicture *dst) {
  if (src == NULL || dst == NULL || !src->use_argb || src->argb == NULL)
    return 0;
  if (left < 0 || top < 0 || width <= 0 || height <= 0 ||
      left + width > src->width || top + height > src->height)
    return 0;
  if (dst != src && !WebPPictureInit(dst))
    return 0;
  dst->use_argb = 1;
  dst->width = width;
  dst->height = height;
  dst->argb = src->argb + (size_t)top * (size_t)src->argb_stride + (size_t)left;
  dst->argb_stride = src->argb_stride;
  dst->memory_argb_ = NULL;
  dst->memory_ = NULL;
  return 1;
}

int WebPPictureHasTransparency(const WebPPicture *picture) {
  if (picture == NULL || !picture->use_argb || picture->argb == NULL)
    return 0;
  for (int y = 0; y < picture->height; y++) {
    const uint32_t *row =
        picture->argb + (size_t)y * (size_t)picture->argb_stride;
    for (int x = 0; x < picture->width; x++) {
      if ((row[x] >> 24) != 0xFFU)
        return 1;
    }
  }
  return 0;
}

void WebPMemoryWriterInit(WebPMemoryWriter *writer) {
  if (writer != NULL) {
    writer->mem = NULL;
    writer->size = 0;
    writer->max_size = 0;
  }
}

int WebPMemoryWrite(const uint8_t *data, size_t data_size,
                    const WebPPicture *picture) {
  if (picture == NULL || (data_size > 0 && data == NULL))
    return 0;
  WebPMemoryWriter *w = (WebPMemoryWriter *)picture->custom_ptr;
  if (w == NULL)
    return 1;
  if (w->size > w->max_size || data_size > WEBP_SIZE_MAX - w->size)
    return 0;
  uint64_t next_size = (uint64_t)w->size + data_size;
  if (next_size > w->max_size) {
    uint64_t next_max =
        (w->max_size <= WEBP_SIZE_MAX / 2) ? 2ULL * w->max_size : next_size;
    if (next_max < next_size)
      next_max = next_size;
    if (next_max < 8192ULL)
      next_max = 8192ULL;
    uint8_t *new_mem = (uint8_t *)WebPSafeMalloc(next_max, 1);
    if (new_mem == NULL)
      return 0;
    if (w->size > 0)
      memcpy(new_mem, w->mem, w->size);
    WebPSafeFree(w->mem);
    w->mem = new_mem;
    w->max_size = (size_t)next_max;
  }
  if (data_size > 0) {
    memcpy(w->mem + w->size, data, data_size);
    w->size += data_size;
  }
  return 1;
}

void WebPMemoryWriterClear(WebPMemoryWriter *writer) {
  if (writer != NULL) {
    WebPSafeFree(writer->mem);
    WebPMemoryWriterInit(writer);
  }
}

static void sync_worker_init(WebPWorker *const worker) {
  memset(worker, 0, sizeof(*worker));
  worker->status = OK;
}
static int sync_worker_reset(WebPWorker *const worker) {
  worker->status = OK;
  worker->had_error = 0;
  return 1;
}
static int sync_worker_sync(WebPWorker *const worker) {
  return !worker->had_error;
}
static void sync_worker_execute(WebPWorker *const worker) {
  if (worker->hook != NULL)
    worker->had_error |= !worker->hook(worker->data1, worker->data2);
}
static void sync_worker_end(WebPWorker *const worker) {
  worker->status = NOT_OK;
}
static const WebPWorkerInterface kSyncWorkerInterface = {
    sync_worker_init,   sync_worker_reset, sync_worker_sync,
    sync_worker_execute, sync_worker_execute, sync_worker_end};
const WebPWorkerInterface *WebPGetWorkerInterface(void) {
  return &kSyncWorkerInterface;
}

void WebPInitConvertARGBToYUV(void) {}
void WebPInitUpsamplers(void) {}
void WebPInitSamplers(void) {}
WebPUpsampleLinePairFunc WebPUpsamplers[MODE_LAST];
WebPSamplerRowFunc WebPSamplers[MODE_LAST];
WebPUnfilterFunc WebPUnfilters[WEBP_FILTER_LAST];
void WebPShiftAlphaWindow(ALPHDecoder *const alph_dec, int current_end_row,
                          int last_row) {
  (void)alph_dec;
  (void)current_end_row;
  (void)last_row;
}
void WebPSamplerProcessPlane(const uint8_t *y, int y_stride, const uint8_t *u,
                             const uint8_t *v, int uv_stride, uint8_t *dst,
                             int dst_stride, int width, int height,
                             WebPSamplerRowFunc func) {
  (void)y;
  (void)y_stride;
  (void)u;
  (void)v;
  (void)uv_stride;
  (void)dst;
  (void)dst_stride;
  (void)width;
  (void)height;
  (void)func;
}
int WebPRescalerInit(WebPRescaler *const rescaler, int src_width,
                     int src_height, uint8_t *const dst, int dst_width,
                     int dst_height, int dst_stride, int num_channels,
                     rescaler_t *const work) {
  (void)rescaler;
  (void)src_width;
  (void)src_height;
  (void)dst;
  (void)dst_width;
  (void)dst_height;
  (void)dst_stride;
  (void)num_channels;
  (void)work;
  return 0;
}
int WebPRescalerGetScaledDimensions(int src_width, int src_height,
                                    int *const scaled_width,
                                    int *const scaled_height) {
  (void)src_width;
  (void)src_height;
  (void)scaled_width;
  (void)scaled_height;
  return 0;
}
int WebPRescaleNeededLines(const WebPRescaler *const rescaler,
                           int max_num_lines) {
  (void)rescaler;
  (void)max_num_lines;
  return 0;
}
int WebPRescalerImport(WebPRescaler *const rescaler, int num_rows,
                       const uint8_t *src, int src_stride) {
  (void)rescaler;
  (void)num_rows;
  (void)src;
  (void)src_stride;
  return 0;
}
int WebPRescalerExport(WebPRescaler *const rescaler) {
  (void)rescaler;
  return 0;
}
void WebPRescalerImportRow(struct WebPRescaler *WEBP_RESTRICT const wrk,
                           const uint8_t *WEBP_RESTRICT src) {
  (void)wrk;
  (void)src;
}
void WebPRescalerExportRow(struct WebPRescaler *const wrk) { (void)wrk; }
void (*WebPConvertARGBToY)(const uint32_t *argb, uint8_t *y, int width);
void (*WebPConvertARGBToUV)(const uint32_t *argb, uint8_t *u, uint8_t *v,
                            int src_width, int do_store);
void (*WebPImportYUVAFromRGBA)(const uint8_t *r, const uint8_t *g,
                               const uint8_t *b, const uint8_t *a, int step,
                               int num_pixels, int inverse, int uv_sampling,
                               int do_store, uint16_t *dst, int dst_stride,
                               int width, int height, int uv_width, uint8_t *y,
                               uint8_t *u, uint8_t *v, uint8_t *a_dst);
void (*WebPImportYUVAFromRGBALastLine)(const uint8_t *r, const uint8_t *g,
                                       const uint8_t *b, const uint8_t *a,
                                       int step, int num_pixels, int uv_sampling,
                                       uint16_t *dst, uint8_t *y, uint8_t *u,
                                       uint8_t *v, uint8_t *a_dst);
int VP8GetInfo(const uint8_t *data, size_t data_size, size_t chunk_size,
               int *width, int *height) {
  (void)data;
  (void)data_size;
  (void)chunk_size;
  (void)width;
  (void)height;
  return 0;
}
int VP8InitIoInternal(VP8Io *const io, int version) {
  if (!io || version != WEBP_DECODER_ABI_VERSION)
    return 0;
  memset(io, 0, sizeof(*io));
  return 1;
}
VP8Decoder *VP8New(void) { return NULL; }
void VP8Delete(VP8Decoder *const dec) { (void)dec; }
int VP8GetHeaders(VP8Decoder *const dec, VP8Io *const io) {
  (void)dec;
  (void)io;
  return 0;
}
int VP8Decode(VP8Decoder *const dec, VP8Io *const io) {
  (void)dec;
  (void)io;
  return 0;
}
int VP8GetThreadMethod(const WebPDecoderOptions *const options,
                       const WebPHeaderStructure *const headers, int width,
                       int height) {
  (void)options;
  (void)headers;
  (void)width;
  (void)height;
  return 0;
}
void VP8InitDithering(const WebPDecoderOptions *const options,
                      VP8Decoder *const dec) {
  (void)options;
  (void)dec;
}

/* =========================================================================
 * Container protocol constants (WBPL v1)
 * ========================================================================= */

#define WBPL_MAGIC_0 'W'
#define WBPL_MAGIC_1 'B'
#define WBPL_MAGIC_2 'P'
#define WBPL_MAGIC_3 'L'
#define WBPL_FMT_VER 1U

#define REC_LITERAL 0x00U
#define REC_IMAGE   0x01U
#define REC_EOF     0xFFU

enum {
  IMG_BGR24  = 0,
  IMG_BGRA32 = 1,
  IMG_RGB24  = 2,
  IMG_RGBA32 = 3,
  IMG_FMT_MAX = 3
};

#define IMG_FLAG_BOTTOM_UP 0x01U

#define WBPL_MIN_BLK        (256U * 1024U)
#define WBPL_MAX_BLK        (128U * 1024U * 1024U)
#define WBPL_DEF_BLK        (16U * 1024U * 1024U)
#define WBPL_DEF_MINBYTES   1024U
#define WBPL_MAX_HDR_SCAN   (2U * 1024U * 1024U)
#define WBPL_MAX_DIM        16383U
#define WBPL_MAX_IMG_BYTES  (128U * 1024U * 1024U)
#define WBPL_MAX_LIT_CHUNK  (4U * 1024U * 1024U)

typedef struct {
  int level;        /* 0..9 WebPConfigLosslessPreset (default 6 -> m4, q75) */
  int quality;      /* -1 = preset, or 0..100 */
  int method;       /* -1 = preset, or 0..6 */
  WebPImageHint hint;
  uint32_t blk_size;
  uint32_t min_bytes;
  int allow_bmp;
  int allow_tga;
  int has_raw;
  uint32_t raw_w;
  uint32_t raw_h;
  uint8_t raw_fmt;
} WebpOpts;

static uint16_t read_le16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static int32_t read_le32_i32(const uint8_t *p) {
  uint32_t u = read_le32(p);
  int32_t s;
  memcpy(&s, &u, sizeof(s));
  return s;
}

static void write_le16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFU);
  p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void write_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFU);
  p[1] = (uint8_t)((v >> 8) & 0xFFU);
  p[2] = (uint8_t)((v >> 16) & 0xFFU);
  p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static int parse_int_range(const char *s, int lo, int hi, int *out) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  long v = strtol(s, &endp, 10);
  if (endp == s || *endp != '\0' || v < lo || v > hi)
    return 0;
  *out = (int)v;
  return 1;
}

static int parse_size_u32(const char *s, uint32_t lo, uint32_t hi,
                          uint32_t *out, int bare_is_mib) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s)
    return 0;
  while (*endp == ' ')
    endp++;
  if (*endp == 'k' || *endp == 'K') {
    if (endp[1] != '\0' || v > (unsigned long long)hi / 1024ULL)
      return 0;
    v *= 1024ULL;
  } else if (*endp == 'm' || *endp == 'M') {
    if (endp[1] != '\0' || v > (unsigned long long)hi / (1024ULL * 1024ULL))
      return 0;
    v *= 1024ULL * 1024ULL;
  } else if (*endp == '\0') {
    if (bare_is_mib && v <= 128ULL)
      v *= 1024ULL * 1024ULL;
  } else if (*endp == 'b' || *endp == 'B') {
    if (endp[1] != '\0')
      return 0;
  } else {
    return 0;
  }
  if (v < lo || v > hi)
    return 0;
  *out = (uint32_t)v;
  return 1;
}

static int parse_hint(const char *s, WebPImageHint *out) {
  if (strcmp(s, "default") == 0)
    *out = WEBP_HINT_DEFAULT;
  else if (strcmp(s, "picture") == 0 || strcmp(s, "pic") == 0)
    *out = WEBP_HINT_PICTURE;
  else if (strcmp(s, "photo") == 0)
    *out = WEBP_HINT_PHOTO;
  else if (strcmp(s, "graph") == 0)
    *out = WEBP_HINT_GRAPH;
  else
    return 0;
  return 1;
}

static int parse_raw_spec(const char *s, WebpOpts *opts) {
  if (!s || !isdigit((unsigned char)s[0]))
    return 0;
  unsigned long w = 0, h = 0;
  char fmt_buf[16];
  int n = 0;
  if (sscanf(s, "%lux%lu,%15s%n", &w, &h, fmt_buf, &n) != 3 ||
      s[n] != '\0') {
    return 0;
  }
  if (w == 0 || h == 0 || w > WBPL_MAX_DIM || h > WBPL_MAX_DIM)
    return 0;

  uint8_t fmt = 0;
  if (strcmp(fmt_buf, "bgr") == 0 || strcmp(fmt_buf, "bgr24") == 0)
    fmt = IMG_BGR24;
  else if (strcmp(fmt_buf, "bgra") == 0 || strcmp(fmt_buf, "bgra32") == 0)
    fmt = IMG_BGRA32;
  else if (strcmp(fmt_buf, "rgb") == 0 || strcmp(fmt_buf, "rgb24") == 0)
    fmt = IMG_RGB24;
  else if (strcmp(fmt_buf, "rgba") == 0 || strcmp(fmt_buf, "rgba32") == 0)
    fmt = IMG_RGBA32;
  else
    return 0;

  uint64_t px_bytes =
      (uint64_t)w * (uint64_t)h * ((fmt == IMG_BGRA32 || fmt == IMG_RGBA32) ? 4ULL : 3ULL);
  if (px_bytes > WBPL_MAX_IMG_BYTES)
    return 0;

  opts->has_raw = 1;
  opts->raw_w = (uint32_t)w;
  opts->raw_h = (uint32_t)h;
  opts->raw_fmt = fmt;
  return 1;
}

static int parse_webp_opts(const char *param_str, WebpOpts *opts) {
  opts->level = 6;
  opts->quality = -1;
  opts->method = -1;
  opts->hint = WEBP_HINT_DEFAULT;
  opts->blk_size = WBPL_DEF_BLK;
  opts->min_bytes = WBPL_DEF_MINBYTES;
  opts->allow_bmp = 1;
  opts->allow_tga = 1;
  opts->has_raw = 0;
  opts->raw_w = 0;
  opts->raw_h = 0;
  opts->raw_fmt = IMG_BGRA32;

  if (!param_str || !*param_str)
    return 1;

  char copy[512];
  size_t plen = strlen(param_str);
  if (plen >= sizeof(copy))
    return 0;
  memcpy(copy, param_str, plen + 1);

  char *p = copy;
  while (*p) {
    while (*p == ':' || *p == ' ' || *p == '\t')
      p++;
    if (!*p)
      break;
    char *tok = p;
    while (*p && *p != ':' && *p != ' ' && *p != '\t')
      p++;
    if (*p)
      *p++ = '\0';

    if (tok[0] == '-')
      tok++;

    if (strcmp(tok, "fast") == 0) {
      opts->level = 2;
      opts->quality = -1;
      opts->method = -1;
    } else if (strcmp(tok, "default") == 0 || strcmp(tok, "def") == 0) {
      opts->level = 6;
      opts->quality = -1;
      opts->method = -1;
    } else if (strcmp(tok, "high") == 0) {
      opts->level = 8;
      opts->quality = -1;
      opts->method = -1;
    } else if (strcmp(tok, "max") == 0 || strcmp(tok, "best") == 0 ||
               strcmp(tok, "ultra") == 0) {
      opts->level = 9;
      opts->quality = -1;
      opts->method = -1;
    } else if (strncmp(tok, "l=", 2) == 0 || strncmp(tok, "z=", 2) == 0 ||
               ((tok[0] == 'l' || tok[0] == 'z') &&
                isdigit((unsigned char)tok[1]))) {
      const char *val = (tok[1] == '=') ? (tok + 2) : (tok + 1);
      if (!parse_int_range(val, 0, 9, &opts->level))
        return 0;
      opts->quality = -1;
      opts->method = -1;
    } else if (isdigit((unsigned char)tok[0])) {
      if (!parse_int_range(tok, 0, 9, &opts->level))
        return 0;
      opts->quality = -1;
      opts->method = -1;
    } else if (strncmp(tok, "q=", 2) == 0) {
      if (!parse_int_range(tok + 2, 0, 100, &opts->quality))
        return 0;
    } else if (strncmp(tok, "m=", 2) == 0) {
      if (!parse_int_range(tok + 2, 0, 6, &opts->method))
        return 0;
    } else if (strncmp(tok, "hint=", 5) == 0) {
      if (!parse_hint(tok + 5, &opts->hint))
        return 0;
    } else if (strncmp(tok, "b=", 2) == 0) {
      if (!parse_size_u32(tok + 2, WBPL_MIN_BLK, WBPL_MAX_BLK, &opts->blk_size,
                          1))
        return 0;
    } else if (strncmp(tok, "min=", 4) == 0) {
      if (!parse_size_u32(tok + 4, 64U, 1024U * 1024U, &opts->min_bytes, 0))
        return 0;
    } else if (strcmp(tok, "bmp") == 0) {
      opts->allow_bmp = 1;
    } else if (strcmp(tok, "nobmp") == 0) {
      opts->allow_bmp = 0;
    } else if (strcmp(tok, "tga") == 0) {
      opts->allow_tga = 1;
    } else if (strcmp(tok, "notga") == 0) {
      opts->allow_tga = 0;
    } else if (strncmp(tok, "raw=", 4) == 0) {
      if (!parse_raw_spec(tok + 4, opts))
        return 0;
    } else {
      return 0;
    }
  }
  return 1;
}

static int build_webp_config(const WebpOpts *opts, WebPConfig *cfg) {
  if (!WebPConfigInit(cfg) || !WebPConfigLosslessPreset(cfg, opts->level))
    return 0;
  cfg->lossless = 1;
  cfg->exact = 1; /* Mandatory for bit-exact pixel preservation under A=0 */
  if (opts->quality >= 0)
    cfg->quality = (float)opts->quality;
  if (opts->method >= 0)
    cfg->method = opts->method;
  cfg->image_hint = opts->hint;
  return WebPValidateConfig(cfg);
}

/* =========================================================================
 * Bitstream output helpers
 * ========================================================================= */

static int write_exact(CLS_CALLBACK callback, void *instance, const void *buf,
                       size_t len) {
  const uint8_t *p = (const uint8_t *)buf;
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > (size_t)INT_MAX)
      chunk = (size_t)INT_MAX;
    int w = callback(instance, CLS_FULL_WRITE, (void *)(p + off), (int)chunk);
    if (w != (int)chunk)
      return (w < 0) ? w : CLS_ERROR_WRITE;
    off += chunk;
  }
  return CLS_OK;
}

static int read_exact(CLS_CALLBACK callback, void *instance, void *buf,
                      size_t len, int *eof_out) {
  uint8_t *p = (uint8_t *)buf;
  size_t off = 0;
  if (eof_out)
    *eof_out = 0;
  while (off < len) {
    size_t want = len - off;
    if (want > (size_t)INT_MAX)
      want = (size_t)INT_MAX;
    int n = callback(instance, CLS_PARTIAL_READ, p + off, (int)want);
    if (n < 0)
      return n;
    if (n == 0) {
      if (eof_out)
        *eof_out = 1;
      return (off == 0) ? CLS_OK : CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    off += (size_t)n;
  }
  return CLS_OK;
}

static int emit_literal(CLS_CALLBACK callback, void *instance,
                        const uint8_t *data, size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > WBPL_MAX_LIT_CHUNK)
      chunk = WBPL_MAX_LIT_CHUNK;
    uint8_t hdr[5];
    hdr[0] = REC_LITERAL;
    write_le32(hdr + 1, (uint32_t)chunk);
    int rc = write_exact(callback, instance, hdr, sizeof(hdr));
    if (rc != CLS_OK)
      return rc;
    rc = write_exact(callback, instance, data + off, chunk);
    if (rc != CLS_OK)
      return rc;
    off += chunk;
  }
  return CLS_OK;
}

/* =========================================================================
 * BMP / TGA header detection (strict validation; zero false corruption)
 * ========================================================================= */

typedef struct {
  size_t hdr_len;
  size_t pixel_bytes;
  uint32_t width;
  uint32_t height;
  uint16_t row_pad;
  uint8_t fmt;
  uint8_t bottom_up;
  int need_more_bytes;
} DetectedImage;

static int parse_bmp_header(const uint8_t *p, size_t avail, uint32_t min_bytes,
                            size_t max_window, DetectedImage *out) {
  memset(out, 0, sizeof(*out));
  if (avail < 54U || p[0] != 'B' || p[1] != 'M')
    return 0;

  uint32_t bfSize = read_le32(p + 2);
  uint32_t bfOffBits = read_le32(p + 10);
  uint32_t biSize = read_le32(p + 14);
  if (biSize < 40U || biSize > 256U)
    return 0;
  if (bfOffBits < 14U + biSize || bfOffBits > WBPL_MAX_HDR_SCAN ||
      bfOffBits > bfSize)
    return 0;

  int32_t w_s = read_le32_i32(p + 18);
  int32_t h_s = read_le32_i32(p + 22);
  if (w_s <= 0 || h_s == 0 || h_s == INT32_MIN)
    return 0;
  uint32_t width = (uint32_t)w_s;
  uint32_t height = (uint32_t)(h_s < 0 ? -(int64_t)h_s : (int64_t)h_s);
  if (width > WBPL_MAX_DIM || height > WBPL_MAX_DIM)
    return 0;

  uint16_t planes = read_le16(p + 26);
  uint16_t bpp = read_le16(p + 28);
  uint32_t comp = read_le32(p + 30);
  if (planes != 1U || (bpp != 24U && bpp != 32U))
    return 0;

  if (bpp == 24U) {
    if (comp != 0U)
      return 0;
  } else {
    if (comp == 0U) {
      /* BI_RGB 32-bit BGRA */
    } else if (comp == 3U) {
      /* BI_BITFIELDS: verify masks are standard BGRA (BGRX or BGRA) */
      if (avail < 70U || bfOffBits < 66U)
        return 0;
      uint32_t rmask = read_le32(p + 54);
      uint32_t gmask = read_le32(p + 58);
      uint32_t bmask = read_le32(p + 62);
      if (rmask != 0x00FF0000U || gmask != 0x0000FF00U ||
          bmask != 0x000000FFU)
        return 0;
      if (biSize >= 56U || bfOffBits >= 70U) {
        uint32_t amask = read_le32(p + 66);
        if (amask != 0xFF000000U && amask != 0x00000000U)
          return 0;
      }
    } else {
      return 0;
    }
  }

  uint64_t row_bytes = (uint64_t)width * (bpp / 8U);
  uint64_t bmp_stride = (row_bytes + 3ULL) & ~3ULL;
  uint64_t pixel_bytes = bmp_stride * (uint64_t)height;
  if (pixel_bytes < min_bytes || pixel_bytes > WBPL_MAX_IMG_BYTES)
    return 0;

  uint64_t total_needed = (uint64_t)bfOffBits + pixel_bytes;
  if (total_needed > (uint64_t)bfSize)
    return 0;
  if (total_needed > max_window)
    return 0;

  out->hdr_len = (size_t)bfOffBits;
  out->pixel_bytes = (size_t)pixel_bytes;
  out->width = width;
  out->height = height;
  out->row_pad = (uint16_t)(bmp_stride - row_bytes);
  out->fmt = (bpp == 32U) ? IMG_BGRA32 : IMG_BGR24;
  out->bottom_up = (h_s > 0) ? 1U : 0U;
  if (avail < (size_t)total_needed) {
    out->need_more_bytes = 1;
    return 1;
  }

  /* Require zero line-padding bytes for 100% bit-exactness without pad map */
  if (out->row_pad > 0) {
    const uint8_t *px = p + out->hdr_len;
    for (uint32_t y = 0; y < height; y++) {
      const uint8_t *pad = px + (size_t)y * (size_t)bmp_stride + (size_t)row_bytes;
      for (uint16_t k = 0; k < out->row_pad; k++) {
        if (pad[k] != 0)
          return 0;
      }
    }
  }
  return 1;
}

static int parse_tga_header(const uint8_t *p, size_t avail, uint32_t min_bytes,
                            size_t max_window, DetectedImage *out) {
  memset(out, 0, sizeof(*out));
  if (avail < 18U)
    return 0;
  /* Strict 11-byte invariant pattern for uncompressed truecolor (no cmap, 0,0 origin) */
  if (p[1] != 0U || p[2] != 2U || p[3] != 0U || p[4] != 0U || p[5] != 0U ||
      p[6] != 0U || p[7] != 0U || p[8] != 0U || p[9] != 0U || p[10] != 0U ||
      p[11] != 0U)
    return 0;

  uint32_t width = read_le16(p + 12);
  uint32_t height = read_le16(p + 14);
  if (width < 8U || height < 8U || width > WBPL_MAX_DIM || height > WBPL_MAX_DIM)
    return 0;

  uint8_t bpp = p[16];
  uint8_t desc = p[17];
  if (bpp != 24U && bpp != 32U)
    return 0;
  if ((desc & 0xD0U) != 0U) /* reserved bits 7..6 and right-to-left bit 4 must be 0 */
    return 0;
  uint8_t attr_bits = desc & 0x0FU;
  if (bpp == 24U && attr_bits != 0U)
    return 0;
  if (bpp == 32U && attr_bits != 0U && attr_bits != 8U)
    return 0;

  size_t hdr_len = 18U + (size_t)p[0];
  uint64_t pixel_bytes = (uint64_t)width * (uint64_t)height * (bpp / 8U);
  if (pixel_bytes < min_bytes || pixel_bytes > WBPL_MAX_IMG_BYTES)
    return 0;
  uint64_t total_needed = (uint64_t)hdr_len + pixel_bytes;
  if (total_needed > max_window)
    return 0;

  out->hdr_len = hdr_len;
  out->pixel_bytes = (size_t)pixel_bytes;
  out->width = width;
  out->height = height;
  out->row_pad = 0;
  out->fmt = (bpp == 32U) ? IMG_BGRA32 : IMG_BGR24;
  out->bottom_up = ((desc & 0x20U) == 0U) ? 1U : 0U;
  if (avail < (size_t)total_needed)
    out->need_more_bytes = 1;
  return 1;
}

/* =========================================================================
 * VP8L pixel pack & lossless encode / decode
 * ========================================================================= */

static int encode_pixels_vp8l(const WebPConfig *cfg, uint8_t fmt,
                              uint8_t bottom_up, uint32_t width, uint32_t height,
                              uint16_t row_pad, const uint8_t *px,
                              uint8_t **out_webp, size_t *out_len) {
  *out_webp = NULL;
  *out_len = 0;

  WebPPicture pic;
  if (!WebPPictureInit(&pic))
    return 0;
  pic.use_argb = 1;
  pic.width = (int)width;
  pic.height = (int)height;
  if (!WebPPictureAlloc(&pic))
    return 0;

  const size_t bpp = (fmt == IMG_BGRA32 || fmt == IMG_RGBA32) ? 4U : 3U;
  const size_t src_stride = (size_t)width * bpp + (size_t)row_pad;
  const int dst_stride = pic.argb_stride;

  for (uint32_t y = 0; y < height; y++) {
    uint32_t sy = bottom_up ? (height - 1U - y) : y;
    const uint8_t *row = px + (size_t)sy * src_stride;
    uint32_t *dst = pic.argb + (size_t)y * (size_t)dst_stride;

    if (fmt == IMG_BGR24) {
      for (uint32_t x = 0; x < width; x++) {
        dst[x] = 0xFF000000U | ((uint32_t)row[x * 3U + 2U] << 16) |
                 ((uint32_t)row[x * 3U + 1U] << 8) | (uint32_t)row[x * 3U + 0U];
      }
    } else if (fmt == IMG_BGRA32) {
      for (uint32_t x = 0; x < width; x++) {
        dst[x] = ((uint32_t)row[x * 4U + 3U] << 24) |
                 ((uint32_t)row[x * 4U + 2U] << 16) |
                 ((uint32_t)row[x * 4U + 1U] << 8) |
                 (uint32_t)row[x * 4U + 0U];
      }
    } else if (fmt == IMG_RGB24) {
      for (uint32_t x = 0; x < width; x++) {
        dst[x] = 0xFF000000U | ((uint32_t)row[x * 3U + 0U] << 16) |
                 ((uint32_t)row[x * 3U + 1U] << 8) | (uint32_t)row[x * 3U + 2U];
      }
    } else {
      for (uint32_t x = 0; x < width; x++) {
        dst[x] = ((uint32_t)row[x * 4U + 3U] << 24) |
                 ((uint32_t)row[x * 4U + 0U] << 16) |
                 ((uint32_t)row[x * 4U + 1U] << 8) |
                 (uint32_t)row[x * 4U + 2U];
      }
    }
  }

  WebPMemoryWriter writer;
  WebPMemoryWriterInit(&writer);
  pic.writer = WebPMemoryWrite;
  pic.custom_ptr = &writer;

  int ok = VP8LEncodeImage(cfg, &pic);
  WebPPictureFree(&pic);
  if (!ok || !writer.mem || writer.size == 0) {
    WebPMemoryWriterClear(&writer);
    return 0;
  }

  *out_webp = writer.mem;
  *out_len = writer.size;
  return 1;
}

static uint32_t wbpl_crc32(const uint8_t *buf, size_t len) {
  static const uint32_t crc_lut[16] = {
      0x00000000U, 0x1DB71064U, 0x3B6E20C8U, 0x26D930ACU,
      0x76DC4190U, 0x6B6B51F4U, 0x4DB26158U, 0x5005713CU,
      0xEDB88320U, 0xF00F9344U, 0xD6D6A3E8U, 0xCB61B38CU,
      0x9B64C2B0U, 0x86D3D2D4U, 0xA00AE278U, 0xBDBDF21CU};
  uint32_t crc = 0xFFFFFFFFU;
  for (size_t i = 0; i < len; i++) {
    crc ^= buf[i];
    crc = (crc >> 4) ^ crc_lut[crc & 0x0FU];
    crc = (crc >> 4) ^ crc_lut[crc & 0x0FU];
  }
  return crc ^ 0xFFFFFFFFU;
}

static int try_emit_image_record(CLS_CALLBACK callback, void *instance,
                                 const WebPConfig *cfg, uint8_t fmt,
                                 uint8_t bottom_up, uint32_t width,
                                 uint32_t height, uint16_t row_pad,
                                 const uint8_t *px, size_t pixel_bytes,
                                 int *emitted_image) {
  *emitted_image = 0;
  uint8_t *webp_buf = NULL;
  size_t webp_len = 0;

  if (!encode_pixels_vp8l(cfg, fmt, bottom_up, width, height, row_pad, px,
                          &webp_buf, &webp_len)) {
    return CLS_OK; /* Caller will fall back to REC_LITERAL */
  }

  /* REC_IMAGE header is 21 bytes (1+1+1+2+4+4+4+4) vs REC_LITERAL 5 bytes (+16) */
  if (webp_len > (size_t)UINT32_MAX || webp_len + 16U >= pixel_bytes) {
    WebPFree(webp_buf);
    return CLS_OK;
  }

  uint32_t crc = wbpl_crc32(webp_buf, webp_len);

  uint8_t rec_hdr[21];
  rec_hdr[0] = REC_IMAGE;
  rec_hdr[1] = fmt;
  rec_hdr[2] = bottom_up ? IMG_FLAG_BOTTOM_UP : 0U;
  write_le16(rec_hdr + 3, row_pad);
  write_le32(rec_hdr + 5, width);
  write_le32(rec_hdr + 9, height);
  write_le32(rec_hdr + 13, (uint32_t)webp_len);
  write_le32(rec_hdr + 17, crc);

  int rc = write_exact(callback, instance, rec_hdr, sizeof(rec_hdr));
  if (rc == CLS_OK)
    rc = write_exact(callback, instance, webp_buf, webp_len);
  WebPFree(webp_buf);
  if (rc != CLS_OK)
    return rc;

  *emitted_image = 1;
  return CLS_OK;
}

/* =========================================================================
 * Streaming Compression
 * ========================================================================= */

static int cls_webp_compress(CLS_CALLBACK callback, void *instance,
                             const WebpOpts *opts) {
  WebPConfig cfg;
  if (!build_webp_config(opts, &cfg))
    return CLS_ERROR_INVALID_COMPRESSOR;

  uint8_t file_hdr[8] = {WBPL_MAGIC_0, WBPL_MAGIC_1, WBPL_MAGIC_2, WBPL_MAGIC_3,
                         WBPL_FMT_VER, 0, 0, 0};
  int rc = write_exact(callback, instance, file_hdr, sizeof(file_hdr));
  if (rc != CLS_OK)
    return rc;

  if (opts->has_raw) {
    const size_t bpp =
        (opts->raw_fmt == IMG_BGRA32 || opts->raw_fmt == IMG_RGBA32) ? 4U : 3U;
    const size_t frame_bytes =
        (size_t)opts->raw_w * (size_t)opts->raw_h * bpp;
    uint8_t *buf = (uint8_t *)malloc(frame_bytes);
    if (!buf)
      return CLS_ERROR_NOT_ENOUGH_MEMORY;

    for (;;) {
      size_t fill = 0;
      while (fill < frame_bytes) {
        size_t want = frame_bytes - fill;
        if (want > (size_t)INT_MAX)
          want = (size_t)INT_MAX;
        int n = callback(instance, CLS_PARTIAL_READ, buf + fill, (int)want);
        if (n < 0) {
          free(buf);
          return n;
        }
        if (n == 0)
          break;
        fill += (size_t)n;
      }
      if (fill == 0)
        break;

      if (fill == frame_bytes && fill >= opts->min_bytes) {
        int emitted = 0;
        rc = try_emit_image_record(callback, instance, &cfg, opts->raw_fmt, 0,
                                   opts->raw_w, opts->raw_h, 0, buf, fill,
                                   &emitted);
        if (rc != CLS_OK) {
          free(buf);
          return rc;
        }
        if (!emitted) {
          rc = emit_literal(callback, instance, buf, fill);
          if (rc != CLS_OK) {
            free(buf);
            return rc;
          }
        }
      } else {
        rc = emit_literal(callback, instance, buf, fill);
        if (rc != CLS_OK) {
          free(buf);
          return rc;
        }
        if (fill < frame_bytes)
          break;
      }
    }
    free(buf);
    uint8_t eof_rec = REC_EOF;
    return write_exact(callback, instance, &eof_rec, 1U);
  }

  size_t win_cap = (size_t)opts->blk_size;
  if (win_cap < WBPL_MIN_BLK)
    win_cap = WBPL_MIN_BLK;
  uint8_t *win = (uint8_t *)malloc(win_cap);
  if (!win)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  size_t avail = 0;
  int eof = 0;

  for (;;) {
    while (avail < win_cap && !eof) {
      size_t want = win_cap - avail;
      if (want > 1048576U)
        want = 1048576U;
      int n = callback(instance, CLS_PARTIAL_READ, win + avail, (int)want);
      if (n < 0) {
        rc = n;
        goto cleanup;
      }
      if (n == 0) {
        eof = 1;
        break;
      }
      avail += (size_t)n;
    }

    if (avail == 0 && eof)
      break;

    size_t pos = 0;
    while (pos < avail) {
      size_t rem = avail - pos;
      if (!eof && rem < 18U)
        break;

      DetectedImage det;
      int matched = 0;
      if (opts->allow_bmp && win[pos] == 'B' && rem >= 2U &&
          win[pos + 1U] == 'M') {
        matched =
            parse_bmp_header(win + pos, rem, opts->min_bytes,
                             WBPL_MAX_HDR_SCAN + WBPL_MAX_IMG_BYTES, &det);
      }
      if (!matched && opts->allow_tga && rem >= 18U &&
          win[pos + 1U] == 0U && win[pos + 2U] == 2U) {
        matched =
            parse_tga_header(win + pos, rem, opts->min_bytes,
                             WBPL_MAX_HDR_SCAN + WBPL_MAX_IMG_BYTES, &det);
      }

      if (!matched) {
        pos++;
        continue;
      }

      size_t total_img = det.hdr_len + det.pixel_bytes;
      if (det.need_more_bytes && !eof) {
        /* Shift preceding literal bytes first so full image fits into win */
        if (pos > 0) {
          rc = emit_literal(callback, instance, win, pos);
          if (rc != CLS_OK)
            goto cleanup;
          avail -= pos;
          memmove(win, win + pos, avail);
          pos = 0;
        }
        if (total_img > win_cap &&
            total_img <= (WBPL_MAX_HDR_SCAN + WBPL_MAX_IMG_BYTES)) {
          uint8_t *grown = (uint8_t *)realloc(win, total_img);
          if (!grown) {
            rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
            goto cleanup;
          }
          win = grown;
          win_cap = total_img;
        }
        while (avail < total_img && !eof) {
          size_t want = win_cap - avail;
          if (want > 1048576U)
            want = 1048576U;
          int n = callback(instance, CLS_PARTIAL_READ, win + avail, (int)want);
          if (n < 0) {
            rc = n;
            goto cleanup;
          }
          if (n == 0) {
            eof = 1;
            break;
          }
          avail += (size_t)n;
        }
        /* Re-validate BMP/TGA now that pixels are buffered */
        rem = avail;
        matched = 0;
        if (opts->allow_bmp && win[0] == 'B' && rem >= 2U && win[1] == 'M') {
          matched = parse_bmp_header(win, rem, opts->min_bytes, win_cap, &det);
        }
        if (!matched && opts->allow_tga && rem >= 18U && win[1] == 0U &&
            win[2] == 2U) {
          matched = parse_tga_header(win, rem, opts->min_bytes, win_cap, &det);
        }
        if (!matched || det.need_more_bytes) {
          pos = 1;
          continue;
        }
      }

      if (det.need_more_bytes) {
        pos++;
        continue;
      }

      /* Emit preceding literals + exact container header before REC_IMAGE */
      if (pos + det.hdr_len > 0) {
        rc = emit_literal(callback, instance, win, pos + det.hdr_len);
        if (rc != CLS_OK)
          goto cleanup;
      }

      int emitted = 0;
      rc = try_emit_image_record(callback, instance, &cfg, det.fmt,
                                 det.bottom_up, det.width, det.height,
                                 det.row_pad, win + pos + det.hdr_len,
                                 det.pixel_bytes, &emitted);
      if (rc != CLS_OK)
        goto cleanup;

      if (!emitted) {
        rc = emit_literal(callback, instance, win + pos + det.hdr_len,
                          det.pixel_bytes);
        if (rc != CLS_OK)
          goto cleanup;
      }

      size_t consumed = pos + det.hdr_len + det.pixel_bytes;
      avail -= consumed;
      if (avail > 0)
        memmove(win, win + consumed, avail);
      pos = 0;
    }

    if (pos > 0) {
      rc = emit_literal(callback, instance, win, pos);
      if (rc != CLS_OK)
        goto cleanup;
      avail -= pos;
      if (avail > 0)
        memmove(win, win + pos, avail);
    }

    if (eof) {
      if (avail > 0) {
        rc = emit_literal(callback, instance, win, avail);
        if (rc != CLS_OK)
          goto cleanup;
        avail = 0;
      }
      break;
    }
  }

  uint8_t eof_rec = REC_EOF;
  rc = write_exact(callback, instance, &eof_rec, 1U);

cleanup:
  free(win);
  return rc;
}

/* =========================================================================
 * Streaming Decompression (strictly validated)
 * ========================================================================= */

static int cls_webp_decompress(CLS_CALLBACK callback, void *instance) {
  uint8_t hdr[8];
  int eof = 0;
  int rc = read_exact(callback, instance, hdr, sizeof(hdr), &eof);
  if (rc != CLS_OK)
    return rc;
  if (eof)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  if (hdr[0] != WBPL_MAGIC_0 || hdr[1] != WBPL_MAGIC_1 ||
      hdr[2] != WBPL_MAGIC_2 || hdr[3] != WBPL_MAGIC_3 ||
      hdr[4] != WBPL_FMT_VER || hdr[5] != 0 || hdr[6] != 0 || hdr[7] != 0) {
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }

  size_t scratch_cap = 65536U;
  uint8_t *scratch = (uint8_t *)malloc(scratch_cap);
  if (!scratch)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  int saw_eof = 0;
  for (;;) {
    uint8_t rec_type = 0;
    eof = 0;
    rc = read_exact(callback, instance, &rec_type, 1U, &eof);
    if (rc != CLS_OK)
      goto cleanup;
    if (eof) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    if (rec_type == REC_EOF) {
      uint8_t extra = 0;
      int extra_n = callback(instance, CLS_PARTIAL_READ, &extra, 1);
      if (extra_n < 0) {
        rc = extra_n;
        goto cleanup;
      }
      if (extra_n != 0) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      saw_eof = 1;
      break;
    } else if (rec_type == REC_LITERAL) {
      uint8_t lbuf[4];
      rc = read_exact(callback, instance, lbuf, sizeof(lbuf), &eof);
      if (rc != CLS_OK)
        goto cleanup;
      if (eof) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      uint32_t len = read_le32(lbuf);
      if (len > WBPL_MAX_IMG_BYTES) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      size_t rem = (size_t)len;
      while (rem > 0) {
        size_t chunk = (rem > scratch_cap) ? scratch_cap : rem;
        rc = read_exact(callback, instance, scratch, chunk, &eof);
        if (rc != CLS_OK)
          goto cleanup;
        if (eof) {
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
          goto cleanup;
        }
        rc = write_exact(callback, instance, scratch, chunk);
        if (rc != CLS_OK)
          goto cleanup;
        rem -= chunk;
      }
    } else if (rec_type == REC_IMAGE) {
      uint8_t ihdr[20];
      rc = read_exact(callback, instance, ihdr, sizeof(ihdr), &eof);
      if (rc != CLS_OK)
        goto cleanup;
      if (eof) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }

      uint8_t fmt = ihdr[0];
      uint8_t img_flags = ihdr[1];
      uint16_t row_pad = read_le16(ihdr + 2);
      uint32_t width = read_le32(ihdr + 4);
      uint32_t height = read_le32(ihdr + 8);
      uint32_t webp_len = read_le32(ihdr + 12);
      uint32_t expected_crc = read_le32(ihdr + 16);

      if (fmt > IMG_FMT_MAX || (img_flags & ~IMG_FLAG_BOTTOM_UP) != 0U ||
          row_pad > 3U || width == 0U || height == 0U ||
          width > WBPL_MAX_DIM || height > WBPL_MAX_DIM ||
          webp_len < 12U || webp_len > WBPL_MAX_IMG_BYTES) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }

      size_t bpp = (fmt == IMG_BGRA32 || fmt == IMG_RGBA32) ? 4U : 3U;
      if (bpp == 4U && row_pad != 0U) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      uint64_t row_bytes = (uint64_t)width * (uint64_t)bpp;
      uint64_t px_bytes = (row_bytes + (uint64_t)row_pad) * (uint64_t)height;
      if (px_bytes > WBPL_MAX_IMG_BYTES) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }

      uint8_t *webp_buf = (uint8_t *)malloc((size_t)webp_len);
      if (!webp_buf) {
        rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto cleanup;
      }
      rc = read_exact(callback, instance, webp_buf, (size_t)webp_len, &eof);
      if (rc != CLS_OK || eof) {
        free(webp_buf);
        if (eof && rc == CLS_OK)
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }

      if (wbpl_crc32(webp_buf, (size_t)webp_len) != expected_crc) {
        free(webp_buf);
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }

      int dec_w = 0, dec_h = 0;
      if (!WebPGetInfo(webp_buf, (size_t)webp_len, &dec_w, &dec_h) ||
          (uint32_t)dec_w != width || (uint32_t)dec_h != height) {
        free(webp_buf);
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }

      size_t raw_stride = (size_t)row_bytes;
      size_t raw_total = raw_stride * (size_t)height;
      uint8_t *dec_buf = (uint8_t *)malloc(raw_total);
      if (!dec_buf) {
        free(webp_buf);
        rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto cleanup;
      }

      uint8_t *ok_ptr = NULL;
      if (fmt == IMG_BGR24) {
        ok_ptr = WebPDecodeBGRInto(webp_buf, (size_t)webp_len, dec_buf,
                                   raw_total, (int)raw_stride);
      } else if (fmt == IMG_BGRA32) {
        ok_ptr = WebPDecodeBGRAInto(webp_buf, (size_t)webp_len, dec_buf,
                                    raw_total, (int)raw_stride);
      } else if (fmt == IMG_RGB24) {
        ok_ptr = WebPDecodeRGBInto(webp_buf, (size_t)webp_len, dec_buf,
                                   raw_total, (int)raw_stride);
      } else {
        ok_ptr = WebPDecodeRGBAInto(webp_buf, (size_t)webp_len, dec_buf,
                                    raw_total, (int)raw_stride);
      }
      free(webp_buf);
      if (!ok_ptr) {
        free(dec_buf);
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }

      const uint8_t zeros[4] = {0, 0, 0, 0};
      int bottom_up = (img_flags & IMG_FLAG_BOTTOM_UP) != 0U;
      if (!bottom_up && row_pad == 0U) {
        rc = write_exact(callback, instance, dec_buf, raw_total);
      } else {
        for (uint32_t y = 0; y < height; y++) {
          uint32_t sy = bottom_up ? (height - 1U - y) : y;
          rc = write_exact(callback, instance,
                           dec_buf + (size_t)sy * raw_stride, raw_stride);
          if (rc != CLS_OK)
            break;
          if (row_pad > 0U) {
            rc = write_exact(callback, instance, zeros, (size_t)row_pad);
            if (rc != CLS_OK)
              break;
          }
        }
      }
      free(dec_buf);
      if (rc != CLS_OK)
        goto cleanup;
    } else {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }
  }

  if (!saw_eof && rc == CLS_OK)
    rc = CLS_ERROR_BAD_COMPRESSED_DATA;

cleanup:
  free(scratch);
  return rc;
}

/* =========================================================================
 * CLS v0.10 Entry Point
 * ========================================================================= */

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"webp.libwebp-lossless", 0);
    callback(instance, CLS_VERSION, (void *)"1.6.0", 0);
    (void)callback(instance, CLS_DESC, (void *)"Lossless WebP / raw image encoder (libwebp)", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mwebp[:raw=WxH,fmt][:m=0..6][:q=0..100][:bmp|tga][:b=size][:min=size]", 0);
    callback(instance, CLS_THREAD_SAFE, NULL, 1);
    return CLS_OK;
  case CLS_DONE:
  case CLS_FLUSH:
    return CLS_OK;
  case CLS_PREPARE_METHOD: {
    char params[256];
    memset(params, 0, sizeof(params));
    int prc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
      return prc;
    WebpOpts opts;
    if (!parse_webp_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    WebPConfig cfg;
    if (!build_webp_config(&opts, &cfg))
      return CLS_ERROR_INVALID_COMPRESSOR;
    uint64_t comp_mem64 = (uint64_t)opts.blk_size + (uint64_t)(opts.blk_size / 2U) + (8ULL << 20);
    uint64_t dec_mem64 = (uint64_t)opts.blk_size + (uint64_t)(opts.blk_size / 2U) + (8ULL << 20);
    int comp_mem = (comp_mem64 > (uint64_t)INT_MAX) ? INT_MAX : (int)comp_mem64;
    int dec_mem = (dec_mem64 > (uint64_t)INT_MAX) ? INT_MAX : (int)dec_mem64;
    callback(instance, CLS_MEMORY, NULL, comp_mem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, dec_mem);
    callback(instance, CLS_BLOCK, NULL, (int)opts.blk_size);
    return CLS_OK;
  }
  case CLS_COMPRESS: {
    char params[256];
    memset(params, 0, sizeof(params));
    int prc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
      return prc;
    WebpOpts opts;
    if (!parse_webp_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    return cls_webp_compress(callback, instance, &opts);
  }
  case CLS_DECOMPRESS:
    return cls_webp_decompress(callback, instance);
  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
