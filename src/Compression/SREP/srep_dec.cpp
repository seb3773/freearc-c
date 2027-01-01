#ifndef _WIN32
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#define _LARGEFILE_SOURCE 1
#endif

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wchar.h>
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include "srep_dec.h"

enum {
  DEC_OK = 0,
  DEC_ERR = -1,
  DEC_METHOD = -2,
  DEC_MEM = -5,
  DEC_IO = -6,
  DEC_DATA = -7,
  DEC_WRITE = -11
};

static const uint32_t kBulat = 0x26351817u;
static const uint32_t kSrep = 0x50455253u;
static const uint64_t kDefaultLimit = 64ull << 20;

static uint32_t ld32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static uint64_t clamp_ram(uint64_t limit) {
  uint64_t hard = (uint64_t)SIZE_MAX / 2;
  if (limit > hard)
    limit = hard;
  return limit;
}

static int write_all(FILE *f, const uint8_t *p, uint64_t n) {
  while (n) {
    size_t c = n > (1u << 20) ? (size_t)(1u << 20) : (size_t)n;
    if (fwrite(p, 1, c, f) != c)
      return DEC_IO;
    p += c;
    n -= c;
  }
  return DEC_OK;
}

static int read_all(FILE *f, uint8_t *p, uint64_t n) {
  while (n) {
    size_t c = n > (1u << 20) ? (size_t)(1u << 20) : (size_t)n;
    if (fread(p, 1, c, f) != c)
      return DEC_IO;
    p += c;
    n -= c;
  }
  return DEC_OK;
}

static int seek64(FILE *f, uint64_t off) {
#if defined(_WIN32)
  if (_fseeki64(f, (__int64)off, SEEK_SET) != 0)
    return DEC_IO;
#else
  if (fseeko(f, (off_t)off, SEEK_SET) != 0)
    return DEC_IO;
#endif
  return DEC_OK;
}

struct Tmp {
  FILE *fp;
#if defined(_WIN32)
  wchar_t *wpath;
#endif
  Tmp() : fp(0)
#if defined(_WIN32)
  , wpath(0)
#endif
  {}
  Tmp(const Tmp &) = delete;
  Tmp &operator=(const Tmp &) = delete;
  void close() {
    if (fp) {
      fclose(fp);
      fp = 0;
    }
#if defined(_WIN32)
    if (wpath) {
      DeleteFileW(wpath);
      free(wpath);
      wpath = 0;
    }
#endif
  }
  ~Tmp() { close(); }
};

static int tmp_open_at(Tmp *t, const char *dir, uint32_t *opened) {
  t->close();
#if defined(_WIN32)
  wchar_t wdir[MAX_PATH];
  wchar_t wpath[MAX_PATH];
  if (dir && dir[0]) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dir, -1, wdir, MAX_PATH);
    if (n <= 0)
      n = MultiByteToWideChar(CP_ACP, 0, dir, -1, wdir, MAX_PATH);
    if (n <= 0)
      return DEC_IO;
  } else {
    DWORD wlen = GetTempPathW(MAX_PATH, wdir);
    if (wlen == 0 || wlen >= MAX_PATH)
      return DEC_IO;
  }
  if (!GetTempFileNameW(wdir, L"srd", 0, wpath))
    return DEC_IO;
  /* DELETE_ON_CLOSE drops the file if the process is killed before fclose.
     FILE_ATTRIBUTE_TEMPORARY asks the cache manager not to flush it eagerly. */
  HANDLE h = CreateFileW(wpath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE,
                         NULL, OPEN_EXISTING,
                         FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    DeleteFileW(wpath);
    return DEC_IO;
  }
  int fd = _open_osfhandle((intptr_t)h, _O_RDWR | _O_BINARY);
  if (fd < 0) {
    CloseHandle(h);
    return DEC_IO;
  }
  t->fp = _fdopen(fd, "w+b");
  if (!t->fp) {
    _close(fd);
    return DEC_IO;
  }
  size_t chars = wcslen(wpath) + 1;
  t->wpath = (wchar_t *)malloc(chars * sizeof(wchar_t));
  if (!t->wpath) {
    fclose(t->fp);
    t->fp = 0;
    return DEC_MEM;
  }
  memcpy(t->wpath, wpath, chars * sizeof(wchar_t));
  if (opened)
    (*opened)++;
  return DEC_OK;
#else
  char tmpl[1024];
  const char *env = getenv("TMPDIR");
  const char *d = (dir && dir[0]) ? dir : (env && env[0] ? env : "/tmp");
  if (strlen(d) > 900)
    d = "/tmp";
  snprintf(tmpl, sizeof tmpl, "%s/srepdecXXXXXX", d);
  int fd = mkstemp(tmpl);
  if (fd < 0 && !(dir && dir[0]) && env && env[0]) {
    snprintf(tmpl, sizeof tmpl, "/tmp/srepdecXXXXXX");
    fd = mkstemp(tmpl);
  }
  if (fd < 0)
    return DEC_IO;
  unlink(tmpl);
  t->fp = fdopen(fd, "w+b");
  if (!t->fp) {
    close(fd);
    return DEC_IO;
  }
  if (opened)
    (*opened)++;
  return DEC_OK;
#endif
}

struct Buf {
  uint8_t *p;
  uint64_t n;
  uint64_t *ram;
  Buf() : p(0), n(0), ram(0) {}
  Buf(const Buf &) = delete;
  Buf &operator=(const Buf &) = delete;
  void reset() {
    if (p) {
      free(p);
      if (ram)
        *ram -= n;
    }
    p = 0;
    n = 0;
    ram = 0;
  }
  ~Buf() { reset(); }
  int alloc(uint64_t *counter, uint64_t limit, uint64_t need) {
    reset();
    if (need > limit || *counter + need > limit || need > (uint64_t)SIZE_MAX)
      return DEC_MEM;
    p = (uint8_t *)malloc(need ? (size_t)need : 1);
    if (!p)
      return DEC_MEM;
    n = need;
    ram = counter;
    *counter += need;
    return DEC_OK;
  }
};

