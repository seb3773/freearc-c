/*
 * cls-dispack.c - Native 64-bit CLS v0.11 x86/x86-64 machine-code filter
 * for FreeArc-c.
 *
 * Pure-C99 port of YadeWira/PArc's clean-room dispack filter
 * (src/parc_dispack.pas + src/parc_dispack_walk.inc, MIT License,
 * commit 9f160f2393a471d3db187a4eac681965717f49ce).
 *
 * Note: uses its own hardened DSP1 v1 container (NOT wire-compatible with
 * legacy closed-source dispack070 streams; smaller, faster, lower RAM, and
 * supports x86 + x86-64 PE/ELF executables plus raw call-density fallback).
 *
 * Splits x86/x86-64 instructions into 8 streams:
 *   OP, D32, ADDR (BE32), I16, I32, CALL (BE32), JMP (BE32), RAW
 * Every walker decision uses already-known plaintext bytes, so encoding and
 * decoding are bit-exact for ANY input.
 *
 * Stream format (DSP1 v1):
 *   Stream Header (12 bytes):
 *     "DSP1" (4) | version=1 (1) | flags=0 (1) | reserved=0 (2) | hdr_crc32 (4 LE)
 *   Records (20-byte header):
 *     kind (1): 0x00 RAW, 0x01 filtered DISPACK block, 0xFF END
 *     reserved[3] = {0, 0, 0}
 *     raw_len (4 LE), pay_len (4 LE), raw_crc32 (4 LE), pay_crc32 (4 LE)
 *
 * Options (-mdispack:...):
 *   b=<size>             Block size in [64k, 64m] (default 8m; bare 1..64 = MiB)
 *   mode=auto|32|64      auto (PE/ELF + 4 KiB call-density heuristic) or force
 *                        raw 32-bit / 64-bit disassembly on entire blocks
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"
#include "../cls_crc32.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define DSP_HDR_SIZE   12u
#define DSP_REC_SIZE   20u
#define DSP_REC_RAW    0x00u
#define DSP_REC_FILT   0x01u
#define DSP_REC_END    0xFFu

#define DSP_MIN_BLK    (64u * 1024u)
#define DSP_DEF_BLK    (8u * 1024u * 1024u)
#define DSP_MAX_BLK    (64u * 1024u * 1024u)

#define XF_ESC         0xD6u
#define XF_SUB_LIT     0u
#define XF_MAXINSN     64u
#define XF_MAXPFX      14u
#define XF_SLACK       (32u * 1024u)
#define XF_LOOK        (64u * 1024u)
#define XF_PAD         64u
#define XF_WIN         4096u
#define XF_IO_QUANTUM  (256u * 1024u)

#define XF_IMM         0x0Fu
#define XF_MODRM       0x10u
#define XF_PFX         0x20u
#define XF_0F          0x40u
#define XF_VEX         0x80u

enum {
  XI_NONE = 0,
  XI_B = 1,
  XI_W = 2,
  XI_Z = 3,
  XI_V = 4,
  XI_ENTER = 5,
  XI_FAR = 6,
  XI_MOFFS = 7,
  XI_G3B = 8,
  XI_G3Z = 9,
  XI_REL8 = 10,
  XI_CALL = 11,
  XI_JMP = 12
};

enum {
  XS_OP = 0,
  XS_D32 = 1,
  XS_ADDR = 2,
  XS_I16 = 3,
  XS_I32 = 4,
  XS_CALL = 5,
  XS_JMP = 6,
  XS_RAW = 7,
  XF_NSTREAMS = 8
};

enum {
  DSP_MODE_AUTO = 0,
  DSP_MODE_32 = 32,
  DSP_MODE_64 = 64
};

static const uint8_t kMagic[4] = {'D', 'S', 'P', '1'};

static inline uint16_t ld16(const uint8_t *p) {
  return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8);
}

static inline uint32_t ld32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline void st32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t ld32_be(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void st32_be(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

/* Clean thread-safe table builder (zero mutable global state) */
static void build_tables_body(uint8_t t32[256], uint8_t t64[256],
                              uint8_t t0f[256]) {
  memset(t32, 0, 256);
  memset(t64, 0, 256);
  memset(t0f, 0, 256);

  for (int i = 0; i <= 7; i++) {
    for (int k = i * 8; k <= i * 8 + 3; k++) {
      t32[k] = XF_MODRM;
      t64[k] = XF_MODRM;
    }
    t32[i * 8 + 4] = XI_B;
    t64[i * 8 + 4] = XI_B;
    t32[i * 8 + 5] = XI_Z;
    t64[i * 8 + 5] = XI_Z;
  }
  t32[0x0F] = XF_0F;
  t64[0x0F] = XF_0F;
  static const uint8_t seg_pfx[4] = {0x26, 0x2E, 0x36, 0x3E};
  for (int i = 0; i < 4; i++) {
    t32[seg_pfx[i]] = XF_PFX;
    t64[seg_pfx[i]] = XF_PFX;
  }
  for (int i = 0x40; i <= 0x4F; i++)
    t64[i] = XF_PFX; /* REX */
  t32[0x62] = XF_VEX;
  t64[0x62] = XF_VEX; /* BOUND / EVEX */
  t32[0x63] = XF_MODRM;
  t64[0x63] = XF_MODRM;
  for (int i = 0x64; i <= 0x67; i++) {
    t32[i] = XF_PFX;
    t64[i] = XF_PFX;
  }
  t32[0x68] = XI_Z;
  t64[0x68] = XI_Z;
  t32[0x69] = XF_MODRM | XI_Z;
  t64[0x69] = XF_MODRM | XI_Z;
  t32[0x6A] = XI_B;
  t64[0x6A] = XI_B;
  t32[0x6B] = XF_MODRM | XI_B;
  t64[0x6B] = XF_MODRM | XI_B;
  for (int i = 0x70; i <= 0x7F; i++) {
    t32[i] = XI_REL8;
    t64[i] = XI_REL8;
  }
  t32[0x80] = XF_MODRM | XI_B;
  t64[0x80] = XF_MODRM | XI_B;
  t32[0x81] = XF_MODRM | XI_Z;
  t64[0x81] = XF_MODRM | XI_Z;
  t32[0x82] = XF_MODRM | XI_B;
  t64[0x82] = XF_MODRM | XI_B;
  t32[0x83] = XF_MODRM | XI_B;
  t64[0x83] = XF_MODRM | XI_B;
  for (int i = 0x84; i <= 0x8F; i++) {
    t32[i] = XF_MODRM;
    t64[i] = XF_MODRM;
  }
  t32[0x9A] = XI_FAR;
  for (int i = 0xA0; i <= 0xA3; i++) {
    t32[i] = XI_MOFFS;
    t64[i] = XI_MOFFS;
  }
  t32[0xA8] = XI_B;
  t64[0xA8] = XI_B;
  t32[0xA9] = XI_Z;
  t64[0xA9] = XI_Z;
  for (int i = 0xB0; i <= 0xB7; i++) {
    t32[i] = XI_B;
    t64[i] = XI_B;
  }
  for (int i = 0xB8; i <= 0xBF; i++) {
    t32[i] = XI_V;
    t64[i] = XI_V;
  }
  t32[0xC0] = XF_MODRM | XI_B;
  t64[0xC0] = XF_MODRM | XI_B;
  t32[0xC1] = XF_MODRM | XI_B;
  t64[0xC1] = XF_MODRM | XI_B;
  t32[0xC2] = XI_W;
  t64[0xC2] = XI_W;
  t32[0xC4] = XF_VEX;
  t64[0xC4] = XF_VEX;
  t32[0xC5] = XF_VEX;
  t64[0xC5] = XF_VEX;
  t32[0xC6] = XF_MODRM | XI_B;
  t64[0xC6] = XF_MODRM | XI_B;
  t32[0xC7] = XF_MODRM | XI_Z;
  t64[0xC7] = XF_MODRM | XI_Z;
  t32[0xC8] = XI_ENTER;
  t64[0xC8] = XI_ENTER;
  t32[0xCA] = XI_W;
  t64[0xCA] = XI_W;
  t32[0xCD] = XI_B;
  t64[0xCD] = XI_B;
  for (int i = 0xD0; i <= 0xD3; i++) {
    t32[i] = XF_MODRM;
    t64[i] = XF_MODRM;
  }
  t32[0xD4] = XI_B;
  t32[0xD5] = XI_B;
  for (int i = 0xD8; i <= 0xDF; i++) {
    t32[i] = XF_MODRM;
    t64[i] = XF_MODRM;
  }
  for (int i = 0xE0; i <= 0xE3; i++) {
    t32[i] = XI_REL8;
    t64[i] = XI_REL8;
  }
  for (int i = 0xE4; i <= 0xE7; i++) {
    t32[i] = XI_B;
    t64[i] = XI_B;
  }
  t32[0xE8] = XI_CALL;
  t64[0xE8] = XI_CALL;
  t32[0xE9] = XI_JMP;
  t64[0xE9] = XI_JMP;
  t32[0xEA] = XI_FAR;
  t32[0xEB] = XI_REL8;
  t64[0xEB] = XI_REL8;
  t32[0xF0] = XF_PFX;
  t64[0xF0] = XF_PFX;
  t32[0xF2] = XF_PFX;
  t64[0xF2] = XF_PFX;
  t32[0xF3] = XF_PFX;
  t64[0xF3] = XF_PFX;
  t32[0xF6] = XF_MODRM | XI_G3B;
  t64[0xF6] = XF_MODRM | XI_G3B;
  t32[0xF7] = XF_MODRM | XI_G3Z;
  t64[0xF7] = XF_MODRM | XI_G3Z;
  t32[0xFE] = XF_MODRM;
  t64[0xFE] = XF_MODRM;
  t32[0xFF] = XF_MODRM;
  t64[0xFF] = XF_MODRM;

  /* Two-byte map 0F xx (0F 38 and 0F 3A handled directly in the walker). */
  for (int i = 0x00; i <= 0x03; i++) t0f[i] = XF_MODRM;
  t0f[0x0D] = XF_MODRM;
  t0f[0x0F] = XF_MODRM | XI_B;
  for (int i = 0x10; i <= 0x2F; i++) t0f[i] = XF_MODRM;
  for (int i = 0x40; i <= 0x6F; i++) t0f[i] = XF_MODRM;
  for (int i = 0x70; i <= 0x73; i++) t0f[i] = XF_MODRM | XI_B;
  for (int i = 0x74; i <= 0x76; i++) t0f[i] = XF_MODRM;
  for (int i = 0x78; i <= 0x7F; i++) t0f[i] = XF_MODRM;
  for (int i = 0x80; i <= 0x8F; i++) t0f[i] = XI_JMP;
  for (int i = 0x90; i <= 0x9F; i++) t0f[i] = XF_MODRM;
  t0f[0xA3] = XF_MODRM;
  t0f[0xA4] = XF_MODRM | XI_B;
  t0f[0xA5] = XF_MODRM;
  t0f[0xAB] = XF_MODRM;
  t0f[0xAC] = XF_MODRM | XI_B;
  for (int i = 0xAD; i <= 0xAF; i++) t0f[i] = XF_MODRM;
  for (int i = 0xB0; i <= 0xB9; i++) t0f[i] = XF_MODRM;
  t0f[0xBA] = XF_MODRM | XI_B;
  for (int i = 0xBB; i <= 0xBF; i++) t0f[i] = XF_MODRM;
  t0f[0xC0] = XF_MODRM;
  t0f[0xC1] = XF_MODRM;
  t0f[0xC2] = XF_MODRM | XI_B;
  t0f[0xC3] = XF_MODRM;
  for (int i = 0xC4; i <= 0xC6; i++) t0f[i] = XF_MODRM | XI_B;
  t0f[0xC7] = XF_MODRM;
  for (int i = 0xD0; i <= 0xFF; i++) t0f[i] = XF_MODRM;
}

