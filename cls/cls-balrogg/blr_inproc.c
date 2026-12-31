/*
 * blr_inproc.c - Tracked heap allocator, 8-slot memory VFS, longjmp abort
 * recovery, and codec dispatcher for in-process balrogg CLS usage.
 *
 * Compiled WITHOUT blr_inproc_shims.h so it talks directly to libc malloc/free
 * while implementing blr_mem_* and blr_vfs_* for vendored balrogg objects.
 */

#define BLR_INPROC 1
#define BLR_NO_MMAP 1
#define BLR_ALLOW_FREE 1

#include <limits.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "blr_inproc.h"
#include "sys/common.h"
#include "sys/crc.h"
#include "sys/file.h"
#include "fmt/arc.h"
#include "vorbis/vorbis.h"
#if !defined(BLR_VORBIS_ONLY) || defined(BLR_WITH_OPUS)
#include "opus/opus.h"
#endif
#ifndef BLR_VORBIS_ONLY
#include "mp3/mp3.h"
#include "mod/mod.h"
#include "it/it.h"
#endif

#define BLR_ALLOC_MAGIC 0x424C5241u /* "BLRA" */
#define BLR_VFS_MAX     8
#define BLR_VFS_HANDLES 16

static size_t g_vfs_max_output = 0;

typedef struct BlrAllocHdr {
  struct BlrAllocHdr* prev;
  struct BlrAllocHdr* next;
  size_t size;
  int persist;
  uint32_t magic;
} BlrAllocHdr;

typedef struct {
  char name[64];
  uint8_t* data;
  size_t len;
  size_t cap;
  int used;
  int owned;
  int writable;
} BlrVfsSlot;

typedef struct {
  int slot;
  size_t pos;
  int writable;
  int err;
  int active;
} BlrVfsFile;

static BlrAllocHdr* g_alloc_head = NULL;
static int g_alloc_persist = 0;

static BlrVfsSlot g_vfs[BLR_VFS_MAX];
static BlrVfsFile g_vfiles[BLR_VFS_HANDLES];

static jmp_buf g_abort_jmp;
static volatile int g_abort_active = 0;
static volatile int g_abort_code = 0;

static int is_std_stream(FILE* f) {
  return f == stdin || f == stdout || f == stderr;
}

static int find_slot(const char* path) {
  if (!path || !path[0]) return -1;
  for (int i = 0; i < BLR_VFS_MAX; i++) {
    if (g_vfs[i].used && strcmp(g_vfs[i].name, path) == 0) return i;
  }
  return -1;
}

static int alloc_slot(const char* path, int writable) {
  if (!path || !path[0] || strlen(path) >= sizeof(g_vfs[0].name)) return -1;
  int idx = find_slot(path);
  if (idx >= 0) {
    if (g_vfs[idx].owned && g_vfs[idx].data) blr_mem_free(g_vfs[idx].data);
    g_vfs[idx].data = NULL;
    g_vfs[idx].len = 0;
    g_vfs[idx].cap = 0;
    g_vfs[idx].owned = 1;
    g_vfs[idx].writable = writable;
    return idx;
  }
  for (int i = 0; i < BLR_VFS_MAX; i++) {
    if (!g_vfs[i].used) {
      g_vfs[i].used = 1;
      memcpy(g_vfs[i].name, path, strlen(path) + 1);
      g_vfs[i].data = NULL;
      g_vfs[i].len = 0;
      g_vfs[i].cap = 0;
      g_vfs[i].owned = 1;
      g_vfs[i].writable = writable;
      return i;
    }
  }
  return -1;
}

static void vfs_clear(void) {
  for (int i = 0; i < BLR_VFS_HANDLES; i++) {
    g_vfiles[i].active = 0;
    g_vfiles[i].slot = -1;
  }
  for (int i = 0; i < BLR_VFS_MAX; i++) {
    if (g_vfs[i].used && g_vfs[i].owned && g_vfs[i].data) {
      blr_mem_free(g_vfs[i].data);
    }
    memset(&g_vfs[i], 0, sizeof(g_vfs[i]));
  }
}

