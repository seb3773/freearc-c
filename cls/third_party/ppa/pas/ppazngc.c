/* zlib-ng's compressor (vendor/zlib-ng: zlib-ng 2.3.3's deflate, its
   generic C, unmodified) for PPA's deflate recipes of kind 2, encoder 4
   (ppazlibng.pas, doc/PREFLATE.md): ppa_zng_compress.

   Unlike zlib's, zlib-ng's levels 1 (deflate_quick), 5 and 6
   (deflate_medium) depend on how a program calls deflate(): the pieces of
   input each call takes, whether Z_FINISH comes with the last piece or in
   a call of its own, and how much room for output each call has. The
   recipe names them (struct ppa_zng_feed), and this file makes those
   calls, as the program did:

   - out mode 0: room for the whole stream in every call;
   - out mode 1: one buffer of size bytes, kept between calls and taken
     again whole once full: libpng's png_compress_IDAT (8192 bytes, its
     zbuffer), Pillow's encoder;
   - out mode 2: each call starts with size bytes and, while deflate fills
     what it has, gets again as many as it has had: CPython's zlib up to
     3.9 and python-zlib-ng (16384 bytes): compressobj's compress() and
     flush(), and compress();
   - out mode 3: each call starts with 32 KiB and, while deflate fills
     what it has, gets the next of CPython's blocks (its
     _BlocksOutputBuffer, from 3.10: 32 KiB, 64 KiB, 256 KiB, 1 MiB, ...,
     256 MiB then on): Python's zlib over zlib-ng (Fedora's).

   No C runtime, as the rest of PPA's C: the memory the caller's, the
   library's other global names under PPA's prefix (ppazngmangle.h, which
   build_c.sh includes first in every file), memcpy and memset from
   ppamemc.c. Built with DISABLE_RUNTIME_CPU_DETECTION: the generic
   functions only (zlib-ng 2.2 and 2.3 give the same bytes with and
   without their SIMD ones: checked). */
#include "ppazngmangle.h"
#include "zbuild.h"
#include "zlib-ng.h"
#include "crc32.h"
#include "arch_functions.h"

/* zlib-ng's default allocator (zutil_p.h's malloc and free: ppa_zng_nomalloc
   and ppa_zng_nofree), never called: ppa_zng_compress always gives its own */
void *malloc(size_t n) { (void)n; return 0; }
void free(void *p) { (void)p; }

/* the CRC-32 a gzip stream needs (deflateInit2 with windowBits 16 + n),
   never called: PPA makes zlib and raw streams only, and leaves zlib-ng's
   CRC-32 out (its tables) */
uint32_t Z_EXPORT PREFIX(crc32)(uint32_t crc, const unsigned char *buf, uint32_t len) {
  (void)buf; (void)len; return crc;
}
void crc32_fold_copy_c(crc32_fold *crc, uint8_t *dst, const uint8_t *src, size_t len) {
  (void)crc; (void)dst; (void)src; (void)len;
}
uint32_t crc32_fold_final_c(crc32_fold *crc) { (void)crc; return 0; }
uint32_t crc32_fold_reset_c(crc32_fold *crc) { (void)crc; return 0; }

typedef void *(*ppa_alloc_fn)(size_t);
typedef void (*ppa_release_fn)(void *);

/* zlib-ng's zalloc and zfree over the caller's functions (opaque) */
typedef struct { ppa_alloc_fn alloc; ppa_release_fn release; } mem_t;
static void *zalloc_fn(void *opaque, unsigned items, unsigned size) {
  mem_t *m = (mem_t *)opaque;
  if (size && items > (size_t)-1 / size) return 0;
  return m->alloc((size_t)items * size);
}
static void zfree_fn(void *opaque, void *p) { ((mem_t *)opaque)->release(p); }

/* how the program called deflate() (doc/PREFLATE.md) */
typedef struct {
  int32_t level, strategy, memLevel, windowBits; /* deflateInit2's; windowBits < 0: raw */
  int32_t finSep;      /* 1: Z_FINISH in a call of its own, with no input */
  int32_t outMode;     /* 0 to 3: above */
  uint32_t outSize;    /* out modes 1 and 2 */
  int32_t nRuns;       /* the input's pieces: runs of runCount pieces of runSize */
  const uint32_t *runCount, *runSize;    /* bytes; the runs cover the input exactly; 0 runs: one piece */
} ppa_zng_feed;

/* where the output goes: out (cap bytes); and, when expect is given, the
   deflate data it must hold after its zlib header (skip bytes): the
   search, which stops at the first byte that differs. The data's last
   byte holds the bits after the last block (the framing's endPad): not
   compared. */