typedef struct {
  uint8_t t32[256];
  uint8_t t64[256];
  uint8_t t0f[256];
} XfTables;

/* ==================== Regions & Dynamic Arrays ==================== */

typedef struct {
  int64_t start;
  int64_t len;
  uint8_t mode; /* 32 or 64 */
  uint32_t va;
} XfRegion;

typedef struct {
  XfRegion *items;
  size_t count;
  size_t cap;
} XfRegionVec;

static int regvec_push(XfRegionVec *v, XfRegion r) {
  if (v->count == v->cap) {
    size_t nc = v->cap ? v->cap * 2u : 16u;
    if (nc < v->count + 1u || nc > SIZE_MAX / sizeof(XfRegion))
      return 0;
    XfRegion *p = (XfRegion *)realloc(v->items, nc * sizeof(XfRegion));
    if (!p)
      return 0;
    v->items = p;
    v->cap = nc;
  }
  v->items[v->count++] = r;
  return 1;
}

typedef struct {
  uint8_t *buf[XF_NSTREAMS];
  size_t cap[XF_NSTREAMS];
  size_t len[XF_NSTREAMS];
  uint8_t *p[XF_NSTREAMS];
  const uint8_t *e[XF_NSTREAMS];
} XfCtx;

static void xfctx_free(XfCtx *c) {
  for (int s = 0; s < XF_NSTREAMS; s++) {
    free(c->buf[s]);
    c->buf[s] = NULL;
    c->cap[s] = 0;
    c->len[s] = 0;
    c->p[s] = NULL;
    c->e[s] = NULL;
  }
}

static int xfctx_ensure(XfCtx *c, size_t extra[XF_NSTREAMS]) {
  for (int s = 0; s < XF_NSTREAMS; s++) {
    size_t need_free = extra ? extra[s] : XF_SLACK;
    size_t used = c->buf[s] ? (size_t)(c->p[s] - c->buf[s]) : 0u;
    if (c->cap[s] - used < need_free) {
      size_t nc = c->cap[s] ? c->cap[s] * 2u : 0u;
      size_t min_cap = used + need_free + XF_SLACK;
      if (min_cap < used)
        return 0;
      if (nc < min_cap)
        nc = min_cap;
      uint8_t *np = (uint8_t *)realloc(c->buf[s], nc);
      if (!np)
        return 0;
      c->buf[s] = np;
      c->cap[s] = nc;
      c->p[s] = np + used;
    }
  }
  return 1;
}

static int xfctx_check(const XfCtx *c) {
  for (int s = 0; s < XF_NSTREAMS; s++) {
    if (c->p[s] > c->e[s])
      return 0;
  }
  return 1;
}

/* ==================== Instruction Walker (Enc & Dec) ==================== */