struct Match {
  uint64_t src, dest;
  uint32_t len;
};

struct MatchList {
  Match *m;
  uint32_t n, cap;
  uint64_t bytes;
  uint64_t *ram;
  MatchList() : m(0), n(0), cap(0), bytes(0), ram(0) {}
  MatchList(const MatchList &) = delete;
  MatchList &operator=(const MatchList &) = delete;
  void reset() {
    if (m) {
      free(m);
      if (ram)
        *ram -= bytes;
    }
    m = 0;
    n = 0;
    cap = 0;
    bytes = 0;
  }
  ~MatchList() { reset(); }
  int reserve(uint32_t want, uint64_t limit) {
    if (want <= cap)
      return DEC_OK;
    uint32_t ncap = cap ? cap : 8;
    while (ncap < want) {
      if (ncap > 0x7fffffffu / 2)
        return DEC_MEM;
      ncap *= 2;
    }
    uint64_t nbytes = (uint64_t)ncap * sizeof(Match);
    if (!ram || nbytes > limit || *ram + nbytes > limit)
      return DEC_MEM;
    Match *nm = (Match *)malloc((size_t)nbytes);
    if (!nm)
      return DEC_MEM;
    if (n)
      memcpy(nm, m, (size_t)n * sizeof(Match));
    free(m);
    *ram = *ram - bytes + nbytes;
    m = nm;
    cap = ncap;
    bytes = nbytes;
    return DEC_OK;
  }
  int push(Match x, uint64_t limit) {
    int rc = reserve(n + 1, limit);
    if (rc)
      return rc;
    m[n++] = x;
    return DEC_OK;
  }
  int heap_push(Match x, uint64_t limit) {
    int rc = reserve(n + 1, limit);
    if (rc)
      return rc;
    uint32_t i = n++;
    while (i > 0) {
      uint32_t p = (i - 1) >> 1;
      if (m[p].dest <= x.dest)
        break;
      m[i] = m[p];
      i = p;
    }
    m[i] = x;
    return DEC_OK;
  }
  Match heap_pop() {
    Match top = m[0];
    Match x = m[--n];
    if (n > 0) {
      uint32_t i = 0;
      for (;;) {
        uint32_t l = (i << 1) + 1;
        if (l >= n)
          break;
        uint32_t r = l + 1;
        uint32_t best = (r < n && m[r].dest < m[l].dest) ? r : l;
        if (x.dest <= m[best].dest)
          break;
        m[i] = m[best];
        i = best;
      }
      m[i] = x;
    }
    return top;
  }
};

struct HistChunk {
  uint8_t *p;
  uint64_t off;
  uint64_t len;
};

struct Hist {
  HistChunk *chunks;
  uint32_t nchunks, capchunks;
  uint64_t chunks_bytes;
  uint64_t uniform_sz;
  Tmp file;
  int spilled;
  uint64_t committed;
  uint8_t *rcache;
  uint64_t rcache_off;
  size_t rcache_len;
  size_t rcache_cap;
  const char *temp_dir;
  uint64_t *ram;
  uint32_t *temp_count;
  Hist()
      : chunks(0), nchunks(0), capchunks(0), chunks_bytes(0), uniform_sz(0), spilled(0),
        committed(0), rcache(0), rcache_off(0), rcache_len(0), rcache_cap(0),
        temp_dir(0), ram(0), temp_count(0) {}
  Hist(const Hist &) = delete;
  Hist &operator=(const Hist &) = delete;
  void free_chunks() {
    if (chunks) {
      for (uint32_t i = 0; i < nchunks; i++) {
        if (chunks[i].p) {
          free(chunks[i].p);
          if (ram)
            *ram -= chunks[i].len;
        }
      }
      free(chunks);
      if (ram)
        *ram -= chunks_bytes;
    }
    chunks = 0;
    nchunks = 0;
    capchunks = 0;
    chunks_bytes = 0;
    uniform_sz = 0;
  }
  ~Hist() {
    free_chunks();
    free(rcache);
    rcache = 0;
    rcache_len = 0;
    rcache_cap = 0;
  }
};

static int hist_spill(Hist *h) {
  if (h->spilled || h->committed == 0)
    return DEC_OK;
  if (!h->file.fp) {
    int rc = tmp_open_at(&h->file, h->temp_dir, h->temp_count);
    if (rc)
      return rc;
  } else {
    int rc = seek64(h->file.fp, 0);
    if (rc)
      return rc;
  }
  for (uint32_t i = 0; i < h->nchunks; i++) {
    if (h->chunks[i].len) {
      int rc = write_all(h->file.fp, h->chunks[i].p, h->chunks[i].len);
      if (rc)
        return rc;
    }
    free(h->chunks[i].p);
    if (h->ram)
      *h->ram -= h->chunks[i].len;
    h->chunks[i].p = 0;
    h->chunks[i].len = 0;
  }
  if (fflush(h->file.fp) != 0)
    return DEC_IO;
  h->free_chunks();
  h->rcache_off = 0;
  h->rcache_len = 0;
  h->spilled = 1;
  return DEC_OK;
}

static int ensure_room(uint64_t *ram, uint64_t limit, Hist *h, uint64_t need) {
  if (*ram + need <= limit)
    return DEC_OK;
  int rc = hist_spill(h);
  if (rc)
    return rc;
  if (*ram + need <= limit)
    return DEC_OK;
  return DEC_MEM;
}

static int push_match_spill(MatchList *ml, Match x, uint64_t limit, Hist *hist, int heap) {
  int rc = heap ? ml->heap_push(x, limit) : ml->push(x, limit);
  if (rc == DEC_MEM && hist && !hist->spilled) {
    int src = hist_spill(hist);
    if (src)
      return src;
    rc = heap ? ml->heap_push(x, limit) : ml->push(x, limit);
  }
  return rc;
}