static void alloc_link(BlrAllocHdr* h) {
  h->prev = NULL;
  h->next = g_alloc_head;
  if (g_alloc_head) g_alloc_head->prev = h;
  g_alloc_head = h;
}

static void alloc_unlink(BlrAllocHdr* h) {
  if (h->prev) h->prev->next = h->next;
  else g_alloc_head = h->next;
  if (h->next) h->next->prev = h->prev;
  h->prev = NULL;
  h->next = NULL;
}

static void alloc_sweep(void) {
  BlrAllocHdr* cur = g_alloc_head;
  while (cur) {
    BlrAllocHdr* nxt = cur->next;
    if (!cur->persist) {
      alloc_unlink(cur);
      cur->magic = 0;
      free(cur);
    }
    cur = nxt;
  }
}

void* blr_mem_alloc(size_t n) {
  size_t req = n ? n : 1u;
  if (req > SIZE_MAX - sizeof(BlrAllocHdr)) return NULL;
  BlrAllocHdr* h = (BlrAllocHdr*)malloc(sizeof(BlrAllocHdr) + req);
  if (!h) return NULL;
  h->size = req;
  h->persist = g_alloc_persist;
  h->magic = BLR_ALLOC_MAGIC;
  alloc_link(h);
  return (void*)(h + 1);
}

void* blr_mem_calloc(size_t n, size_t size) {
  if (size && n > SIZE_MAX / size) return NULL;
  size_t tot = n * size;
  size_t req = tot ? tot : 1u;
  if (req > SIZE_MAX - sizeof(BlrAllocHdr)) return NULL;
  BlrAllocHdr* h = (BlrAllocHdr*)calloc(1u, sizeof(BlrAllocHdr) + req);
  if (!h) return NULL;
  h->size = req;
  h->persist = g_alloc_persist;
  h->magic = BLR_ALLOC_MAGIC;
  alloc_link(h);
  return (void*)(h + 1);
}

void* blr_mem_realloc(void* p, size_t n) {
  if (!p) return blr_mem_alloc(n);
  BlrAllocHdr* old_h = ((BlrAllocHdr*)p) - 1;
  if (old_h->magic != BLR_ALLOC_MAGIC) return realloc(p, n);
  size_t req = n ? n : 1u;
  if (req > SIZE_MAX - sizeof(BlrAllocHdr)) return NULL;
  int persist = old_h->persist;
  alloc_unlink(old_h);
  BlrAllocHdr* nh = (BlrAllocHdr*)realloc(old_h, sizeof(BlrAllocHdr) + req);
  if (!nh) {
    alloc_link(old_h);
    return NULL;
  }
  nh->size = req;
  nh->persist = persist;
  nh->magic = BLR_ALLOC_MAGIC;
  alloc_link(nh);
  return (void*)(nh + 1);
}

void blr_mem_free(void* p) {
  if (!p) return;
  BlrAllocHdr* h = ((BlrAllocHdr*)p) - 1;
  if (h->magic != BLR_ALLOC_MAGIC) {
    free(p);
    return;
  }
  alloc_unlink(h);
  h->magic = 0;
  free(h);
}

void blr_inproc_abort(int code) {
  g_abort_code = code ? code : BLR_EXIT_REFUSED;
  if (g_abort_active) {
    longjmp(g_abort_jmp, g_abort_code);
  }
  abort();
}

int blr_vfs_exists(const char* path) {
  return find_slot(path) >= 0 ? 1 : 0;
}

int blr_vfs_read_view(const char* path, const uint8_t** out_data,
                      size_t* out_len) {
  int idx = find_slot(path);
  if (idx < 0) return 0;
  *out_data = g_vfs[idx].data;
  *out_len = g_vfs[idx].len;
  return 1;
}

int blr_vfs_alloc_writable(const char* path) {
  return alloc_slot(path, 1);
}