static int xf_encode_region(const XfTables *tabs, XfCtx *c,
                            const uint8_t *plain, size_t reg_len,
                            const XfRegion *r) {
  uint8_t *sp[XF_NSTREAMS];
  uint8_t *save[XF_NSTREAMS];
  for (int s = 0; s < XF_NSTREAMS; s++)
    sp[s] = c->p[s];

  int m64 = (r->mode == 64);
  const uint8_t *tab = m64 ? tabs->t64 : tabs->t32;
  uint32_t va = r->va;
  size_t pos = 0;
  unsigned count = 0;

  while (pos < reg_len) {
    if ((++count & 63u) == 0u) {
      for (int s = 0; s < XF_NSTREAMS; s++)
        c->p[s] = sp[s];
      if (!xfctx_ensure(c, NULL))
        return 0;
      for (int s = 0; s < XF_NSTREAMS; s++)
        sp[s] = c->p[s];
    }

    size_t start = pos;
    if (plain[pos] == XF_ESC) {
      sp[XS_OP][0] = XF_ESC;
      sp[XS_OP][1] = XF_SUB_LIT;
      sp[XS_OP] += 2;
      pos++;
      continue;
    }

    int tail = (reg_len - pos < XF_MAXINSN);
    if (tail) {
      for (int s = 0; s < XF_NSTREAMS; s++)
        save[s] = sp[s];
    }

    int npfx = 0, o16 = 0, a16 = 0, rexw = 0;
    uint8_t b = 0, f = 0;
    for (;;) {
      b = plain[pos];
      *sp[XS_OP]++ = b;
      pos++;
      f = tab[b];
      if ((f & XF_PFX) == 0 || npfx >= (int)XF_MAXPFX)
        break;
      npfx++;
      if (b == 0x66)
        o16 = 1;
      else if (b == 0x67)
        a16 = 1;
      rexw = m64 && ((b & 0xF8) == 0x48);
    }

    int modrm_done = 0;
    uint8_t modrm = 0;
    if (f & XF_0F) {
      b = plain[pos];
      *sp[XS_OP]++ = b;
      pos++;
      if (b == 0x38) {
        *sp[XS_OP]++ = plain[pos++];
        f = XF_MODRM;
      } else if (b == 0x3A) {
        *sp[XS_OP]++ = plain[pos++];
        f = XF_MODRM | XI_B;
      } else {
        f = tabs->t0f[b];
      }
    } else if (f & XF_VEX) {
      modrm = plain[pos];
      *sp[XS_OP]++ = modrm;
      pos++;
      if (m64 || modrm >= 0xC0) {
        int map;
        if (b == 0xC5) {
          map = 1;
        } else if (b == 0xC4) {
          map = modrm & 0x1F;
          *sp[XS_OP]++ = plain[pos++];
        } else {
          map = modrm & 7;
          sp[XS_OP][0] = plain[pos++];
          sp[XS_OP][1] = plain[pos++];
          sp[XS_OP] += 2;
        }
        b = plain[pos];
        *sp[XS_OP]++ = b;
        pos++;
        if (map == 1) {
          f = tabs->t0f[b];
          if ((f & XF_IMM) != XI_B)
            f &= XF_MODRM;
          if (b != 0x77)
            f |= XF_MODRM;
        } else if (map == 3) {
          f = XF_MODRM | XI_B;
        } else {
          f = XF_MODRM;
        }
      } else {
        modrm_done = 1;
        f = XF_MODRM;
      }
    }

    size_t rip_at = SIZE_MAX;
    if (f & XF_MODRM) {
      if (!modrm_done) {
        modrm = plain[pos];
        *sp[XS_OP]++ = modrm;
        pos++;
      }
      if (modrm < 0xC0) {
        if (a16 && !m64) {
          if ((modrm & 0xC7) == 0x06 || modrm >= 0x80) {
            memcpy(sp[XS_D32], plain + pos, 2);
            sp[XS_D32] += 2;
            pos += 2;
          } else if (modrm >= 0x40) {
            *sp[XS_OP]++ = plain[pos++];
          }
        } else {
          int base = modrm & 7;
          if (base == 4) {
            uint8_t sib = plain[pos];
            *sp[XS_OP]++ = sib;
            pos++;
            base = sib & 7;
          }
          if (modrm >= 0x80) {
            memcpy(sp[XS_D32], plain + pos, 4);
            sp[XS_D32] += 4;
            pos += 4;
          } else if (modrm >= 0x40) {
            *sp[XS_OP]++ = plain[pos++];
          } else if (base == 5) {
            if (m64 && (modrm & 7) == 5) {
              rip_at = pos;
              pos += 4;
            } else {
              st32_be(sp[XS_ADDR], ld32(plain + pos));
              sp[XS_ADDR] += 4;
              pos += 4;
            }
          }
        }
      }
    }

    int kind = f & XF_IMM;
    switch (kind) {
    case XI_NONE:
      break;
    case XI_B:
    case XI_REL8:
      *sp[XS_OP]++ = plain[pos++];
      break;
    case XI_W:
      memcpy(sp[XS_I16], plain + pos, 2);
      sp[XS_I16] += 2;
      pos += 2;
      break;
    case XI_Z:
      if (o16) {
        memcpy(sp[XS_I16], plain + pos, 2);
        sp[XS_I16] += 2;
        pos += 2;
      } else {
        memcpy(sp[XS_I32], plain + pos, 4);
        sp[XS_I32] += 4;
        pos += 4;
      }
      break;
    case XI_V:
      if (rexw) {
        memcpy(sp[XS_I32], plain + pos, 8);
        sp[XS_I32] += 8;
        pos += 8;
      } else if (o16) {
        memcpy(sp[XS_I16], plain + pos, 2);
        sp[XS_I16] += 2;
        pos += 2;
      } else {
        memcpy(sp[XS_I32], plain + pos, 4);
        sp[XS_I32] += 4;
        pos += 4;
      }
      break;
    case XI_ENTER:
      memcpy(sp[XS_I16], plain + pos, 2);
      sp[XS_I16] += 2;
      pos += 2;
      *sp[XS_OP]++ = plain[pos++];
      break;
    case XI_FAR:
      if (o16) {
        memcpy(sp[XS_I16], plain + pos, 2);
        sp[XS_I16] += 2;
        pos += 2;
      } else {
        memcpy(sp[XS_I32], plain + pos, 4);
        sp[XS_I32] += 4;
        pos += 4;
      }
      memcpy(sp[XS_I16], plain + pos, 2);
      sp[XS_I16] += 2;
      pos += 2;
      break;
    case XI_MOFFS:
      if (m64) {
        if (a16) {
          st32_be(sp[XS_ADDR], ld32(plain + pos));
          sp[XS_ADDR] += 4;
          pos += 4;
        } else {
          memcpy(sp[XS_I32], plain + pos, 8);
          sp[XS_I32] += 8;
          pos += 8;
        }
      } else {
        if (a16) {
          memcpy(sp[XS_I16], plain + pos, 2);
          sp[XS_I16] += 2;
          pos += 2;
        } else {
          st32_be(sp[XS_ADDR], ld32(plain + pos));
          sp[XS_ADDR] += 4;
          pos += 4;
        }
      }
      break;
    case XI_G3B:
      if ((modrm & 0x38) < 0x10)
        *sp[XS_OP]++ = plain[pos++];
      break;
    case XI_G3Z:
      if ((modrm & 0x38) < 0x10) {
        if (o16) {
          memcpy(sp[XS_I16], plain + pos, 2);
          sp[XS_I16] += 2;
          pos += 2;
        } else {
          memcpy(sp[XS_I32], plain + pos, 4);
          sp[XS_I32] += 4;
          pos += 4;
        }
      }
      break;
    case XI_CALL:
      if (o16 && !m64) {
        memcpy(sp[XS_I16], plain + pos, 2);
        sp[XS_I16] += 2;
        pos += 2;
      } else {
        st32_be(sp[XS_CALL], ld32(plain + pos) + (va + (uint32_t)(pos + 4)));
        sp[XS_CALL] += 4;
        pos += 4;
      }
      break;
    case XI_JMP:
      if (o16 && !m64) {
        memcpy(sp[XS_I16], plain + pos, 2);
        sp[XS_I16] += 2;
        pos += 2;
      } else {
        st32_be(sp[XS_JMP], ld32(plain + pos) + (va + (uint32_t)(pos + 4)));
        sp[XS_JMP] += 4;
        pos += 4;
      }
      break;
    }

    if (rip_at != SIZE_MAX) {
      uint32_t v = va + (uint32_t)pos;
      st32_be(sp[XS_ADDR], ld32(plain + rip_at) + v);
      sp[XS_ADDR] += 4;
    }

    if (tail && pos > reg_len) {
      for (int s = 0; s < XF_NSTREAMS; s++)
        sp[s] = save[s];
      pos = start;
      size_t rem = reg_len - pos;
      sp[XS_OP][0] = XF_ESC;
      sp[XS_OP][1] = (uint8_t)rem;
      sp[XS_OP] += 2;
      memcpy(sp[XS_OP], plain + pos, rem);
      sp[XS_OP] += rem;
      pos = reg_len;
    }
  }

  for (int s = 0; s < XF_NSTREAMS; s++)
    c->p[s] = sp[s];
  return 1;
}