static int alloc_buf_spill(Buf *b, uint64_t *ram, uint64_t limit, uint64_t need, Hist *hist) {
  int rc = b->alloc(ram, limit, need);
  if (rc == DEC_MEM && hist && !hist->spilled) {
    int src = hist_spill(hist);
    if (src)
      return src;
    rc = b->alloc(ram, limit, need);
  }
  return rc;
}

static int hist_read(Hist *h, uint64_t off, uint8_t *dst, uint64_t n) {
  if (n == 0)
    return DEC_OK;
  if (off > h->committed || n > h->committed - off)
    return DEC_DATA;
  if (!h->spilled) {
    uint32_t idx = 0;
    if (h->uniform_sz) {
      uint64_t q = off / h->uniform_sz;
      if (q < h->nchunks && h->chunks[q].off <= off && off < h->chunks[q].off + h->chunks[q].len)
        idx = (uint32_t)q;
      else
        goto bsearch_chunk;
    } else {
    bsearch_chunk:
      uint32_t lo = 0, hi = h->nchunks;
      while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (h->chunks[mid].off + h->chunks[mid].len <= off)
          lo = mid + 1;
        else
          hi = mid;
      }
      idx = lo;
    }
    uint64_t rem = n;
    uint64_t cur = off;
    while (rem) {
      if (idx >= h->nchunks)
        return DEC_DATA;
      const HistChunk *c = &h->chunks[idx];
      if (cur < c->off || cur >= c->off + c->len)
        return DEC_DATA;
      uint64_t in_off = cur - c->off;
      uint64_t take = c->len - in_off;
      if (take > rem)
        take = rem;
      memcpy(dst, c->p + in_off, (size_t)take);
      dst += take;
      cur += take;
      rem -= take;
      idx++;
    }
    return DEC_OK;
  }
  static const size_t kHistReadCacheCap = 262144u;
  if (h->rcache && off >= h->rcache_off &&
      off - h->rcache_off <= h->rcache_len &&
      n <= h->rcache_len - (size_t)(off - h->rcache_off)) {
    memcpy(dst, h->rcache + (size_t)(off - h->rcache_off), (size_t)n);
    return DEC_OK;
  }
  if (n <= kHistReadCacheCap) {
    if (!h->rcache) {
      h->rcache = (uint8_t *)malloc(kHistReadCacheCap);
      if (h->rcache)
        h->rcache_cap = kHistReadCacheCap;
    }
    if (h->rcache) {
      uint64_t avail = h->committed - off;
      size_t fill = (avail > (uint64_t)h->rcache_cap) ? h->rcache_cap : (size_t)avail;
      int rc = seek64(h->file.fp, off);
      if (rc)
        return rc;
      rc = read_all(h->file.fp, h->rcache, fill);
      if (rc) {
        h->rcache_len = 0;
        return rc;
      }
      h->rcache_off = off;
      h->rcache_len = fill;
      memcpy(dst, h->rcache, (size_t)n);
      return DEC_OK;
    }
  }
  int rc = seek64(h->file.fp, off);
  if (rc)
    return rc;
  return read_all(h->file.fp, dst, n);
}

static int hist_push_chunk(Hist *h, Buf *block, uint64_t limit) {
  if (h->nchunks == h->capchunks) {
    uint32_t ncap = h->capchunks ? h->capchunks * 2 : 16;
    if (ncap < h->capchunks || ncap > 0x7fffffffu)
      return DEC_MEM;
    uint64_t nbytes = (uint64_t)ncap * sizeof(HistChunk);
    uint64_t delta = nbytes - h->chunks_bytes;
    if (!h->ram || nbytes > limit || *h->ram + delta > limit)
      return DEC_MEM;
    HistChunk *nc = (HistChunk *)malloc((size_t)nbytes);
    if (!nc)
      return DEC_MEM;
    if (h->nchunks)
      memcpy(nc, h->chunks, (size_t)h->nchunks * sizeof(HistChunk));
    free(h->chunks);
    *h->ram += delta;
    h->chunks = nc;
    h->capchunks = ncap;
    h->chunks_bytes = nbytes;
  }
  uint64_t n = block->n;
  if (h->nchunks == 0)
    h->uniform_sz = n ? n : 0;
  else if (h->uniform_sz && h->chunks[h->nchunks - 1].len != h->uniform_sz)
    h->uniform_sz = 0;
  HistChunk *c = &h->chunks[h->nchunks++];
  c->p = block->p;
  c->off = h->committed;
  c->len = n;
  block->p = 0;
  block->n = 0;
  block->ram = 0;
  h->committed += n;
  return DEC_OK;
}

static int hist_commit(Hist *h, Buf *block, uint64_t max_output, uint64_t limit) {
  uint64_t n = block->n;
  if (h->committed > max_output || n > max_output - h->committed)
    return DEC_MEM;
  if (!h->spilled && hist_push_chunk(h, block, limit) == DEC_OK)
    return DEC_OK;
  if (!h->spilled) {
    int rc = hist_spill(h);
    if (rc)
      return rc;
  }
  if (!h->file.fp) {
    int rc = tmp_open_at(&h->file, h->temp_dir, h->temp_count);
    if (rc)
      return rc;
  }
  /* MSVCRT requires a seek between read and write on an update stream.
     hist_read() leaves the position inside the dictionary. */
  int rc = seek64(h->file.fp, h->committed);
  if (rc)
    return rc;
  if (n) {
    rc = write_all(h->file.fp, block->p, n);
    if (rc)
      return rc;
  }
  if (fflush(h->file.fp) != 0)
    return DEC_IO;
  h->spilled = 1;
  h->committed += n;
  return DEC_OK;
}