void blr_vfs_commit_heap(int slot, uint8_t* heap, size_t len, size_t cap) {
  if (slot < 0 || slot >= BLR_VFS_MAX || !g_vfs[slot].used) {
    blr_mem_free(heap);
    return;
  }
  if (g_vfs[slot].owned && g_vfs[slot].data) {
    blr_mem_free(g_vfs[slot].data);
  }
  g_vfs[slot].data = heap;
  g_vfs[slot].len = len;
  g_vfs[slot].cap = cap;
  g_vfs[slot].owned = 1;
}

static BlrVfsFile* as_vfile(FILE* f) {
  if (!f || is_std_stream(f)) return NULL;
  BlrVfsFile* vf = (BlrVfsFile*)(void*)f;
  if (vf < g_vfiles || vf >= g_vfiles + BLR_VFS_HANDLES || !vf->active) {
    return NULL;
  }
  return vf;
}

FILE* blr_vfs_fopen(const char* path, const char* mode) {
  if (!path || !mode) return NULL;
  int wr = (strchr(mode, 'w') != NULL || strchr(mode, '+') != NULL);
  int slot = wr ? alloc_slot(path, 1) : find_slot(path);
  if (slot < 0) return NULL;
  for (int i = 0; i < BLR_VFS_HANDLES; i++) {
    if (!g_vfiles[i].active) {
      g_vfiles[i].active = 1;
      g_vfiles[i].slot = slot;
      g_vfiles[i].pos = 0;
      g_vfiles[i].writable = wr;
      g_vfiles[i].err = 0;
      return (FILE*)(void*)&g_vfiles[i];
    }
  }
  return NULL;
}

int blr_vfs_fclose(FILE* f) {
  if (is_std_stream(f)) return 0;
  BlrVfsFile* vf = as_vfile(f);
  if (!vf) return EOF;
  vf->active = 0;
  vf->slot = -1;
  return 0;
}

size_t blr_vfs_fread(void* ptr, size_t size, size_t nmemb, FILE* f) {
  BlrVfsFile* vf = as_vfile(f);
  if (!vf || size == 0 || nmemb == 0) return 0;
  BlrVfsSlot* s = &g_vfs[vf->slot];
  if (vf->pos >= s->len) return 0;
  size_t avail = s->len - vf->pos;
  size_t want_items = avail / size;
  if (want_items > nmemb) want_items = nmemb;
  size_t bytes = want_items * size;
  if (bytes > 0) {
    memcpy(ptr, s->data + vf->pos, bytes);
    vf->pos += bytes;
  }
  return want_items;
}

size_t blr_vfs_fwrite(const void* ptr, size_t size, size_t nmemb, FILE* f) {
  if (is_std_stream(f)) return nmemb;
  BlrVfsFile* vf = as_vfile(f);
  if (!vf || !vf->writable || size == 0 || nmemb == 0) return 0;
  if (nmemb > SIZE_MAX / size) {
    vf->err = 1;
    return 0;
  }
  size_t bytes = size * nmemb;
  BlrVfsSlot* s = &g_vfs[vf->slot];
  if (bytes > SIZE_MAX - vf->pos) {
    vf->err = 1;
    return 0;
  }
  size_t need = vf->pos + bytes;
  if (g_vfs_max_output > 0 && need > g_vfs_max_output) {
    vf->err = 1;
    return 0;
  }
  if (need > s->cap) {
    size_t ncap = s->cap ? s->cap : 4096u;
    while (ncap < need) {
      if (ncap > SIZE_MAX / 2u) {
        ncap = need;
        break;
      }
      ncap *= 2u;
    }
    uint8_t* nd = (uint8_t*)blr_mem_realloc(s->data, ncap);
    if (!nd) {
      vf->err = 1;
      return 0;
    }
    if (ncap > s->cap) memset(nd + s->cap, 0, ncap - s->cap);
    s->data = nd;
    s->cap = ncap;
  }
  if (vf->pos > s->len) memset(s->data + s->len, 0, vf->pos - s->len);
  memcpy(s->data + vf->pos, ptr, bytes);
  vf->pos += bytes;
  if (vf->pos > s->len) s->len = vf->pos;
  return nmemb;
}