static int xf_decode_region(const XfTables *tabs, XfCtx *c, uint8_t *plain,
                            size_t reg_len, const XfRegion *r) {
  uint8_t *sp[XF_NSTREAMS];
  for (int s = 0; s < XF_NSTREAMS; s++)
    sp[s] = c->p[s];

  int m64 = (r->mode == 64);
  const uint8_t *tab = m64 ? tabs->t64 : tabs->t32;
  uint32_t va = r->va;
  size_t pos = 0;
  unsigned count = 0;

  while (pos < reg_len) {
    if ((++count & 63u) == 0u) {
      for (int s = 0; s < XF_NSTREAMS; s++)
        c->p[s] = sp[s];
      if (!xfctx_check(c))
        return 0;
    }

    if (*sp[XS_OP] == XF_ESC) {
      if ((size_t)(c->e[XS_OP] - sp[XS_OP]) < 2u)
        return 0;
      unsigned sub = sp[XS_OP][1];
      sp[XS_OP] += 2;
      if (sub == XF_SUB_LIT) {
        plain[pos++] = XF_ESC;
      } else if (sub < XF_MAXINSN && sub <= reg_len - pos &&
                 (size_t)(c->e[XS_OP] - sp[XS_OP]) >= sub) {
        memcpy(plain + pos, sp[XS_OP], sub);
        sp[XS_OP] += sub;
        pos += sub;
      } else {
        return 0;
      }
      continue;
    }

    int npfx = 0, o16 = 0, a16 = 0, rexw = 0;
    uint8_t b = 0, f = 0;
    for (;;) {
      b = *sp[XS_OP]++;
      plain[pos++] = b;
      f = tab[b];
      if ((f & XF_PFX) == 0 || npfx >= (int)XF_MAXPFX)
        break;
      npfx++;
      if (b == 0x66)
        o16 = 1;
      else if (b == 0x67)
        a16 = 1;
      rexw = m64 && ((b & 0xF8) == 0x48);
    }

    int modrm_done = 0;
    uint8_t modrm = 0;
    if (f & XF_0F) {
      b = *sp[XS_OP]++;
      plain[pos++] = b;
      if (b == 0x38) {
        plain[pos++] = *sp[XS_OP]++;
        f = XF_MODRM;
      } else if (b == 0x3A) {
        plain[pos++] = *sp[XS_OP]++;
        f = XF_MODRM | XI_B;
      } else {
        f = tabs->t0f[b];
      }
    } else if (f & XF_VEX) {
      modrm = *sp[XS_OP]++;
      plain[pos++] = modrm;
      if (m64 || modrm >= 0xC0) {
        int map;
        if (b == 0xC5) {
          map = 1;
        } else if (b == 0xC4) {
          map = modrm & 0x1F;
          plain[pos++] = *sp[XS_OP]++;
        } else {
          map = modrm & 7;
          plain[pos++] = sp[XS_OP][0];
          plain[pos++] = sp[XS_OP][1];
          sp[XS_OP] += 2;
        }
        b = *sp[XS_OP]++;
        plain[pos++] = b;
        if (map == 1) {
          f = tabs->t0f[b];
          if ((f & XF_IMM) != XI_B)
            f &= XF_MODRM;
          if (b != 0x77)
            f |= XF_MODRM;
        } else if (map == 3) {
          f = XF_MODRM | XI_B;
        } else {
          f = XF_MODRM;
        }
      } else {
        modrm_done = 1;
        f = XF_MODRM;
      }
    }

    size_t rip_at = SIZE_MAX;
    if (f & XF_MODRM) {
      if (!modrm_done) {
        modrm = *sp[XS_OP]++;
        plain[pos++] = modrm;
      }
      if (modrm < 0xC0) {
        if (a16 && !m64) {
          if ((modrm & 0xC7) == 0x06 || modrm >= 0x80) {
            memcpy(plain + pos, sp[XS_D32], 2);
            sp[XS_D32] += 2;
            pos += 2;
          } else if (modrm >= 0x40) {
            plain[pos++] = *sp[XS_OP]++;
          }
        } else {
          int base = modrm & 7;
          if (base == 4) {
            uint8_t sib = *sp[XS_OP]++;
            plain[pos++] = sib;
            base = sib & 7;
          }
          if (modrm >= 0x80) {
            memcpy(plain + pos, sp[XS_D32], 4);
            sp[XS_D32] += 4;
            pos += 4;
          } else if (modrm >= 0x40) {
            plain[pos++] = *sp[XS_OP]++;
          } else if (base == 5) {
            if (m64 && (modrm & 7) == 5) {
              rip_at = pos;
              pos += 4;
            } else {
              st32(plain + pos, ld32_be(sp[XS_ADDR]));
              sp[XS_ADDR] += 4;
              pos += 4;
            }
          }
        }
      }
    }

    int kind = f & XF_IMM;
    switch (kind) {
    case XI_NONE:
      break;
    case XI_B:
    case XI_REL8:
      plain[pos++] = *sp[XS_OP]++;
      break;
    case XI_W:
      memcpy(plain + pos, sp[XS_I16], 2);
      sp[XS_I16] += 2;
      pos += 2;
      break;
    case XI_Z:
      if (o16) {
        memcpy(plain + pos, sp[XS_I16], 2);
        sp[XS_I16] += 2;
        pos += 2;
      } else {
        memcpy(plain + pos, sp[XS_I32], 4);
        sp[XS_I32] += 4;
        pos += 4;
      }
      break;
    case XI_V:
      if (rexw) {
        memcpy(plain + pos, sp[XS_I32], 8);
        sp[XS_I32] += 8;
        pos += 8;
      } else if (o16) {
        memcpy(plain + pos, sp[XS_I16], 2);
        sp[XS_I16] += 2;
        pos += 2;
      } else {
        memcpy(plain + pos, sp[XS_I32], 4);
        sp[XS_I32] += 4;
        pos += 4;
      }
      break;
    case XI_ENTER:
      memcpy(plain + pos, sp[XS_I16], 2);
      sp[XS_I16] += 2;
      pos += 2;
      plain[pos++] = *sp[XS_OP]++;
      break;
    case XI_FAR:
      if (o16) {
        memcpy(plain + pos, sp[XS_I16], 2);
        sp[XS_I16] += 2;
        pos += 2;
      } else {
        memcpy(plain + pos, sp[XS_I32], 4);
        sp[XS_I32] += 4;
        pos += 4;
      }
      memcpy(plain + pos, sp[XS_I16], 2);
      sp[XS_I16] += 2;
      pos += 2;
      break;
    case XI_MOFFS:
      if (m64) {
        if (a16) {
          st32(plain + pos, ld32_be(sp[XS_ADDR]));
          sp[XS_ADDR] += 4;
          pos += 4;
        } else {
          memcpy(plain + pos, sp[XS_I32], 8);
          sp[XS_I32] += 8;
          pos += 8;
        }
      } else {
        if (a16) {
          memcpy(plain + pos, sp[XS_I16], 2);
          sp[XS_I16] += 2;
          pos += 2;
        } else {
          st32(plain + pos, ld32_be(sp[XS_ADDR]));
          sp[XS_ADDR] += 4;
          pos += 4;
        }
      }
      break;
    case XI_G3B:
      if ((modrm & 0x38) < 0x10)
        plain[pos++] = *sp[XS_OP]++;
      break;
    case XI_G3Z:
      if ((modrm & 0x38) < 0x10) {
        if (o16) {
          memcpy(plain + pos, sp[XS_I16], 2);
          sp[XS_I16] += 2;
          pos += 2;
        } else {
          memcpy(plain + pos, sp[XS_I32], 4);
          sp[XS_I32] += 4;
          pos += 4;
        }
      }
      break;
    case XI_CALL:
      if (o16 && !m64) {
        memcpy(plain + pos, sp[XS_I16], 2);
        sp[XS_I16] += 2;
        pos += 2;
      } else {
        st32(plain + pos, ld32_be(sp[XS_CALL]) - (va + (uint32_t)(pos + 4)));
        sp[XS_CALL] += 4;
        pos += 4;
      }
      break;
    case XI_JMP:
      if (o16 && !m64) {
        memcpy(plain + pos, sp[XS_I16], 2);
        sp[XS_I16] += 2;
        pos += 2;
      } else {
        st32(plain + pos, ld32_be(sp[XS_JMP]) - (va + (uint32_t)(pos + 4)));
        sp[XS_JMP] += 4;
        pos += 4;
      }
      break;
    }

    if (rip_at != SIZE_MAX) {
      uint32_t v = va + (uint32_t)pos;
      st32(plain + rip_at, ld32_be(sp[XS_ADDR]) - v);
      sp[XS_ADDR] += 4;
    }

    if (pos > reg_len)
      return 0;
  }

  for (int s = 0; s < XF_NSTREAMS; s++)
    c->p[s] = sp[s];
  return xfctx_check(c);
}

/* ==================== PE / ELF / Heuristic Region Scanner ==================== */

static int parse_pe(const uint8_t *p, size_t avail, int64_t base,
                    XfRegionVec *regs, int64_t *span_out) {
  *span_out = 0;
  if (avail < 0x40u)
    return 0;
  uint32_t lfa = ld32(p + 0x3C);
  if (lfa < 0x40u || lfa > XF_LOOK - 256u || (size_t)lfa + 24u + 0x60u > avail)
    return 0;
  if (ld32(p + lfa) != 0x00004550u)
    return 0;
  uint16_t machine = ld16(p + lfa + 4);
  uint8_t mode = 0;
  if (machine == 0x014Cu)
    mode = 32;
  else if (machine == 0x8664u)
    mode = 64;
  else
    return 0;
  uint16_t nsec = ld16(p + lfa + 6);
  uint16_t opt_size = ld16(p + lfa + 20);
  size_t opt = (size_t)lfa + 24u;
  if (nsec < 1u || nsec > 96u || opt_size < 0x60u ||
      opt + opt_size + 40u * (size_t)nsec > avail)
    return 0;
  uint16_t magic = ld16(p + opt);
  uint32_t image_base = 0;
  if (magic == 0x010Bu && mode == 32) {
    image_base = ld32(p + opt + 28);
    uint32_t ndd = ld32(p + opt + 92);
    if (ndd > 14u && opt_size >= 96u + 15u * 8u &&
        ld32(p + opt + 96 + 14 * 8 + 4) != 0u)
      return 0; /* skip .NET */
  } else if (magic == 0x020Bu && mode == 64) {
    image_base = ld32(p + opt + 24);
    uint32_t ndd = ld32(p + opt + 108);
    if (ndd > 14u && opt_size >= 112u + 15u * 8u &&
        ld32(p + opt + 112 + 14 * 8 + 4) != 0u)
      return 0; /* skip .NET */
  } else {
    return 0;
  }

  size_t sec = opt + opt_size;
  int64_t ends = 0;
  int found = 0;
  for (unsigned i = 0; i < nsec; i++) {
    const uint8_t *sh = p + sec + 40u * i;
    uint32_t vsize = ld32(sh + 8);
    uint32_t vaddr = ld32(sh + 12);
    uint32_t raw_size = ld32(sh + 16);
    uint32_t raw_ptr = ld32(sh + 20);
    uint32_t chars = ld32(sh + 36);
    if (raw_ptr >= (1u << 30) || raw_size >= (1u << 30))
      continue;
    int64_t end = (int64_t)raw_ptr + (int64_t)raw_size;
    if (end > ends)
      ends = end;
    if ((chars & (0x20u | 0x20000000u)) == 0u)
      continue;
    uint32_t len = raw_size;
    if (vsize > 0u && vsize < len)
      len = vsize;
    if (len < 16u)
      continue;
    XfRegion r;
    r.start = base + (int64_t)raw_ptr;
    r.len = (int64_t)len;
    r.mode = mode;
    r.va = image_base + vaddr;
    if (!regvec_push(regs, r))
      return -1;
    found = 1;
  }
  *span_out = ends;
  return found;
}