typedef struct {
  unsigned char *out;
  size_t cap, n, skip;
  const unsigned char *expect;
  size_t expectLen;
  int bad;
} sink_t;

static int take(sink_t *k, size_t used) {
  if (k->expect) {
    size_t i;
    for (i = 0; i < used; i++) {
      size_t at = k->n + i;
      if (at < k->skip) continue;
      at -= k->skip;
      if (at + 1 < k->expectLen && k->out[k->n + i] != k->expect[at]) { k->bad = 1; return 0; }
    }
  }
  k->n += used;
  return 1;
}

/* one deflate() call with flush, its output room as the feed's mode says
   (out mode 1's buffer left in *left between calls); 0 on an error or a
   byte the search's stream does not have */
static int one_call(zng_stream *z, sink_t *k, const ppa_zng_feed *f, int flush, size_t *left, int *ret) {
  size_t room, before, used;
  if (f->outMode == 1) {
    if (*left == 0) *left = f->outSize;
    room = *left;
  } else room = k->cap - k->n;
  /* room past the sink's end is never used: the sink holds the most
     deflate writes (ppa_zng_bound); what it has left stands for it */
  before = room < k->cap - k->n ? room : k->cap - k->n;
  if (before == 0 || before > 0xFFFFFFFFu) return 0;
  z->next_out = k->out + k->n;
  z->avail_out = (uint32_t)before;
  *ret = zng_deflate(z, flush);
  if (*ret != Z_OK && *ret != Z_STREAM_END && *ret != Z_BUF_ERROR) return 0;
  used = before - z->avail_out;
  if (!take(k, used)) return 0;
  /* the sink full: more than deflate ever writes */
  if (z->avail_out == 0 && before < room) return 0;
  if (f->outMode == 1) *left = room - used;
  return 1;
}

/* the program's calls for one piece of input (n bytes at in, flush) */
static int piece(zng_stream *z, sink_t *k, const ppa_zng_feed *f, const unsigned char *in, size_t n,
                 int flush, size_t *left) {
  int ret = Z_OK;
  z->next_in = in;
  z->avail_in = (uint32_t)n;
  if (f->outMode == 1) {
    /* libpng's loop: a call while there is input (or until the stream's
       end, at Z_FINISH), the buffer taken again whole once full */
    for (;;) {
      if (!one_call(z, k, f, flush, left, &ret)) return 0;
      if (ret == Z_STREAM_END) return flush == Z_FINISH;
      if (z->avail_in == 0 && flush != Z_FINISH) return 1;
    }
  }
  if (f->outMode >= 2) {
    /* CPython's: size bytes, then as many again as it has had (up to
       3.9), or its next block (3.10 on), while deflate fills them; for
       each piece (a compress() or a flush() call) */
    static const uint32_t blocks[] = {
      32u << 10, 64u << 10, 256u << 10, 1u << 20, 4u << 20, 8u << 20, 16u << 20, 16u << 20,
      32u << 20, 32u << 20, 32u << 20, 32u << 20, 64u << 20, 64u << 20, 128u << 20, 128u << 20, 256u << 20
    };
    size_t had = 0, room = f->outMode == 2 ? f->outSize : blocks[0], before;
    unsigned b = 0;
    do {
      /* room past the sink's end is never used: the sink holds the most
         deflate writes (ppa_zng_bound); what it has left stands for it */
      before = room < k->cap - k->n ? room : k->cap - k->n;
      if (before == 0 || before > 0xFFFFFFFFu) return 0;
      z->next_out = k->out + k->n;
      z->avail_out = (uint32_t)before;
      ret = zng_deflate(z, flush);
      if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) return 0;
      if (!take(k, before - z->avail_out)) return 0;
      /* the sink full: more than deflate ever writes */
      if (z->avail_out == 0 && before < room) return 0;
      had += room;
      if (f->outMode == 2) room = had;
      else {
        if (b + 1 < sizeof blocks / sizeof blocks[0]) b++;
        room = blocks[b];
      }
    } while (z->avail_out == 0);
    return flush != Z_FINISH || ret == Z_STREAM_END;
  }
  /* out mode 0: room for all of it */
  if (!one_call(z, k, f, flush, left, &ret)) return 0;
  if (flush == Z_FINISH) return ret == Z_STREAM_END;
  return z->avail_in == 0;
}

/* the search's quick test, for a feed of one piece (no runs): the first
   PREFIX bytes in one call of Z_NO_FLUSH, with f's room for output; the
   bytes zlib-ng writes then are the first ones the whole call writes (its
   blocks before the end of the piece do not see past it), so they must be
   the stream's. 1 when they are (or the input is short), 0 otherwise. */