int blr_vfs_fseeko(FILE* f, int64_t off, int whence) {
  BlrVfsFile* vf = as_vfile(f);
  if (!vf) return -1;
  BlrVfsSlot* s = &g_vfs[vf->slot];
  int64_t base = 0;
  if (whence == SEEK_SET) base = 0;
  else if (whence == SEEK_CUR) base = (int64_t)vf->pos;
  else if (whence == SEEK_END) base = (int64_t)s->len;
  else return -1;
  int64_t dst = base + off;
  if (dst < 0 || (uint64_t)dst > (uint64_t)SIZE_MAX) return -1;
  vf->pos = (size_t)dst;
  return 0;
}

int blr_vfs_fseek(FILE* f, long off, int whence) {
  return blr_vfs_fseeko(f, (int64_t)off, whence);
}

int64_t blr_vfs_ftello(FILE* f) {
  BlrVfsFile* vf = as_vfile(f);
  if (!vf) return -1;
  return (int64_t)vf->pos;
}

long blr_vfs_ftell(FILE* f) {
  int64_t p = blr_vfs_ftello(f);
  if (p < 0 || p > LONG_MAX) return -1;
  return (long)p;
}

int blr_vfs_ferror(FILE* f) {
  if (is_std_stream(f)) return 0;
  BlrVfsFile* vf = as_vfile(f);
  return vf ? vf->err : 1;
}

int blr_vfs_fflush(FILE* f) {
  (void)f;
  return 0;
}

int blr_vfs_fputc(int c, FILE* f) {
  if (is_std_stream(f)) return (unsigned char)c;
  uint8_t b = (uint8_t)c;
  return blr_vfs_fwrite(&b, 1u, 1u, f) == 1u ? b : EOF;
}

int blr_vfs_fputs(const char* s, FILE* f) {
  if (is_std_stream(f)) return 0;
  if (!s) return EOF;
  size_t len = strlen(s);
  return blr_vfs_fwrite(s, 1u, len, f) == len ? 0 : EOF;
}

int blr_vfs_fprintf(FILE* f, const char* fmt, ...) {
  (void)f;
  (void)fmt;
  return 0;
}

int blr_vfs_vfprintf(FILE* f, const char* fmt, va_list ap) {
  (void)f;
  (void)fmt;
  (void)ap;
  return 0;
}

int blr_vfs_remove(const char* path) {
  int idx = find_slot(path);
  if (idx < 0) return -1;
  for (int i = 0; i < BLR_VFS_HANDLES; i++) {
    if (g_vfiles[i].active && g_vfiles[i].slot == idx) {
      g_vfiles[i].active = 0;
      g_vfiles[i].slot = -1;
    }
  }
  if (g_vfs[idx].owned && g_vfs[idx].data) blr_mem_free(g_vfs[idx].data);
  memset(&g_vfs[idx], 0, sizeof(g_vfs[idx]));
  return 0;
}

static int register_borrowed_input(const char* name, const uint8_t* data,
                                   size_t len) {
  int idx = alloc_slot(name, 0);
  if (idx < 0) return -1;
  g_vfs[idx].data = (uint8_t*)(uintptr_t)data;
  g_vfs[idx].len = len;
  g_vfs[idx].cap = len;
  g_vfs[idx].owned = 0;
  g_vfs[idx].writable = 0;
  return idx;
}

enum {
  BLR_KIND_NONE = 0,
  BLR_KIND_VORBIS,
  BLR_KIND_OPUS,
  BLR_KIND_MP3,
  BLR_KIND_MOD,
  BLR_KIND_IT,
  BLR_KIND_S3M,
  BLR_KIND_XM
};