static int parse_elf(const uint8_t *p, size_t avail, int64_t base,
                     XfRegionVec *regs, int64_t *span_out) {
  *span_out = 0;
  if (avail < 64u || p[5] != 1u)
    return 0;
  uint8_t cls = p[4];
  uint16_t machine = ld16(p + 18);
  uint8_t mode = 0;
  uint32_t ph_off = 0;
  uint16_t ph_ent = 0, ph_num = 0;
  if (cls == 1u && machine == 3u) {
    mode = 32;
    ph_off = ld32(p + 28);
    ph_ent = ld16(p + 42);
    ph_num = ld16(p + 44);
    if (ph_ent < 32u)
      return 0;
  } else if (cls == 2u && machine == 62u) {
    mode = 64;
    if (ld32(p + 36) != 0u)
      return 0;
    ph_off = ld32(p + 32);
    ph_ent = ld16(p + 54);
    ph_num = ld16(p + 56);
    if (ph_ent < 56u)
      return 0;
  } else {
    return 0;
  }
  if (ph_num < 1u || ph_num > 256u || ph_off < 32u || ph_off > avail ||
      (size_t)ph_num > (avail - ph_off) / (size_t)ph_ent)
    return 0;

  int found = 0;
  int64_t span = 0;
  for (unsigned i = 0; i < ph_num; i++) {
    const uint8_t *e = p + ph_off + (size_t)ph_ent * i;
    uint32_t typ, flags, off, vaddr, sz;
    if (mode == 32) {
      typ = ld32(e);
      off = ld32(e + 4);
      vaddr = ld32(e + 8);
      sz = ld32(e + 16);
      flags = ld32(e + 24);
    } else {
      typ = ld32(e);
      flags = ld32(e + 4);
      off = ld32(e + 8);
      if (ld32(e + 12) != 0u)
        continue;
      vaddr = ld32(e + 16);
      sz = ld32(e + 32);
      if (ld32(e + 36) != 0u)
        continue;
    }
    if (typ != 1u)
      continue;
    if (off >= (1u << 31) || sz >= (1u << 31))
      continue;
    int64_t end = (int64_t)off + (int64_t)sz;
    if (end > span)
      span = end;
    if ((flags & 1u) == 0u || sz < 16u)
      continue;
    XfRegion r;
    r.start = base + (int64_t)off;
    r.len = (int64_t)sz;
    r.mode = mode;
    r.va = vaddr;
    if (!regvec_push(regs, r))
      return -1;
    found = 1;
  }
  *span_out = span;
  return found;
}

static int heuristic_regions(const uint8_t *p, size_t len, int64_t base,
                             XfRegionVec *out) {
  int64_t run_start = -1;
  size_t run_rex = 0, run_calls = 0;
  size_t w = 0;
  while (w + XF_WIN <= len) {
    size_t calls = 0, rex = 0;
    size_t e = w + XF_WIN - 5u;
    for (size_t i = w; i < e; i++) {
      uint8_t b = p[i];
      if (b == 0xE8) {
        if (p[i + 4] == 0x00 || p[i + 4] == 0xFF)
          calls++;
      } else if (b == 0x48 || b == 0x4C) {
        switch (p[i + 1]) {
        case 0x89: case 0x8B: case 0x8D: case 0x83: case 0x85:
        case 0x63: case 0xC7: case 0x81: case 0x39: case 0x3B:
          rex++;
          break;
        default:
          break;
        }
      }
    }
    if (calls >= 16u) {
      if (run_start < 0) {
        run_start = (int64_t)w;
        run_rex = 0;
        run_calls = 0;
      }
      run_rex += rex;
      run_calls += calls;
    } else if (run_start >= 0 && (int64_t)w - run_start >= (int64_t)XF_WIN) {
      XfRegion r;
      r.start = base + run_start;
      r.len = (int64_t)w - run_start;
      r.mode = (run_rex * 2u > run_calls) ? 64 : 32;
      r.va = 0;
      if (!regvec_push(out, r))
        return 0;
      run_start = -1;
    } else {
      run_start = -1;
    }
    w += XF_WIN;
  }
  if (run_start >= 0 && (int64_t)w - run_start >= (int64_t)XF_WIN) {
    XfRegion r;
    r.start = base + run_start;
    r.len = (int64_t)w - run_start;
    r.mode = (run_rex * 2u > run_calls) ? 64 : 32;
    r.va = 0;
    if (!regvec_push(out, r))
      return 0;
  }
  return 1;
}

/* ==================== VInt / Buffer Helpers ==================== */

typedef struct {
  uint8_t *buf;
  size_t len;
  size_t cap;
} ByteBuf;

static int bb_reserve(ByteBuf *b, size_t extra) {
  if (extra > SIZE_MAX - b->len)
    return 0;
  size_t need = b->len + extra;
  if (need <= b->cap)
    return 1;
  size_t nc = b->cap ? b->cap * 2u : 256u;
  if (nc < need)
    nc = need;
  uint8_t *p = (uint8_t *)realloc(b->buf, nc);
  if (!p)
    return 0;
  b->buf = p;
  b->cap = nc;
  return 1;
}

static int bb_put_byte(ByteBuf *b, uint8_t v) {
  if (!bb_reserve(b, 1u))
    return 0;
  b->buf[b->len++] = v;
  return 1;
}

static int bb_put_u32(ByteBuf *b, uint32_t v) {
  if (!bb_reserve(b, 4u))
    return 0;
  st32(b->buf + b->len, v);
  b->len += 4u;
  return 1;
}

static int bb_put_vint(ByteBuf *b, uint64_t v) {
  for (;;) {
    if (v < 0x80u)
      return bb_put_byte(b, (uint8_t)v);
    if (!bb_put_byte(b, (uint8_t)((v & 0x7Fu) | 0x80u)))
      return 0;
    v >>= 7;
  }
}

static int bb_put_bytes(ByteBuf *b, const uint8_t *src, size_t n) {
  if (n == 0u)
    return 1;
  if (!bb_reserve(b, n))
    return 0;
  memcpy(b->buf + b->len, src, n);
  b->len += n;
  return 1;
}

static int read_vint(const uint8_t *buf, size_t len, size_t *pos,
                     uint64_t *out) {
  uint64_t v = 0;
  unsigned sh = 0;
  for (;;) {
    if (*pos >= len || sh >= 63u)
      return 0;
    uint8_t b = buf[(*pos)++];
    v |= (uint64_t)(b & 0x7Fu) << sh;
    if (b < 0x80u) {
      *out = v;
      return 1;
    }
    sh += 7u;
  }
}

/* ==================== CLS I/O & Options ==================== */

typedef struct {
  uint32_t blk;
  int mode; /* DSP_MODE_AUTO / 32 / 64 */
} DspOpts;

static int parse_opts(const char *raw, DspOpts *o) {
  o->blk = DSP_DEF_BLK;
  o->mode = DSP_MODE_AUTO;
  if (!raw || !*raw)
    return CLS_OK;
  const char *p = raw;
  while (*p) {
    const char *sep = p;
    while (*sep && *sep != ':' && *sep != ',' && *sep != ' ' && *sep != '\t')
      sep++;
    if (sep == p)
      return CLS_ERROR_INVALID_COMPRESSOR;
    size_t tlen = (size_t)(sep - p);
    if (tlen > 2 && p[0] == 'b' && p[1] == '=') {
      const char *q = p + 2;
      if (!isdigit((unsigned char)*q))
        return CLS_ERROR_INVALID_COMPRESSOR;
      uint64_t val = 0;
      while (q < sep && isdigit((unsigned char)*q)) {
        uint64_t d = (uint64_t)(*q - '0');
        if (val > (UINT64_MAX - d) / 10u)
          return CLS_ERROR_INVALID_COMPRESSOR;
        val = val * 10u + d;
        q++;
      }
      uint64_t mult = 1u;
      if (q < sep) {
        if (q + 1 != sep)
          return CLS_ERROR_INVALID_COMPRESSOR;
        char u = (char)tolower((unsigned char)*q);
        if (u == 'k')
          mult = 1024u;
        else if (u == 'm')
          mult = 1024u * 1024u;
        else
          return CLS_ERROR_INVALID_COMPRESSOR;
      } else if (val >= 1u && val <= 64u) {
        mult = 1024u * 1024u;
      }
      if (val > UINT64_MAX / mult)
        return CLS_ERROR_INVALID_COMPRESSOR;
      val *= mult;
      if (val < DSP_MIN_BLK || val > DSP_MAX_BLK)
        return CLS_ERROR_INVALID_COMPRESSOR;
      o->blk = (uint32_t)val;
    } else if (tlen >= 6 && strncmp(p, "mode=", 5) == 0) {
      const char *v = p + 5;
      size_t vlen = tlen - 5;
      if (vlen == 4 && memcmp(v, "auto", 4) == 0)
        o->mode = DSP_MODE_AUTO;
      else if (vlen == 2 && memcmp(v, "32", 2) == 0)
        o->mode = DSP_MODE_32;
      else if (vlen == 2 && memcmp(v, "64", 2) == 0)
        o->mode = DSP_MODE_64;
      else
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (tlen == 3 && memcmp(p, "x32", 3) == 0) {
      o->mode = DSP_MODE_32;
    } else if (tlen == 3 && memcmp(p, "x64", 3) == 0) {
      o->mode = DSP_MODE_64;
    } else if (tlen == 4 && memcmp(p, "auto", 4) == 0) {
      o->mode = DSP_MODE_AUTO;
    } else {
      return CLS_ERROR_INVALID_COMPRESSOR;
    }
    if (*sep) {
      p = sep + 1;
      if (!*p)
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else {
      break;
    }
  }
  return CLS_OK;
}

static int cls_write_all(CLS_CALLBACK cb, void *inst, const uint8_t *data,
                         size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > (size_t)INT_MAX)
      chunk = (size_t)INT_MAX;
    int rc = cb(inst, CLS_FULL_WRITE, (void *)(data + off), (int)chunk);
    if (rc < 0)
      return rc;
    if (rc != (int)chunk)
      return CLS_ERROR_WRITE;
    off += chunk;
  }
  return CLS_OK;
}