static int copy_match(uint8_t *out, uint64_t orig, uint64_t block_start, uint64_t dst,
                      uint64_t src, uint32_t len, Hist *h) {
  uint64_t left = len;
  uint64_t s = src;
  uint64_t d = dst;
  while (left) {
    if (d > orig || left > orig - d)
      return DEC_DATA;
    if (s < block_start) {
      uint64_t n = block_start - s;
      if (n > left)
        n = left;
      int rc = hist_read(h, s, out + d, n);
      if (rc)
        return rc;
      s += n;
      d += n;
      left -= n;
    } else {
      if (s < block_start || s - block_start >= d)
        return DEC_DATA;
      uint64_t rel = s - block_start;
      if (rel >= orig)
        return DEC_DATA;
      if (rel + left <= d && rel + left <= orig) {
        memcpy(out + d, out + rel, (size_t)left);
      } else {
        uint64_t dist = d - rel;
        if (dist == 1) {
          memset(out + d, out[rel], (size_t)left);
        } else {
          uint64_t copied = dist;
          memcpy(out + d, out + rel, (size_t)copied);
          while (copied < left) {
            uint64_t chunk = left - copied;
            if (chunk > copied)
              chunk = copied;
            memcpy(out + d + copied, out + d, (size_t)chunk);
            copied += chunk;
          }
        }
      }
      break;
    }
  }
  return DEC_OK;
}

static void sift_down_match(Match *m, uint32_t root, uint32_t n) {
  Match x = m[root];
  uint32_t i = root;
  for (;;) {
    uint32_t l = (i << 1) + 1;
    if (l >= n)
      break;
    uint32_t r = l + 1;
    uint32_t big = (r < n && m[r].dest > m[l].dest) ? r : l;
    if (x.dest >= m[big].dest)
      break;
    m[i] = m[big];
    i = big;
  }
  m[i] = x;
}

static void sort_matches(Match *m, uint32_t n) {
  if (n <= 1)
    return;
  bool sorted = true;
  for (uint32_t i = 1; i < n; i++) {
    if (m[i].dest < m[i - 1].dest) {
      sorted = false;
      break;
    }
  }
  if (sorted)
    return;
  if (n <= 24) {
    for (uint32_t i = 1; i < n; i++) {
      Match x = m[i];
      uint32_t j = i;
      while (j > 0 && m[j - 1].dest > x.dest) {
        m[j] = m[j - 1];
        j--;
      }
      m[j] = x;
    }
    return;
  }
  /* Iterative quicksort + heapsort fallback (O(N log N) worst-case, no callback) */
  uint32_t lo_stk[64], hi_stk[64], depth_stk[64];
  int sp = 0;
  lo_stk[sp] = 0;
  hi_stk[sp] = n;
  depth_stk[sp] = 64;
  sp++;
  while (sp > 0) {
    sp--;
    uint32_t lo = lo_stk[sp];
    uint32_t hi = hi_stk[sp];
    uint32_t depth = depth_stk[sp];
    while (hi - lo > 24) {
      if (depth == 0) {
        uint32_t cnt = hi - lo;
        Match *a = m + lo;
        for (uint32_t i = cnt / 2; i > 0; i--)
          sift_down_match(a, i - 1, cnt);
        for (uint32_t i = cnt - 1; i > 0; i--) {
          Match tmp = a[0];
          a[0] = a[i];
          a[i] = tmp;
          sift_down_match(a, 0, i);
        }
        lo = hi;
        break;
      }
      depth--;
      uint32_t mid = lo + ((hi - lo) >> 1);
      if (m[mid].dest < m[lo].dest) { Match t = m[lo]; m[lo] = m[mid]; m[mid] = t; }
      if (m[hi - 1].dest < m[lo].dest) { Match t = m[lo]; m[lo] = m[hi - 1]; m[hi - 1] = t; }
      if (m[hi - 1].dest < m[mid].dest) { Match t = m[mid]; m[mid] = m[hi - 1]; m[hi - 1] = t; }
      uint64_t pivot = m[mid].dest;
      uint32_t i = lo, j = hi;
      for (;;) {
        while (m[++i].dest < pivot) {}
        while (m[--j].dest > pivot) {}
        if (i >= j)
          break;
        Match t = m[i];
        m[i] = m[j];
        m[j] = t;
      }
      uint32_t left_sz = j + 1 - lo;
      uint32_t right_sz = hi - (j + 1);
      if (left_sz < right_sz) {
        if (right_sz > 1 && sp < 64) {
          lo_stk[sp] = j + 1;
          hi_stk[sp] = hi;
          depth_stk[sp] = depth;
          sp++;
        }
        hi = j + 1;
      } else {
        if (left_sz > 1 && sp < 64) {
          lo_stk[sp] = lo;
          hi_stk[sp] = j + 1;
          depth_stk[sp] = depth;
          sp++;
        }
        lo = j + 1;
      }
    }
    for (uint32_t i = lo + 1; i < hi; i++) {
      Match x = m[i];
      uint32_t j = i;
      while (j > lo && m[j - 1].dest > x.dest) {
        m[j] = m[j - 1];
        j--;
      }
      m[j] = x;
    }
  }
}

static int apply_matches(uint8_t *out, uint64_t orig, const uint8_t *lits, uint64_t lit_n,
                         Match *ms, uint32_t nmatch, uint64_t block_start, Hist *h) {
  if (nmatch > 1)
    sort_matches(ms, nmatch);
  uint64_t op = 0, lp = 0;
  for (uint32_t i = 0; i < nmatch; i++) {
    if (ms[i].dest < block_start + op)
      return DEC_DATA;
    uint64_t gap = ms[i].dest - (block_start + op);
    if (lp > lit_n || gap > lit_n - lp)
      return DEC_DATA;
    if (op > orig || gap > orig - op)
      return DEC_DATA;
    if ((uint64_t)ms[i].len > orig - (op + gap))
      return DEC_DATA;
    if (gap)
      memcpy(out + op, lits + lp, (size_t)gap);
    op += gap;
    lp += gap;
    int rc = copy_match(out, orig, block_start, op, ms[i].src, ms[i].len, h);
    if (rc)
      return rc;
    op += ms[i].len;
  }
  if (lp > lit_n || op > orig || lit_n - lp != orig - op)
    return DEC_DATA;
  if (orig > op)
    memcpy(out + op, lits + lp, (size_t)(orig - op));
  return DEC_OK;
}