static int sniff_mem(const char* path, const uint8_t* data, size_t len,
                     unsigned fmt_mask) {
  if (len >= 28u && memcmp(data, "OggS", 4) == 0) {
    size_t at = 27u + data[26];
    if (at + 8u <= len) {
      if (memcmp(data + at, "\001vorbis", 7) == 0) {
        return (fmt_mask & BLR_FMT_VORBIS) ? BLR_KIND_VORBIS : BLR_KIND_NONE;
      }
#if !defined(BLR_VORBIS_ONLY) || defined(BLR_WITH_OPUS)
      if (memcmp(data + at, "OpusHead", 8) == 0) {
        return (fmt_mask & BLR_FMT_OPUS) ? BLR_KIND_OPUS : BLR_KIND_NONE;
      }
#endif
    }
    return BLR_KIND_NONE;
  }
#ifndef BLR_VORBIS_ONLY
  if (fmt_mask & BLR_FMT_IT) {
    int k = it_sniff(path);
    if (k == IT_FS3M) return BLR_KIND_S3M;
    if (k == IT_FXM) return BLR_KIND_XM;
    if (k) return BLR_KIND_IT;
  }
  if ((fmt_mask & BLR_FMT_MOD) && mod_sniff(path)) return BLR_KIND_MOD;
  if (fmt_mask & BLR_FMT_MP3) {
    size_t peek_len = len < (1u << 20) ? len : (1u << 20);
    if (peek_len > 0 && mp3_sniff(data, peek_len, peek_len == len)) {
      return BLR_KIND_MP3;
    }
  }
#else
  (void)path;
#endif
  return BLR_KIND_NONE;
}

static int take_vfs_output(const char* name, uint8_t** out_data,
                           size_t* out_len) {
  int idx = find_slot(name);
  if (idx < 0 || !g_vfs[idx].used) return 0;
  size_t n = g_vfs[idx].len;
  uint8_t* copy = (uint8_t*)malloc(n ? n : 1u);
  if (!copy) return 0;
  if (n > 0 && g_vfs[idx].data) memcpy(copy, g_vfs[idx].data, n);
  *out_data = copy;
  *out_len = n;
  return 1;
}

static void abort_cleanup_all(void) {
#if !defined(BLR_VORBIS_ONLY) || defined(BLR_WITH_OPUS)
  blr_opus_inproc_abort();
#endif
  bf_doom(NULL);
  vfs_clear();
  alloc_sweep();
}

void balrogg_inproc_warmup(void) {
  static int done = 0;
  if (done) return;
  blr_no_mmap = 1;
  g_alloc_persist = 1;
  crc32c_ready();
  blr_vorbis_warmup();
  g_alloc_persist = 0;
  done = 1;
}

int balrogg_encode_mem(const uint8_t* in_data, size_t in_len, int level,
                       unsigned fmt_mask, uint8_t** out_data, size_t* out_len) {
  *out_data = NULL;
  *out_len = 0;
  if (!in_data || in_len < 28u) return BLR_ENC_REFUSED;

  balrogg_inproc_warmup();
  vfs_clear();
  bf_doom("@out");
  arc_sum_set(0);

  if (register_borrowed_input("@in", in_data, in_len) < 0) {
    vfs_clear();
    return BLR_ENC_ERROR;
  }

  const int kind = sniff_mem("@in", in_data, in_len, fmt_mask);
  if (kind == BLR_KIND_NONE) {
    bf_doom(NULL);
    vfs_clear();
    return BLR_ENC_REFUSED;
  }

  uint32_t crc = crc32c(0u, in_data, in_len);
  arc_sum_set(crc);

  g_abort_active = 1;
  if (setjmp(g_abort_jmp) != 0) {
    g_abort_active = 0;
    abort_cleanup_all();
    return BLR_ENC_REFUSED;
  }

  int eff_level = (level < 1 || level > BLR_NLEV) ? 8 : level;
  int rc = BLR_EXIT_OK;
  switch (kind) {
    case BLR_KIND_VORBIS:
      vb_pack("@in", "@out", vb_level_cfg(eff_level, vb_classify("@in")));
      break;
#if !defined(BLR_VORBIS_ONLY) || defined(BLR_WITH_OPUS)
    case BLR_KIND_OPUS: {
      int cfg[OC_N];
      for (int i = 0; i < OC_N; i++) cfg[i] = opus_level_cfg(eff_level, i);
      rc = opus_pack_classed("@in", "@out", cfg);
      break;
    }
#endif
#ifndef BLR_VORBIS_ONLY
    case BLR_KIND_MP3:
      rc = mp3_pack("@in", "@out", mp3_level_cfg(eff_level));
      break;
    case BLR_KIND_MOD:
      rc = mod_pack("@in", "@out", mod_level_cfg(eff_level),
                    mod_level_scfg(eff_level));
      break;
    case BLR_KIND_IT:
    case BLR_KIND_S3M:
    case BLR_KIND_XM: {
      it_cfg c;
      int f = (kind == BLR_KIND_S3M) ? IT_FS3M
            : (kind == BLR_KIND_XM)  ? IT_FXM
                                     : IT_FIT;
      it_level(eff_level, f, &c);
      rc = it_pack("@in", "@out", &c, f);
      break;
    }
#endif
    default:
      rc = BLR_EXIT_REFUSED;
      break;
  }

  g_abort_active = 0;

  if (rc != BLR_EXIT_OK) {
    abort_cleanup_all();
    return BLR_ENC_REFUSED;
  }

  uint8_t* res = NULL;
  size_t res_len = 0;
  int got = take_vfs_output("@out", &res, &res_len);
  abort_cleanup_all();

  if (!got || res_len == 0 || res_len >= in_len) {
    free(res);
    return BLR_ENC_REFUSED;
  }
  *out_data = res;
  *out_len = res_len;
  return BLR_ENC_OK;
}