static int cls_read_up_to(CLS_CALLBACK cb, void *inst, uint8_t *dst,
                          size_t want, size_t *got_out) {
  size_t total = 0;
  int use_full = 0;
  while (total < want) {
    size_t req = want - total;
    if (req > XF_IO_QUANTUM)
      req = XF_IO_QUANTUM;
    int r = cb(inst, use_full ? CLS_FULL_READ : CLS_PARTIAL_READ, dst + total,
               (int)req);
    if (r == CLS_ERROR_NOT_IMPLEMENTED && !use_full) {
      use_full = 1;
      r = cb(inst, CLS_FULL_READ, dst + total, (int)req);
    }
    if (r < 0) {
      *got_out = total;
      return r;
    }
    if (r == 0)
      break;
    if ((size_t)r > req)
      return CLS_ERROR_READ;
    total += (size_t)r;
  }
  *got_out = total;
  return CLS_OK;
}

static int cls_read_full(CLS_CALLBACK cb, void *inst, uint8_t *dst,
                         size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > XF_IO_QUANTUM)
      chunk = XF_IO_QUANTUM;
    int rc = cb(inst, CLS_FULL_READ, dst + off, (int)chunk);
    if (rc < 0)
      return rc;
    if (rc == 0)
      break;
    if ((size_t)rc > chunk)
      return CLS_ERROR_READ;
    off += (size_t)rc;
  }
  if (off > (size_t)INT_MAX)
    return CLS_ERROR_READ;
  return (int)off;
}

static int read_payload_incremental(CLS_CALLBACK cb, void *inst, size_t pay_len,
                                    uint8_t **out_buf, size_t *out_cap,
                                    size_t slack) {
  size_t got = 0;
  while (got < pay_len) {
    size_t take = pay_len - got;
    if (take > XF_IO_QUANTUM)
      take = XF_IO_QUANTUM;
    size_t need = got + take + (got + take == pay_len ? slack : 0u);
    if (need > *out_cap) {
      size_t nc = *out_cap ? *out_cap * 2u : 0u;
      if (nc < need)
        nc = need;
      size_t max_need = pay_len + slack;
      if (nc > max_need)
        nc = max_need;
      uint8_t *nb = (uint8_t *)realloc(*out_buf, nc);
      if (!nb)
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      *out_buf = nb;
      *out_cap = nc;
    }
    int r = cls_read_full(cb, inst, *out_buf + got, take);
    if (r < 0)
      return r;
    if ((size_t)r != take)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    got += take;
  }
  if (slack > 0u)
    memset(*out_buf + pay_len, 0, slack);
  return CLS_OK;
}

static int emit_rec(CLS_CALLBACK cb, void *inst, uint8_t kind, uint32_t raw_len,
                    uint32_t pay_len, uint32_t raw_crc, uint32_t pay_crc,
                    const uint8_t *pay) {
  uint8_t h[DSP_REC_SIZE];
  memset(h, 0, sizeof(h));
  h[0] = kind;
  st32(h + 4, raw_len);
  st32(h + 8, pay_len);
  st32(h + 12, raw_crc);
  st32(h + 16, pay_crc);
  int rc = cls_write_all(cb, inst, h, sizeof(h));
  if (rc != CLS_OK)
    return rc;
  if (pay_len > 0u && pay)
    return cls_write_all(cb, inst, pay, pay_len);
  return CLS_OK;
}

/* ==================== Compress / Decompress ==================== */