static int parse_stats_split(const uint8_t *st, uint32_t st_len, int future, int round, uint32_t L,
                             uint64_t block_start, uint64_t block_end, MatchList *now,
                             MatchList *pending, uint64_t limit, Hist *hist) {
  uint32_t rec = round ? 12u : 16u;
  uint64_t L1 = round ? (uint64_t)L : 1ull;
  uint64_t basic = block_start;
  uint32_t off = 0;
  if (round && L1 == 0)
    return DEC_DATA;
  while (st_len - off >= rec) {
    uint32_t lit = ld32(st + off);
    uint64_t disp;
    uint32_t code;
    if (round) {
      uint32_t d = ld32(st + off + 4);
      code = ld32(st + off + 8);
      if (d > UINT64_MAX / L1)
        return DEC_DATA;
      disp = (uint64_t)d * L1;
    } else {
      uint32_t lo = ld32(st + off + 4);
      uint32_t hi = ld32(st + off + 8);
      code = ld32(st + off + 12);
      disp = (uint64_t)lo | ((uint64_t)hi << 32);
    }
    if (code > (UINT64_MAX - (uint64_t)L) / L1)
      return DEC_DATA;
    uint64_t len64 = (uint64_t)code * L1 + (uint64_t)L;
    if (len64 == 0 || len64 > 0xffffffffull)
      return DEC_DATA;
    uint32_t len = (uint32_t)len64;
    Match m;
    if (!future) {
      if (basic > UINT64_MAX - lit)
        return DEC_DATA;
      uint64_t dest = basic + lit;
      if (dest < block_start || dest >= block_end)
        return DEC_DATA;
      uint64_t aligned = (dest / L1) * L1;
      if (disp > aligned)
        return DEC_DATA;
      uint64_t src = aligned - disp;
      if (src >= dest)
        return DEC_DATA;
      if ((uint64_t)len > block_end - dest)
        return DEC_DATA;
      m.src = src;
      m.dest = dest;
      m.len = len;
      basic = dest + len;
    } else {
      if (basic > UINT64_MAX - lit)
        return DEC_DATA;
      uint64_t src = basic + lit;
      if (src < block_start || src >= block_end)
        return DEC_DATA;
      if ((uint64_t)len > block_end - src)
        return DEC_DATA;
      if (disp == 0 || src > UINT64_MAX - disp)
        return DEC_DATA;
      uint64_t dest = src + disp;
      if (dest <= src)
        return DEC_DATA;
      if (dest < block_end && (uint64_t)len > block_end - dest)
        return DEC_DATA;
      m.src = src;
      m.dest = dest;
      m.len = len;
      basic = src;
    }
    int rc = (future && m.dest >= block_end)
                 ? push_match_spill(pending, m, limit, hist, 1)
                 : push_match_spill(now, m, limit, hist, 0);
    if (rc)
      return rc;
    off += rec;
  }
  /* 3.93a writes an exact multiple of the record (3 or 4 STATs). A short tail is
     not produced by the encoder; the upstream decoder silently ignores it. Reject it. */
  if (off != st_len)
    return DEC_DATA;
  return DEC_OK;
}

static int emit_buf(SrepCallback *cb, void *aux, const uint8_t *p, uint64_t n) {
  while (n) {
    int chunk = n > (1u << 20) ? (int)(1u << 20) : (int)n;
    int w = cb("write", (void *)p, chunk, aux);
    if (w < 0)
      return w;
    if (w != chunk)
      return DEC_WRITE;
    p += chunk;
    n -= (uint64_t)chunk;
  }
  return DEC_OK;
}

struct Rd {
  SrepCallback *cb;
  void *aux;
  uint8_t buf[65536];
  int have, at, eof, sticky;
};

static int rd_read(Rd *r, void *dst, int want, int *got) {
  *got = 0;
  uint8_t *p = (uint8_t *)dst;
  while (want) {
    if (r->sticky)
      return r->sticky;
    if (r->at >= r->have) {
      if (r->eof)
        return DEC_OK;
      int n = r->cb("read", r->buf, (int)sizeof r->buf, r->aux);
      if (n < 0) {
        r->sticky = n;
        return n;
      }
      if (n == 0) {
        r->eof = 1;
        return DEC_OK;
      }
      r->have = n;
      r->at = 0;
    }
    int take = r->have - r->at;
    if (take > want)
      take = want;
    if (p)
      memcpy(p, r->buf + r->at, (size_t)take);
    r->at += take;
    if (p)
      p += take;
    want -= take;
    *got += take;
  }
  return DEC_OK;
}

static int rd_exact(Rd *r, uint8_t *dst, uint64_t n) {
  while (n) {
    int chunk = n > 65536 ? 65536 : (int)n;
    int got = 0;
    int rc = rd_read(r, dst, chunk, &got);
    if (rc)
      return rc;
    if (got != chunk)
      return DEC_DATA;
    if (dst)
      dst += chunk;
    n -= (uint64_t)chunk;
  }
  return DEC_OK;
}

static int decode_loaded(uint64_t *ram, uint64_t limit, uint64_t max_output, Hist *hist,
                         MatchList *pending, int future, int round, uint32_t L,
                         uint32_t lit_n, uint32_t orig, const uint8_t *lits,
                         const uint8_t *stats, uint32_t stat_n, SrepCallback *cb, void *aux) {
  if (orig == 0)
    return DEC_DATA;
  if ((uint64_t)lit_n > orig)
    return DEC_DATA;
  uint64_t block_start = hist->committed;
  if (block_start > UINT64_MAX - orig)
    return DEC_DATA;
  uint64_t block_end = block_start + orig;

  MatchList now;
  now.ram = ram;
  int rc;
  if (future) {
    if (pending->n && pending->m[0].dest < block_start)
      return DEC_DATA;
    while (pending->n && pending->m[0].dest < block_end) {
      rc = push_match_spill(&now, pending->heap_pop(), limit, hist, 0);
      if (rc)
        return rc;
    }
  }
  rc = parse_stats_split(stats, stat_n, future, round, L, block_start, block_end, &now, pending,
                         limit, hist);
  if (rc)
    return rc;

  Buf out;
  rc = alloc_buf_spill(&out, ram, limit, orig, hist);
  if (rc)
    return rc;
  rc = apply_matches(out.p, orig, lits, lit_n, now.m, now.n, block_start, hist);
  if (rc)
    return rc;
  now.reset();

  rc = emit_buf(cb, aux, out.p, orig);
  if (rc)
    return rc;
  return hist_commit(hist, &out, max_output, limit);
}