int balrogg_decode_mem(const uint8_t* in_data, size_t in_len,
                       uint8_t** out_data, size_t* out_len) {
  return balrogg_decode_mem_capped(in_data, in_len, 0, out_data, out_len);
}

int balrogg_decode_mem_capped(const uint8_t* in_data, size_t in_len,
                              size_t max_out, uint8_t** out_data,
                              size_t* out_len) {
  *out_data = NULL;
  *out_len = 0;
  if (!in_data || in_len < ARC_HDRLEN) return -1;

  u32 want_crc = 0;
  size_t peek_n = in_len < (ARC_OGGHDR + 16u) ? in_len : (ARC_OGGHDR + 16u);
  if (!arc_sum_peek(in_data, peek_n, &want_crc)) return -1;

  balrogg_inproc_warmup();
  vfs_clear();
  g_vfs_max_output = max_out;
  bf_doom("@out");
  arc_sum_set(0);

  if (register_borrowed_input("@in", in_data, in_len) < 0) {
    g_vfs_max_output = 0;
    vfs_clear();
    return -1;
  }

  g_abort_active = 1;
  if (setjmp(g_abort_jmp) != 0) {
    g_abort_active = 0;
    g_vfs_max_output = 0;
    abort_cleanup_all();
    return -1;
  }

  int rc = BLR_EXIT_OK;
#if !defined(BLR_VORBIS_ONLY) || defined(BLR_WITH_OPUS)
  if (arc_is(in_data, in_len) && (in_data[ARC_MAGLEN + 1] & ARC_KOPUS)) {
    rc = opus_unpack("@in", "@out");
  } else
#endif
#ifndef BLR_VORBIS_ONLY
  if (mp3_is_archive("@in")) {
    rc = mp3_unpack("@in", "@out");
  } else if (mod_is_archive("@in")) {
    rc = mod_unpack("@in", "@out");
  } else if (it_is_archive("@in")) {
    rc = it_unpack("@in", "@out");
  } else {
    vb_unpack("@in", "@out");
  }
#else
  vb_unpack("@in", "@out");
#endif

  g_abort_active = 0;
  g_vfs_max_output = 0;
  if (rc != BLR_EXIT_OK) {
    abort_cleanup_all();
    return -1;
  }

  uint8_t* res = NULL;
  size_t res_len = 0;
  int got = take_vfs_output("@out", &res, &res_len);
  bf_doom(NULL);
  vfs_clear();
  alloc_sweep();

  if (!got || crc32c(0u, res, res_len) != want_crc) {
    free(res);
    return -1;
  }
  *out_data = res;
  *out_len = res_len;
  return 0;
}