static int encode_block(const XfTables *tabs, const uint8_t *fbuf, size_t flen,
                        size_t n, int64_t fbase, int force_mode,
                        XfRegionVec *regs_hdr, XfRegionVec *spans,
                        XfCtx *ctx, ByteBuf *pay) {
  int64_t be = fbase + (int64_t)n;
  XfRegionVec rs = {0}, hs = {0};

  if (force_mode != DSP_MODE_AUTO) {
    XfRegion r;
    r.start = 0;
    r.len = (int64_t)n;
    r.mode = (uint8_t)force_mode;
    r.va = (uint32_t)fbase;
    if (!regvec_push(&rs, r))
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } else {
    /* Scan PE/ELF headers starting within [0, n) using look-ahead up to flen. */
    for (size_t i = 0; i < n; i++) {
      if (fbuf[i] == 'M' && i + 1 < flen && fbuf[i + 1] == 'Z') {
        int64_t span = 0;
        int pr = parse_pe(fbuf + i, flen - i, fbase + (int64_t)i, regs_hdr,
                          &span);
        if (pr < 0) {
          free(rs.items);
          return CLS_ERROR_NOT_ENOUGH_MEMORY;
        }
        if (pr > 0) {
          XfRegion sp = {fbase + (int64_t)i, span, 0, 0};
          if (!regvec_push(spans, sp)) {
            free(rs.items);
            return CLS_ERROR_NOT_ENOUGH_MEMORY;
          }
        }
      } else if (fbuf[i] == 0x7Fu && i + 3 < flen && fbuf[i + 1] == 'E' &&
                 fbuf[i + 2] == 'L' && fbuf[i + 3] == 'F') {
        int64_t span = 0;
        int er = parse_elf(fbuf + i, flen - i, fbase + (int64_t)i, regs_hdr,
                           &span);
        if (er < 0) {
          free(rs.items);
          return CLS_ERROR_NOT_ENOUGH_MEMORY;
        }
        if (er > 0) {
          XfRegion sp = {fbase + (int64_t)i, span, 0, 0};
          if (!regvec_push(spans, sp)) {
            free(rs.items);
            return CLS_ERROR_NOT_ENOUGH_MEMORY;
          }
        }
      }
    }

    /* Collect clipped header regions inside [fbase, be), sorted. */
    for (size_t i = 0; i < regs_hdr->count; i++) {
      XfRegion r = regs_hdr->items[i];
      if (r.start >= be || r.start + r.len <= fbase)
        continue;
      if (r.start < fbase) {
        int64_t cut = fbase - r.start;
        r.va += (uint32_t)cut;
        r.len -= cut;
        r.start = fbase;
      }
      if (r.start + r.len > be)
        r.len = be - r.start;
      if (r.len < 16)
        continue;
      r.start -= fbase;
      if (!regvec_push(&rs, r)) {
        free(rs.items);
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      }
      size_t j = rs.count - 1u;
      while (j > 0u && rs.items[j - 1u].start > r.start) {
        rs.items[j] = rs.items[j - 1u];
        j--;
      }
      rs.items[j] = r;
    }

    /* Drop overlapping header regions. */
    size_t kept = 0;
    for (size_t i = 0; i < rs.count; i++) {
      if (kept > 0u &&
          rs.items[i].start < rs.items[kept - 1u].start + rs.items[kept - 1u].len)
        continue;
      rs.items[kept++] = rs.items[i];
    }
    rs.count = kept;

    /* Heuristic scan in gaps outside known executables. */
    int64_t prev = 0;
    size_t nr_hdr = rs.count;
    for (size_t i = 0; i <= nr_hdr; i++) {
      int64_t gap_end = (i < nr_hdr) ? rs.items[i].start : (int64_t)n;
      int64_t a = prev;
      while (gap_end - a >= (int64_t)XF_WIN) {
        int64_t z = gap_end;
        for (size_t j = 0; j < spans->count; j++) {
          int64_t ss = spans->items[j].start - fbase;
          int64_t se = ss + spans->items[j].len;
          if (ss < z && se > a) {
            if (ss <= a) {
              a = se;
              if (a >= gap_end)
                break;
            } else {
              z = ss;
            }
          }
        }
        if (a >= gap_end)
          break;
        if (z > gap_end)
          z = gap_end;
        if (z - a >= (int64_t)XF_WIN) {
          if (!heuristic_regions(fbuf + a, (size_t)(z - a), a, &hs)) {
            free(rs.items);
            free(hs.items);
            return CLS_ERROR_NOT_ENOUGH_MEMORY;
          }
        }
        a = z;
      }
      if (i < nr_hdr)
        prev = rs.items[i].start + rs.items[i].len;
    }

    for (size_t i = 0; i < hs.count; i++) {
      XfRegion r = hs.items[i];
      r.va = (uint32_t)(fbase + r.start);
      if (!regvec_push(&rs, r)) {
        free(rs.items);
        free(hs.items);
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      }
      size_t j = rs.count - 1u;
      while (j > 0u && rs.items[j - 1u].start > r.start) {
        rs.items[j] = rs.items[j - 1u];
        j--;
      }
      rs.items[j] = r;
    }
    free(hs.items);
  }

  /* Drop expired header regions / spans past be. */
  if (force_mode == DSP_MODE_AUTO) {
    size_t kr = 0;
    for (size_t i = 0; i < regs_hdr->count; i++) {
      if (regs_hdr->items[i].start + regs_hdr->items[i].len > be)
        regs_hdr->items[kr++] = regs_hdr->items[i];
    }
    regs_hdr->count = kr;
    size_t ks = 0;
    for (size_t i = 0; i < spans->count; i++) {
      if (spans->items[i].start + spans->items[i].len > be)
        spans->items[ks++] = spans->items[i];
    }
    spans->count = ks;
  }

  if (rs.count == 0u) {
    free(rs.items);
    return 0; /* no code regions -> caller emits REC_RAW */
  }

  /* Encode into the 8 streams. */
  for (int s = 0; s < XF_NSTREAMS; s++)
    ctx->p[s] = ctx->buf[s];
  if (!xfctx_ensure(ctx, NULL)) {
    free(rs.items);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  int64_t prev = 0;
  for (size_t i = 0; i < rs.count; i++) {
    XfRegion r = rs.items[i];
    if (r.start > prev) {
      size_t gap = (size_t)(r.start - prev);
      size_t extra[XF_NSTREAMS] = {0};
      extra[XS_RAW] = gap + XF_SLACK;
      if (!xfctx_ensure(ctx, extra)) {
        free(rs.items);
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      }
      memcpy(ctx->p[XS_RAW], fbuf + prev, gap);
      ctx->p[XS_RAW] += gap;
    }
    if (!xfctx_ensure(ctx, NULL) ||
        !xf_encode_region(tabs, ctx, fbuf + r.start, (size_t)r.len, &r)) {
      free(rs.items);
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    }
    prev = r.start + r.len;
  }
  if ((int64_t)n > prev) {
    size_t tail = (size_t)((int64_t)n - prev);
    size_t extra[XF_NSTREAMS] = {0};
    extra[XS_RAW] = tail + XF_SLACK;
    if (!xfctx_ensure(ctx, extra)) {
      free(rs.items);
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    }
    memcpy(ctx->p[XS_RAW], fbuf + prev, tail);
    ctx->p[XS_RAW] += tail;
  }

  size_t slen[XF_NSTREAMS];
  for (int s = 0; s < XF_NSTREAMS; s++)
    slen[s] = (size_t)(ctx->p[s] - ctx->buf[s]);

  /* Pack PArc-style block payload: NReg, region table, 8 stream lens, pad4, 8 streams (pad4). */
  pay->len = 0;
  int ok = bb_put_vint(pay, (uint64_t)rs.count);
  prev = 0;
  for (size_t i = 0; ok && i < rs.count; i++) {
    XfRegion r = rs.items[i];
    ok = bb_put_vint(pay, (uint64_t)(r.start - prev)) &&
         bb_put_vint(pay, (uint64_t)r.len) &&
         bb_put_byte(pay, (uint8_t)(r.mode == 64 ? 1 : 0)) &&
         bb_put_u32(pay, r.va);
    prev = r.start + r.len;
  }
  for (int s = 0; ok && s < XF_NSTREAMS; s++)
    ok = bb_put_vint(pay, (uint64_t)slen[s]);
  static const uint8_t zero4[4] = {0, 0, 0, 0};
  if (ok) {
    size_t pad = (4u - (pay->len & 3u)) & 3u;
    ok = bb_put_bytes(pay, zero4, pad);
  }
  for (int s = 0; ok && s < XF_NSTREAMS; s++) {
    ok = bb_put_bytes(pay, ctx->buf[s], slen[s]);
    if (ok) {
      size_t pad = (4u - (pay->len & 3u)) & 3u;
      ok = bb_put_bytes(pay, zero4, pad);
    }
  }
  free(rs.items);
  if (!ok || pay->len > UINT32_MAX)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  return 1; /* payload ready */
}

static int do_compress(CLS_CALLBACK cb, void *inst, const DspOpts *o) {
  XfTables tabs;
  build_tables_body(tabs.t32, tabs.t64, tabs.t0f);

  uint8_t sh[DSP_HDR_SIZE];
  memcpy(sh, kMagic, 4);
  sh[4] = 1u;
  sh[5] = sh[6] = sh[7] = 0u;
  st32(sh + 8, cls_crc32_ieee(0u, sh, 8));
  int rc = cls_write_all(cb, inst, sh, sizeof(sh));
  if (rc != CLS_OK)
    return rc;

  size_t blk = o->blk;
  size_t max_buf = blk + XF_LOOK + XF_PAD;
  uint8_t *fbuf = NULL;
  size_t fcap = 0, flen = 0;
  int64_t fbase = 0;
  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;
  XfRegionVec regs_hdr = {0}, spans = {0};
  XfCtx ctx;
  memset(&ctx, 0, sizeof(ctx));
  ByteBuf pay = {0};

  int eof = 0;
  while (!eof || flen > 0u) {
    while (!eof && flen < blk + XF_LOOK) {
      size_t want = (blk + XF_LOOK) - flen;
      if (want > XF_IO_QUANTUM)
        want = XF_IO_QUANTUM;
      if (flen + want + XF_PAD > fcap) {
        size_t nc = fcap ? fcap * 2u : (64u * 1024u);
        while (nc < flen + want + XF_PAD)
          nc *= 2u;
        if (nc > max_buf)
          nc = max_buf;
        uint8_t *nb = (uint8_t *)realloc(fbuf, nc);
        if (!nb) {
          rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
          goto cleanup;
        }
        fbuf = nb;
        fcap = nc;
      }
      size_t got = 0;
      rc = cls_read_up_to(cb, inst, fbuf + flen, want, &got);
      if (rc != CLS_OK)
        goto cleanup;
      if (got == 0u) {
        eof = 1;
        break;
      }
      flen += got;
    }
    if (flen == 0u)
      break;

    size_t n = (flen > blk) ? blk : flen;
    memset(fbuf + flen, 0, XF_PAD);
    uint32_t raw_crc = cls_crc32_ieee(0u, fbuf, n);
    stream_crc = cls_crc32_combine(stream_crc, raw_crc, (uint64_t)n);

    int er = encode_block(&tabs, fbuf, flen, n, fbase, o->mode, &regs_hdr,
                          &spans, &ctx, &pay);
    if (er < 0) {
      rc = er;
      goto cleanup;
    }
    if (er > 0) {
      uint32_t pay_crc = cls_crc32_ieee(0u, pay.buf, pay.len);
      rc = emit_rec(cb, inst, DSP_REC_FILT, (uint32_t)n, (uint32_t)pay.len,
                    raw_crc, pay_crc, pay.buf);
    } else {
      rc = emit_rec(cb, inst, DSP_REC_RAW, (uint32_t)n, (uint32_t)n, raw_crc,
                    raw_crc, fbuf);
    }
    if (rc != CLS_OK)
      goto cleanup;

    total_raw += n;
    fbase += (int64_t)n;
    if (flen > n)
      memmove(fbuf, fbuf + n, flen - n);
    flen -= n;
  }

  rc = emit_rec(cb, inst, DSP_REC_END, (uint32_t)(total_raw & 0xFFFFFFFFu),
                (uint32_t)(total_raw >> 32), stream_crc, 0u, NULL);

cleanup:
  free(fbuf);
  free(regs_hdr.items);
  free(spans.items);
  xfctx_free(&ctx);
  free(pay.buf);
  return rc;
}

static int decode_block(const XfTables *tabs, const uint8_t *pay,
                        size_t pay_len, uint8_t *out, size_t n) {
  size_t pos = 0;
  uint64_t nreg = 0;
  if (!read_vint(pay, pay_len, &pos, &nreg))
    return 0;
  if (nreg == 0u || nreg > n / 16u + 1u)
    return 0;

  XfRegion *regs = (XfRegion *)malloc((size_t)nreg * sizeof(XfRegion));
  if (!regs)
    return -1;

  uint64_t cur = 0;
  for (uint64_t i = 0; i < nreg; i++) {
    uint64_t gap = 0, rlen = 0;
    if (!read_vint(pay, pay_len, &pos, &gap) ||
        !read_vint(pay, pay_len, &pos, &rlen) ||
        pos + 5u > pay_len) {
      free(regs);
      return 0;
    }
    if (gap > n - cur || rlen < 1u || rlen > n - cur - gap) {
      free(regs);
      return 0;
    }
    uint8_t mb = pay[pos++];
    if (mb > 1u) {
      free(regs);
      return 0;
    }
    uint32_t va = ld32(pay + pos);
    pos += 4u;
    regs[i].start = (int64_t)(cur + gap);
    regs[i].len = (int64_t)rlen;
    regs[i].mode = (uint8_t)(mb ? 64 : 32);
    regs[i].va = va;
    cur += gap + rlen;
  }

  uint64_t slen[XF_NSTREAMS];
  uint64_t total_aligned = 0;
  for (int s = 0; s < XF_NSTREAMS; s++) {
    if (!read_vint(pay, pay_len, &pos, &slen[s]) ||
        slen[s] > 2u * (uint64_t)n + 65536u) {
      free(regs);
      return 0;
    }
    total_aligned += (slen[s] + 3u) & ~(uint64_t)3u;
  }
  size_t pad = (4u - (pos & 3u)) & 3u;
  if (pos + pad > pay_len || total_aligned != (uint64_t)(pay_len - pos - pad)) {
    free(regs);
    return 0;
  }
  for (size_t i = 0; i < pad; i++) {
    if (pay[pos + i] != 0u) {
      free(regs);
      return 0;
    }
  }
  pos += pad;

  XfCtx ctx;
  memset(&ctx, 0, sizeof(ctx));
  const uint8_t *ptr = pay + pos;
  for (int s = 0; s < XF_NSTREAMS; s++) {
    ctx.p[s] = (uint8_t *)ptr;
    ctx.e[s] = ptr + slen[s];
    size_t aligned = (size_t)((slen[s] + 3u) & ~(uint64_t)3u);
    for (size_t i = (size_t)slen[s]; i < aligned; i++) {
      if (ptr[i] != 0u) {
        free(regs);
        return 0;
      }
    }
    ptr += aligned;
  }

  size_t prev = 0;
  int ok = 1;
  for (uint64_t i = 0; i <= nreg; i++) {
    size_t gap = (i < nreg) ? ((size_t)regs[i].start - prev) : (n - prev);
    size_t raw_left = (size_t)(ctx.e[XS_RAW] - ctx.p[XS_RAW]);
    if (gap > raw_left) {
      ok = 0;
      break;
    }
    if (gap > 0u) {
      memcpy(out + prev, ctx.p[XS_RAW], gap);
      ctx.p[XS_RAW] += gap;
    }
    if (i == nreg)
      break;
    if (!xf_decode_region(tabs, &ctx, out + regs[i].start, (size_t)regs[i].len,
                          &regs[i])) {
      ok = 0;
      break;
    }
    prev = (size_t)(regs[i].start + regs[i].len);
  }
  for (int s = 0; ok && s < XF_NSTREAMS; s++) {
    if (ctx.p[s] != ctx.e[s])
      ok = 0;
  }
  free(regs);
  return ok;
}

static int do_decompress(CLS_CALLBACK cb, void *inst) {
  XfTables tabs;
  build_tables_body(tabs.t32, tabs.t64, tabs.t0f);

  uint8_t sh[DSP_HDR_SIZE];
  int hr = cls_read_full(cb, inst, sh, sizeof(sh));
  if (hr < 0)
    return hr;
  if (hr != (int)sizeof(sh) || memcmp(sh, kMagic, 4) != 0 || sh[4] != 1u ||
      sh[5] != 0u || sh[6] != 0u || sh[7] != 0u ||
      ld32(sh + 8) != cls_crc32_ieee(0u, sh, 8))
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  uint8_t *pay = NULL, *out = NULL;
  size_t pay_cap = 0, out_cap = 0;
  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;
  int rc = CLS_OK;

  for (;;) {
    uint8_t h[DSP_REC_SIZE];
    int rr = cls_read_full(cb, inst, h, sizeof(h));
    if (rr < 0) {
      rc = rr;
      goto cleanup;
    }
    if (rr != (int)sizeof(h) || h[1] != 0u || h[2] != 0u || h[3] != 0u) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }
    uint8_t kind = h[0];
    uint32_t raw_len = ld32(h + 4);
    uint32_t pay_len = ld32(h + 8);
    uint32_t raw_crc = ld32(h + 12);
    uint32_t pay_crc = ld32(h + 16);

    if (kind == DSP_REC_END) {
      uint64_t want = (uint64_t)raw_len | ((uint64_t)pay_len << 32);
      if (want != total_raw || raw_crc != stream_crc || pay_crc != 0u) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      uint8_t extra = 0;
      int er = cb(inst, CLS_PARTIAL_READ, &extra, 1);
      if (er == CLS_ERROR_NOT_IMPLEMENTED)
        er = cb(inst, CLS_FULL_READ, &extra, 1);
      if (er < 0)
        rc = er;
      else if (er != 0)
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    if ((kind != DSP_REC_RAW && kind != DSP_REC_FILT) || raw_len == 0u ||
        raw_len > DSP_MAX_BLK) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }
    size_t max_pay = (kind == DSP_REC_RAW) ? (size_t)raw_len
                                           : (size_t)raw_len * 2u + 65536u;
    if (kind == DSP_REC_RAW && (pay_len != raw_len || pay_crc != raw_crc)) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }
    if (pay_len == 0u || (size_t)pay_len > max_pay) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    size_t slack = (kind == DSP_REC_FILT) ? XF_SLACK : 0u;
    rc = read_payload_incremental(cb, inst, pay_len, &pay, &pay_cap, slack);
    if (rc != CLS_OK)
      goto cleanup;

    if (cls_crc32_ieee(0u, pay, pay_len) != pay_crc) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    if (kind == DSP_REC_RAW) {
      rc = cls_write_all(cb, inst, pay, raw_len);
    } else {
      if ((size_t)raw_len + XF_PAD > out_cap) {
        size_t nc = (size_t)raw_len + XF_PAD;
        uint8_t *nb = (uint8_t *)realloc(out, nc);
        if (!nb) {
          rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
          goto cleanup;
        }
        out = nb;
        out_cap = nc;
      }
      int dr = decode_block(&tabs, pay, pay_len, out, raw_len);
      if (dr < 0) {
        rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto cleanup;
      }
      if (dr == 0 || cls_crc32_ieee(0u, out, raw_len) != raw_crc) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      rc = cls_write_all(cb, inst, out, raw_len);
    }
    if (rc != CLS_OK)
      goto cleanup;

    stream_crc = cls_crc32_combine(stream_crc, raw_crc, (uint64_t)raw_len);
    total_raw += raw_len;
  }