struct Blob {
  uint8_t *mem;
  uint64_t len, cap, accounted, size;
  uint64_t *ram;
  Tmp file;
  int on_file;
  Blob() : mem(0), len(0), cap(0), accounted(0), size(0), ram(0), on_file(0) {}
  ~Blob() {
    if (mem) {
      free(mem);
      if (ram)
        *ram -= accounted;
    }
  }
};

static uint64_t spool_ceiling(uint64_t limit, uint64_t cap) {
  uint64_t auto_cap = limit / 4;
  if (auto_cap == 0)
    auto_cap = limit;
  if (cap == 0)
    cap = auto_cap;
  if (cap > limit)
    cap = limit;
  return cap;
}

static int blob_append(Blob *b, const uint8_t *data, int n, uint64_t limit, uint64_t max_input,
                       const char *temp_dir, uint64_t spool_cap, uint32_t *opened) {
  if (b->size > max_input || (uint64_t)n > max_input - b->size)
    return DEC_MEM;
  uint64_t ceiling = spool_ceiling(limit, spool_cap);
  int over_ceiling = b->size + (uint64_t)n > ceiling;
  int over_ram = b->ram && (*b->ram + (uint64_t)n > limit);
  if (!b->on_file && (over_ceiling || over_ram || b->size + (uint64_t)n > limit)) {
    int rc = tmp_open_at(&b->file, temp_dir, opened);
    if (rc)
      return rc;
    if (b->len) {
      rc = write_all(b->file.fp, b->mem, b->len);
      if (rc)
        return rc;
    }
    if (b->mem) {
      free(b->mem);
      *b->ram -= b->accounted;
      b->mem = 0;
      b->accounted = 0;
      b->len = 0;
      b->cap = 0;
    }
    b->on_file = 1;
  }
  if (b->on_file) {
    int rc = write_all(b->file.fp, data, (uint64_t)n);
    if (rc)
      return rc;
  } else {
    uint64_t need = b->len + (uint64_t)n;
    if (need > b->cap) {
      uint64_t ncap = b->cap ? b->cap : 4096;
      while (ncap < need) {
        if (ncap > (UINT64_MAX / 2))
          return DEC_MEM;
        ncap *= 2;
      }
      if (ncap > limit || *b->ram - b->accounted + ncap > limit)
        return DEC_MEM;
      uint8_t *np = (uint8_t *)realloc(b->mem, (size_t)ncap);
      if (!np)
        return DEC_MEM;
      *b->ram = *b->ram - b->accounted + ncap;
      b->mem = np;
      b->cap = ncap;
      b->accounted = ncap;
    }
    memcpy(b->mem + b->len, data, (size_t)n);
    b->len += (uint64_t)n;
  }
  b->size += (uint64_t)n;
  return DEC_OK;
}

static int blob_read(Blob *b, uint64_t off, void *dst, uint64_t n) {
  if (n == 0)
    return DEC_OK;
  if (off > b->size || n > b->size - off)
    return DEC_DATA;
  if (!b->on_file) {
    memcpy(dst, b->mem + off, (size_t)n);
    return DEC_OK;
  }
  int rc = seek64(b->file.fp, off);
  if (rc)
    return rc;
  return read_all(b->file.fp, (uint8_t *)dst, n);
}

static int take_block_sizes(uint32_t lit, uint32_t orig, uint32_t stat_n, uint64_t limit,
                            uint64_t max_output, uint64_t committed) {
  /* orig == 0 is an I/O-LZ end marker in decode_stream, handled before this call.
     Inside a v4 block list it is corrupt data, never a success code. */
  if (orig == 0 || (uint64_t)lit > orig)
    return DEC_DATA;
  if ((uint64_t)orig > limit || (uint64_t)stat_n > limit)
    return DEC_MEM;
  if (committed > max_output || (uint64_t)orig > max_output - committed)
    return DEC_MEM;
  return DEC_OK;
}

static int prep_bufs(uint64_t *ram, uint64_t limit, Hist *hist, uint32_t orig, uint32_t lit_n,
                     uint32_t stat_n, int round, Buf *lit, Buf *stat) {
  uint64_t rec = round ? 12ull : 16ull;
  uint64_t nmatch = rec ? (uint64_t)stat_n / rec : 0;
  uint64_t extra = (nmatch + 8) * sizeof(Match) * 3 + (uint64_t)orig;
  int rc = ensure_room(ram, limit, hist, extra + lit_n + stat_n);
  if (rc)
    return rc;
  rc = lit->alloc(ram, limit, lit_n);
  if (rc)
    return rc;
  rc = stat->alloc(ram, limit, stat_n);
  if (rc)
    return rc;
  return DEC_OK;
}

