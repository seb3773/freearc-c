#include "nbx_feat.h"

#include <math.h>
#include <string.h>

static int nbx_ent_q8(const int *hist, int n) {
  int i;
  double h = 0.0;
  double inv;
  if (n <= 0)
    return 0;
  inv = 1.0 / (double)n;
  for (i = 0; i < 256; i++) {
    double p;
    if (!hist[i])
      continue;
    p = (double)hist[i] * inv;
    h -= p * (log(p) / 0.6931471805599453);
  }
  if (h < 0.0)
    h = 0.0;
  if (h > 8.0)
    h = 8.0;
  return (int)(h * 256.0 + 0.5);
}

static int nbx_delta_ent(const unsigned char *b, size_t n, int lag) {
  int hist[256];
  size_t i, count = 0;
  if (lag <= 0 || (size_t)lag >= n)
    return 2048;
  memset(hist, 0, sizeof(hist));
  for (i = (size_t)lag; i < n; i++) {
    hist[(unsigned char)(b[i] - b[i - (size_t)lag])]++;
    count++;
  }
  return nbx_ent_q8(hist, (int)count);
}

static int nbx_class_ent(const unsigned char *b, size_t n, int mod, int cls) {
  int hist[256];
  size_t i, count = 0;
  memset(hist, 0, sizeof(hist));
  for (i = (size_t)cls; i < n; i += (size_t)mod) {
    hist[b[i]]++;
    count++;
  }
  return nbx_ent_q8(hist, (int)count);
}

static void nbx_pick_mm(struct NbxFeat *o) {
  int lags[4] = {2, 3, 4, 8};
  int ents[4];
  int i, best, hbest;
  ents[0] = o->hd2_q8;
  ents[1] = o->hd3_q8;
  ents[2] = o->hd4_q8;
  ents[3] = o->hd8_q8;
  best = 0;
  for (i = 1; i < 4; i++) {
    if (ents[i] < ents[best])
      best = i;
  }
  hbest = ents[best];
  /* 0.31 bit delta reduction catches real PCM/raw frames while keeping
   * printable text (FASTA/prose) out of mm. */
  if (o->h0_q8 - hbest < 80 || o->hd1_q8 - hbest < 64 || o->ascii_pct >= 80)
    return;
  if (lags[best] == 2) {
    o->mm_chan = 1;
    o->mm_word = 16;
  } else if (lags[best] == 3) {
    o->mm_chan = 3;
    o->mm_word = 8;
  } else if (lags[best] == 4) {
    o->mm_chan = 1;
    o->mm_word = 32;
  } else {
    o->mm_chan = 1;
    o->mm_word = 64;
  }
}

void nbx_analyze(const unsigned char *b, size_t n, struct NbxFeat *out) {
  int hist[256];
  size_t i, use;
  int ascii = 0;
  int e0, e1, epos[4], spread, quiet_hi;
  memset(out, 0, sizeof(*out));
  if (!b || n < 4096)
    return;
  use = n > 32768u ? 32768u : n;
  memset(hist, 0, sizeof(hist));
  for (i = 0; i < use; i++) {
    unsigned char c = b[i];
    hist[c]++;
    if (c == 9 || c == 10 || c == 13 || (c >= 32 && c < 127))
      ascii++;
  }
  out->h0_q8 = nbx_ent_q8(hist, (int)use);
  out->hd1_q8 = nbx_delta_ent(b, use, 1);
  out->hd2_q8 = nbx_delta_ent(b, use, 2);
  out->hd3_q8 = nbx_delta_ent(b, use, 3);
  out->hd4_q8 = nbx_delta_ent(b, use, 4);
  out->hd8_q8 = nbx_delta_ent(b, use, 8);
  out->ascii_pct = (int)((ascii * 100u) / use);

  nbx_pick_mm(out);
  if (out->mm_word == 16) {
    e0 = nbx_class_ent(b, use, 2, 0);
    e1 = nbx_class_ent(b, use, 2, 1);
    spread = e0 > e1 ? e0 - e1 : e1 - e0;
    if (spread < 128) {
      out->mm_chan = 2;
      out->mm_word = 8;
    }
  } else if (out->mm_word == 32) {
    for (i = 0; i < 4; i++)
      epos[i] = nbx_class_ent(b, use, 4, (int)i);
    spread = 0;
    for (i = 0; i < 4; i++) {
      int d = epos[0] > epos[i] ? epos[0] - epos[i] : epos[i] - epos[0];
      if (d > spread)
        spread = d;
    }
    quiet_hi = epos[3];
    if (spread < 160) {
      out->mm_chan = 4;
      out->mm_word = 8;
      out->mm_float = 0;
    } else if (quiet_hi < 900 && quiet_hi + 200 < epos[0]) {
      /* High byte looks like an IEEE exponent band rather than zeros. */
      int band = 0, seen = 0;
      int lo = 255, hi = 0;
      for (i = 3; i < use; i += 4) {
        unsigned char c = b[i];
        seen++;
        if (c < lo)
          lo = c;
        if (c > hi)
          hi = c;
        if (c >= 0x20 && c <= 0xC0)
          band++;
      }
      if (seen > 0 && band * 2 > seen && (hi - lo) < 96 &&
          hist[0] * 5 < (int)use)
        out->mm_float = 1;
    }
  } else if (out->mm_word == 64) {
    int lo = 0, hi = 0;
    for (i = 0; i < 4; i++)
      lo += nbx_class_ent(b, use, 8, (int)i);
    for (i = 4; i < 8; i++)
      hi += nbx_class_ent(b, use, 8, (int)i);
    if (hi + 512 > lo) {
      out->mm_chan = 2;
      out->mm_word = 32;
    }
  }

  if (out->h0_q8 >= 1970 && out->hd1_q8 >= 1900 && out->hd2_q8 >= 1900 &&
      out->hd4_q8 >= 1900 && out->ascii_pct < 20 && out->mm_word == 0)
    out->incomp = 1;
}