cleanup:
  free(pay);
  free(out);
  return rc;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (!callback)
    return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"dispack.parc", 0);
    callback(instance, CLS_VERSION, (void *)"1.0.0", 0);
    (void)callback(instance, CLS_DESC, (void *)"x86/x64 executable instruction filter (DisPack)", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mdispack[:b=64k..64m]  (default b=8m)", 0);
    callback(instance, CLS_THREAD_SAFE, NULL, 1);
    callback(instance, CLS_STREAM_MODE, NULL,
             CLS_MODE_STREAMING | CLS_MODE_BLOCK_SAFE | CLS_MODE_DETERMINISTIC);
    return CLS_OK;
  case CLS_DONE:
  case CLS_FLUSH:
    return CLS_OK;
  case CLS_PROBE:
    return CLS_ERROR_NOT_IMPLEMENTED;
  case CLS_PREPARE_METHOD: {
    char raw[CLS_MAX_PARAMSTR_SIZE];
    memset(raw, 0, sizeof(raw));
    int rc = callback(instance, CLS_GET_PARAMSTR, raw, sizeof(raw));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;
    DspOpts o;
    rc = parse_opts(raw, &o);
    if (rc != CLS_OK)
      return rc;
    uint64_t cmem = (uint64_t)o.blk * 3ULL + (4ULL << 20);
    uint64_t dmem = (uint64_t)o.blk * 2ULL + (4ULL << 20);
    if (cmem > (uint64_t)INT_MAX)
      cmem = (uint64_t)INT_MAX;
    if (dmem > (uint64_t)INT_MAX)
      dmem = (uint64_t)INT_MAX;
    int r = callback(instance, CLS_BLOCK, NULL, (int)o.blk);
    if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
      return r;
    r = callback(instance, CLS_MEMORY, NULL, (int)cmem);
    if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
      return r;
    r = callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, (int)dmem);
    if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
      return r;
    r = callback(instance, CLS_EXPAND_DATA, NULL, 1);
    if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
      return r;
    return CLS_OK;
  }
  case CLS_COMPRESS: {
    char raw[CLS_MAX_PARAMSTR_SIZE];
    memset(raw, 0, sizeof(raw));
    int rc = callback(instance, CLS_GET_PARAMSTR, raw, sizeof(raw));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;
    DspOpts o;
    rc = parse_opts(raw, &o);
    if (rc != CLS_OK)
      return rc;
    return do_compress(callback, instance, &o);
  }
  case CLS_DECOMPRESS:
    return do_decompress(callback, instance);
  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