static int decode_stream(Rd *rd, int ver, uint32_t L, int hash_size, uint64_t *ram, uint64_t limit,
                         uint64_t max_output, Hist *hist, SrepCallback *cb, void *aux) {
  int future = ver >= 3;
  int round = ver == 1;
  MatchList pending;
  pending.ram = ram;
  for (;;) {
    uint8_t hdr[12];
    int got = 0;
    int rc = rd_read(rd, hdr, 12, &got);
    if (rc)
      return rc;
    if (got == 0) {
      if (pending.n)
        return DEC_DATA;
      return DEC_OK;
    }
    if (got != 12)
      return DEC_DATA;
    uint32_t lit_n = ld32(hdr);
    uint32_t orig = ld32(hdr + 4);
    uint32_t stat_n = ld32(hdr + 8);
    if (lit_n == 0 && orig == 0) {
      if (pending.n)
        return DEC_DATA;
      return DEC_OK;
    }
    rc = take_block_sizes(lit_n, orig, stat_n, limit, max_output, hist->committed);
    if (rc)
      return rc;
    if (hash_size) {
      uint8_t junk[256];
      int hg = 0;
      rc = rd_read(rd, junk, hash_size, &hg);
      if (rc)
        return rc;
      if (hg != hash_size)
        return DEC_DATA;
    }
    Buf lit, stat;
    rc = prep_bufs(ram, limit, hist, orig, lit_n, stat_n, round, &lit, &stat);
    if (rc)
      return rc;
    if (stat_n) {
      rc = rd_exact(rd, stat.p, stat_n);
      if (rc)
        return rc;
    }
    if (lit_n) {
      rc = rd_exact(rd, lit.p, lit_n);
      if (rc)
        return rc;
    }
    rc = decode_loaded(ram, limit, max_output, hist, &pending, future, round, L, lit_n, orig,
                       lit.p, stat.p, stat_n, cb, aux);
    if (rc)
      return rc;
  }
}

static int decode_v4(Blob *blob, uint32_t L, int hash_size, uint64_t *ram, uint64_t limit,
                     uint64_t max_output, Hist *hist, SrepCallback *cb, void *aux) {
  if (blob->size < 24)
    return DEC_DATA;
  uint8_t foot[24];
  int rc = blob_read(blob, blob->size - 24, foot, 24);
  if (rc)
    return rc;
  uint32_t stat_lo = ld32(foot);
  uint32_t stat_hi = ld32(foot + 4);
  uint32_t footer_size = ld32(foot + 8);
  uint32_t footer_ver = ld32(foot + 12);
  uint32_t sig_s = ld32(foot + 16);
  uint32_t sig_b = ld32(foot + 20);
  if (footer_ver != 1 || sig_s != ~kSrep || sig_b != ~kBulat)
    return DEC_DATA;
  if (footer_size < 24 || (footer_size - 24) % 4 != 0)
    return DEC_DATA;
  uint64_t stat_size = (uint64_t)stat_lo | ((uint64_t)stat_hi << 32);
  if (stat_size > blob->size || (uint64_t)footer_size > blob->size - stat_size)
    return DEC_DATA;
  uint64_t nblocks = (footer_size - 24u) / 4u;
  if (nblocks > blob->size)
    return DEC_DATA;
  uint64_t stats_off = blob->size - footer_size - stat_size;
  uint64_t table_off = blob->size - footer_size;
  uint64_t pos = 0;
  uint64_t stat_cursor = 0;
  MatchList pending;
  pending.ram = ram;
  for (uint64_t i = 0; i < nblocks; i++) {
    if (pos > stats_off || stats_off - pos < 12ull + (uint64_t)hash_size)
      return DEC_DATA;
    uint8_t hdr[12];
    rc = blob_read(blob, pos, hdr, 12);
    if (rc)
      return rc;
    pos += 12;
    uint32_t lit_n = ld32(hdr);
    uint32_t orig = ld32(hdr + 4);
    uint32_t inline_stat = ld32(hdr + 8);
    if (inline_stat != 0)
      return DEC_DATA;
    if (hash_size) {
      uint8_t junk[256];
      rc = blob_read(blob, pos, junk, (uint64_t)hash_size);
      if (rc)
        return rc;
      pos += (uint64_t)hash_size;
    }
    uint8_t szb[4];
    rc = blob_read(blob, table_off + i * 4, szb, 4);
    if (rc)
      return rc;
    uint32_t stat_n = ld32(szb);
    if (orig == 0)
      return DEC_DATA;
    rc = take_block_sizes(lit_n, orig, stat_n, limit, max_output, hist->committed);
    if (rc)
      return rc;
    if (pos > stats_off || (uint64_t)lit_n > stats_off - pos)
      return DEC_DATA;
    if (stat_cursor > stat_size || (uint64_t)stat_n > stat_size - stat_cursor)
      return DEC_DATA;
    Buf lit, stat;
    rc = prep_bufs(ram, limit, hist, orig, lit_n, stat_n, 0, &lit, &stat);
    if (rc)
      return rc;
    if (stat_n) {
      rc = blob_read(blob, stats_off + stat_cursor, stat.p, stat_n);
      if (rc)
        return rc;
    }
    stat_cursor += stat_n;
    if (lit_n) {
      rc = blob_read(blob, pos, lit.p, lit_n);
      if (rc)
        return rc;
    }
    pos += lit_n;
    rc = decode_loaded(ram, limit, max_output, hist, &pending, 1, 0, L, lit_n, orig, lit.p, stat.p,
                       stat_n, cb, aux);
    if (rc)
      return rc;
  }
  if (pos != stats_off || stat_cursor != stat_size)
    return DEC_DATA;
  if (pending.n)
    return DEC_DATA;
  return DEC_OK;
}

static int spool_rest(Rd *rd, Blob *blob, uint64_t limit, uint64_t max_input, const char *temp_dir,
                      uint64_t spool_cap, uint32_t *opened) {
  for (;;) {
    uint8_t buf[65536];
    int got = 0;
    int rc = rd_read(rd, buf, (int)sizeof buf, &got);
    if (rc)
      return rc;
    if (got == 0) {
      if (blob->on_file && fflush(blob->file.fp) != 0)
        return DEC_IO;
      return DEC_OK;
    }
    rc = blob_append(blob, buf, got, limit, max_input, temp_dir, spool_cap, opened);
    if (rc)
      return rc;
  }
}

static int hexdig(char c) {
  if (c >= '0' && c <= '9')
    return 1;
  return 0;
}