#define PREFIX_BYTES (1u << 18)
static int prefix_ok(const ppa_zng_feed *f, const unsigned char *in, size_t n, sink_t *k, mem_t *m) {
  zng_stream z;
  size_t left = 0;
  int ok;
  if (n <= 2 * (size_t)PREFIX_BYTES) return 1;
  memset(&z, 0, sizeof z);
  z.zalloc = zalloc_fn;
  z.zfree = zfree_fn;
  z.opaque = m;
  if (zng_deflateInit2(&z, f->level, Z_DEFLATED, f->windowBits, f->memLevel, f->strategy) != Z_OK) return 0;
  k->n = 0;
  k->bad = 0;
  ok = piece(&z, k, f, in, PREFIX_BYTES, Z_NO_FLUSH, &left);
  zng_deflateEnd(&z);
  k->n = 0;
  return ok && !k->bad;
}

/* n bytes at in -> the stream zlib-ng writes when called as f says, at
   out (cap bytes): its length (with the zlib header and Adler-32 when
   f->windowBits > 0), or 0 when f is not one deflateInit2 takes, cap is
   too short, alloc gave no memory, or (expect given) its deflate data is
   not expect's expectLen bytes (all but the last compared). */
size_t ppa_zng_compress(const ppa_zng_feed *f, const void *in, size_t n, void *out, size_t cap,
                        const void *expect, size_t expectLen, ppa_alloc_fn alloc, ppa_release_fn release) {
  zng_stream z;
  mem_t m;
  sink_t k;
  size_t at = 0, left = 0, step;
  int32_t run = 0;
  uint32_t used = 0;
  int ok = 1;
  if (!f || !alloc || !release || (n && !in) || !out) return 0;
  if (f->outMode < 0 || f->outMode > 3 || ((f->outMode == 1 || f->outMode == 2) != (f->outSize != 0)) || f->nRuns < 0)
    return 0;
  if (f->nRuns && (!f->runCount || !f->runSize)) return 0;
  if (f->nRuns) {
    /* the pieces, exactly the input: a recipe names one feed */
    uint64_t total = 0;
    int32_t r;
    for (r = 0; r < f->nRuns; r++) {
      if (f->runCount[r] == 0 || f->runSize[r] == 0) return 0;
      total += (uint64_t)f->runCount[r] * f->runSize[r];
      if (total > n) return 0;
    }
    if (total != n) return 0;
  }
  m.alloc = alloc;
  m.release = release;
  memset(&z, 0, sizeof z);
  z.zalloc = zalloc_fn;
  z.zfree = zfree_fn;
  z.opaque = &m;
  if (zng_deflateInit2(&z, f->level, Z_DEFLATED, f->windowBits, f->memLevel, f->strategy) != Z_OK) return 0;
  k.out = (unsigned char *)out;
  k.cap = cap;
  k.n = 0;
  k.expect = (const unsigned char *)expect;
  k.expectLen = expectLen;
  k.skip = f->windowBits > 0 ? 2 : 0;
  k.bad = 0;
  if (k.expect && f->nRuns == 0 && !prefix_ok(f, (const unsigned char *)in, n, &k, &m)) {
    zng_deflateEnd(&z);
    return 0;
  }
  for (;;) {
    int last, flush;
    if (f->nRuns == 0) step = n - at;
    else {
      step = f->runSize[run];
      if (++used >= f->runCount[run] && run + 1 < f->nRuns) { run++; used = 0; }
    }
    if (step > n - at) step = n - at;
    if (step > 0xFFFFFFFFu) step = 0xFFFFFFFFu;
    last = at + step == n;
    flush = last && !f->finSep ? Z_FINISH : Z_NO_FLUSH;
    if (step || !f->finSep) {
      if (!piece(&z, &k, f, (const unsigned char *)in + at, step, flush, &left)) { ok = 0; break; }
    }
    at += step;
    if (last) {
      if (f->finSep && !piece(&z, &k, f, (const unsigned char *)in + at, 0, Z_FINISH, &left)) ok = 0;
      break;
    }
  }
  zng_deflateEnd(&z);
  if (!ok || k.bad) return 0;
  /* the whole data, and the Adler-32 after it */
  if (k.expect && k.n != k.skip + k.expectLen + (k.skip ? 4 : 0)) return 0;
  return k.n;
}

/* the most ppa_zng_compress writes for n bytes, with any parameters and
   feed (the zlib frame included), out mode 0's room */
size_t ppa_zng_bound(size_t n) {
  /* zlib-ng's deflateBound with no stream: its worst case for any level
     (stored blocks), plus the frame and a margin for a stream ended in
     pieces */
  return zng_deflateBound(0, n) + 64;
}