static int parse_size_token(const char *s, uint64_t *out) {
  if (!s || !hexdig(*s))
    return -1;
  uint64_t n = 0;
  while (hexdig(*s)) {
    uint64_t d = (uint64_t)(*s - '0');
    if (n > (UINT64_MAX - d) / 10)
      return -1;
    n = n * 10 + d;
    s++;
  }
  uint64_t mul = 1;
  if (*s) {
    char c = (char)tolower((unsigned char)*s);
    if (c == 'k')
      mul = 1024ull;
    else if (c == 'm')
      mul = 1024ull * 1024ull;
    else if (c == 'g')
      mul = 1024ull * 1024ull * 1024ull;
    else if (c == 't')
      mul = 1024ull * 1024ull * 1024ull * 1024ull;
    else if (c == 'b')
      mul = 1;
    else
      return -1;
    s++;
    if (*s == 'b' || *s == 'B')
      s++;
    if (*s)
      return -1;
  }
  if (n > UINT64_MAX / mul)
    return -1;
  *out = n * mul;
  return 0;
}

static int is_srep_name(const char *s) {
  if (!s || !s[0])
    return 1;
  char a[4];
  for (int i = 0; i < 4; i++) {
    if (!s[i])
      return 0;
    a[i] = (char)tolower((unsigned char)s[i]);
  }
  if (!(a[0] == 's' && a[1] == 'r' && a[2] == 'e' && a[3] == 'p'))
    return 0;
  return s[4] == 0 || s[4] == ':';
}

int srep_parse_method(const char *method, uint64_t *mem_out) {
  if (mem_out)
    *mem_out = 0;
  if (!method || !method[0])
    return DEC_OK;
  if (!is_srep_name(method))
    return DEC_METHOD;
  const char *p = method + 4;
  if (*p == ':')
    p++;
  while (*p) {
    const char *colon = strchr(p, ':');
    size_t len = colon ? (size_t)(colon - p) : strlen(p);
    if (len >= 3 && len < 63) {
      char tok[64];
      memcpy(tok, p, len);
      tok[len] = 0;
      if (tolower((unsigned char)tok[0]) == 'm' && tolower((unsigned char)tok[1]) == 'e' &&
          tolower((unsigned char)tok[2]) == 'm') {
        const char *rest = tok + 3;
        int percent = 0;
        for (const char *q = rest; *q; q++) {
          if (*q == '%' || *q == 'p' || *q == 'P')
            percent = 1;
        }
        uint64_t v = 0;
        if (!percent && mem_out && parse_size_token(rest, &v) == 0)
          *mem_out = v;
      }
    }
    if (!colon)
      break;
    p = colon + 1;
  }
  return DEC_OK;
}

static int copy_stored(Rd *rd, SrepCallback *cb, void *aux, uint64_t max_output) {
  uint64_t total = 0;
  for (;;) {
    uint8_t buf[65536];
    int got = 0;
    int rc = rd_read(rd, buf, (int)sizeof buf, &got);
    if (rc)
      return rc;
    if (got == 0)
      return DEC_OK;
    if (total > max_output || (uint64_t)got > max_output - total)
      return DEC_MEM;
    rc = emit_buf(cb, aux, buf, (uint64_t)got);
    if (rc)
      return rc;
    total += (uint64_t)got;
  }
}

int srep_decompress(SrepCallback *cb, void *aux, const SrepDecConfig *cfg) {
  if (!cb)
    return DEC_ERR;
  SrepDecConfig local;
  if (!cfg) {
    memset(&local, 0, sizeof local);
    cfg = &local;
  }
  uint64_t hinted = 0;
  int rc = srep_parse_method(cfg->method, &hinted);
  if (rc)
    return rc;
  uint64_t limit = cfg->limit_decomp_mem;
  if (limit == 0)
    limit = (hinted && hinted < kDefaultLimit) ? hinted : kDefaultLimit;
  limit = clamp_ram(limit);
  /* 0 means unbounded. Solid FreeArc blocks are often multi-gigabyte; a hidden
     256 MiB default would reject them. RAM stays capped by limit_decomp_mem. */
  uint64_t max_output = cfg->max_output ? cfg->max_output : UINT64_MAX;
  uint64_t max_input = cfg->max_input ? cfg->max_input : UINT64_MAX;

  uint64_t ram = 0;
  Rd rd;
  memset(&rd, 0, sizeof rd);
  rd.cb = cb;
  rd.aux = aux;

  uint8_t first = 0;
  int got = 0;
  rc = rd_read(&rd, &first, 1, &got);
  if (rc)
    return rc;
  if (got == 0)
    return DEC_DATA;
  if (first == 0x00)
    return copy_stored(&rd, cb, aux, max_output);

  uint8_t hdr[16];
  int hoff = 0;
  if (first != 0x01) {
    hdr[0] = first;
    hoff = 1;
  }
  int need = 16 - hoff;
  int g2 = 0;
  rc = rd_read(&rd, hdr + hoff, need, &g2);
  if (rc)
    return rc;
  if (g2 != need)
    return DEC_DATA;
  if (ld32(hdr) != kBulat || ld32(hdr + 4) != kSrep)
    return DEC_DATA;
  uint32_t flags = ld32(hdr + 8);
  uint32_t base = ld32(hdr + 12);
  int ver = (int)(flags & 255u);
  int seed = (int)((flags >> 16) & 255u);
  int hash_size = (int)(((flags >> 24) + 16u) & 255u);
  if (ver < 1 || ver > 4)
    return DEC_DATA;
  if (ver == 1 && base == 0)
    return DEC_DATA;
  if (seed) {
    rc = rd_exact(&rd, 0, (uint64_t)seed);
    if (rc)
      return rc;
  }

  Hist hist;
  hist.temp_dir = cfg->temp_dir;
  hist.ram = &ram;
  hist.temp_count = cfg->temp_files_opened;

  if (ver == 4) {
    Blob blob;
    blob.ram = &ram;
    rc = spool_rest(&rd, &blob, limit, max_input, cfg->temp_dir, cfg->spool_ram_cap,
                    cfg->temp_files_opened);
    if (rc)
      return rc;
    return decode_v4(&blob, base, hash_size, &ram, limit, max_output, &hist, cb, aux);
  }
  return decode_stream(&rd, ver, base, hash_size, &ram, limit, max_output, &hist, cb, aux);
}
