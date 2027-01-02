/* Layer 5's pixel loop, in C: one line of an image's unfiltered bytes,
   coded or decoded with ppamodel's model, bit for bit what ppamodel's
   Pascal reference does (the suite codes the same images with both and
   demands identical streams; PPA_NOC=1 picks the Pascal one).

   Called through ppamodel.pas, which owns every table and every buffer:
   this file takes no memory and calls no library, so the object links the
   same with FreePascal on every platform. Integer arithmetic only, the
   same as the Pascal: divisions truncate toward zero in both, products stay
   in 32 bits where the Pascal's do, the counters' update in 64. Build with
   -O3 -fwrapv -ffp-contract=off (pas/build_c.sh). */
#include <stdint.h>

#define NCTX 8
#define NIN (NCTX + 2)   /* the contexts, the match model and a bias; then the
                            expected bytes of version 7 (st[NCTX + 2], [NCTX + 3]) */
#define NINP 12          /* a weight set's row: NIN and zeros (ppamodel's NINP) */

/* The mixer works on whole rows, NINP lanes, in GCC's and clang's vector
   types: SSE2 on x86, NEON on arm64, plain code where there is neither.
   Each lane does exactly what the Pascal does to one input (a division
   truncates toward zero: x / 2^s is (x + (x < 0 ? 2^s - 1 : 0)) >> s), so
   the sums and the weights are the reference's, bit for bit. */
typedef int32_t v4 __attribute__((vector_size(16)));
#define NV (NINP / 4)

/* macros, not functions: a vector passed or returned has no ABI where
   the build has no vector unit (32-bit x86 without SSE) */
#define LOAD4(v, p) __builtin_memcpy(&(v), (p), sizeof(v4))
#define STORE4(p, v) __builtin_memcpy((p), &(v), sizeof(v4))
#define DIV_POW2(x, s) (((x) + (((x) >> 31) & ((1 << (s)) - 1))) >> (s))
#define HSUM4(v) ((v)[0] + (v)[1] + (v)[2] + (v)[3])
#define MINLEN 6

/* ppamodel's TCounter: the probability as p xor 0x8000, its count */
typedef struct { uint16_t q; uint8_t n, pad; } ctr_t;

/* ppamodel.TRowArgs, as FreePascal lays it out: pointers and SizeInt */
typedef struct {
  uint8_t *row;            /* the line, written when decoding */
  const uint8_t *prior;    /* the line above in the same pass, or the line itself */
  intptr_t rb, bpp, hasPrior;
  ctr_t *t[NCTX];
  int32_t *w;              /* the mixer: [16 * 8][NIN] */
  const int32_t *recip;    /* ppaarith.RECIPROCAL */
  const int16_t *stretch;  /* ppaarith.STRETCH_TAB */
  const uint16_t *squash;  /* ppaarith.SQUASH_TAB */
  intptr_t bucketBits, limit, wMax, rate, stretchMax;
  uint32_t *x1, *x2, *x;   /* the coder's state (x: the decoder's only) */
  uint8_t *buf;            /* the encoder's output, or the decoder's input */
  intptr_t *pos;           /* where in buf */
  intptr_t len;            /* the decoder's input length */
  intptr_t encoding;
  uint16_t *apm;           /* the final refinement: [16][256][33] */
  const uint8_t *prior2;   /* the line two above in the same pass, or NULL */
  /* the match model: the image's bytes from the start, where this line
     starts in them, a hash table of positions, its bits, the match's state
     (where it points, how long it is) and its counters [16][2] */
  const uint8_t *data;
  intptr_t rowPos;
  uint32_t *mtab;
  intptr_t mbits;
  intptr_t *mptr, *mlen;
  ctr_t *mm;
  intptr_t sample16;       /* 16-bit samples, two bytes each, high first: 1 the
                              model of versions up to 6, 2 version 7's, 3
                              version 8's (blue by green and red) */
  intptr_t bandStart;      /* where the band starts in data: nothing before it is read */
  /* an Adam7 image coded whole on its canvas (the Adam7 model, MODE_ADAM):
     the image at full size, written as its bytes are coded, its width and
     height, this line's pass and row on it, and the pass of each pixel of
     an 8x8 block; cv NULL: the slow model's contexts, as before */
  uint8_t *cv;
  intptr_t cvW, cvH, pass, yy;
  const uint8_t *passOf;
  /* the expected bytes of stream version 7: their counters, [24 states][2]
     (0 to 7 the 16-bit model's, 8 to 15 and 16 to 23 the two of 8-bit
     samples), and whether an image of 8-bit samples (or fewer) takes them */
  ctr_t *e16c;
  intptr_t expect8;
} rowargs_t;

static inline uint32_t hash3(uint32_t a, uint32_t b, uint32_t c) {
  uint32_t r = (a * 2654435761u) ^ (b * 2246822519u) ^ (c * 3266489917u);
  return r ^ (r >> 15);
}

static inline uint32_t bucket_hash(uint32_t ctx, uint32_t nib) {
  uint32_t r = ctx ^ (nib * 2654435761u);
  return r ^ ((r >> 13) * 2246822519u);
}

/* ppamodel's CounterUpdate: p moves toward the target by recip[n] / 65536
   of the way, the product truncated toward zero, and n counts up to nmax.
   No branch, no 64-bit product: |target - p| < 2^16 and recip[n] < 2^16, so
   |product| fits 32 bits unsigned, and truncating toward zero is the floor
   of |product| / 2^16 with the sign put back. */
static inline void ctr_update(ctr_t *c, int target, const int32_t *recip, int nmax) {
  int pp = c->q ^ 0x8000, d = target - pp, sg = d >> 31;
  uint32_t m = ((uint32_t)((d ^ sg) - sg) * (uint32_t)recip[c->n]) >> 16;
  int q = ((int)m ^ sg) - sg;
  c->q = (uint16_t)((uint16_t)(pp + q) ^ 0x8000);
  c->n = (uint8_t)(c->n + (c->n < nmax));
}

static inline int abs_i(int v) { return v < 0 ? -v : v; }
static inline int clamp255(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

/* Whether the canvas's pixel (x, y) is known when (X, Y) of pass p is
   coded: a pass before p's, or p's before it */
#define V16(r, i) (((int)(r)[i] << 8) | (r)[(i) + 1])
static inline int clamp16(int v) { return v < 0 ? 0 : v > 65535 ? 65535 : v; }
/* a 16-bit sample of the canvas, its high byte at o */
#define CV16(a, o) (((int)(a)->cv[o] << 8) | (a)->cv[(o) + 1])
/* the rounded average of the neighbours known */
static inline int avg4(int l, int r, int u, int d, int hl, int hr, int hu, int hd) {
  int t = 0, n = 0;
  if (hl) { t += l; n++; }
  if (hr) { t += r; n++; }
  if (hu) { t += u; n++; }
  if (hd) { t += d; n++; }
  return n > 0 ? (t + n / 2) / n : 0;
}

static inline int cv_known(const rowargs_t *a, intptr_t x, intptr_t y, int p, intptr_t X, intptr_t Y) {
  int q;
  if (x < 0 || y < 0 || x >= a->cvW || y >= a->cvH) return 0;
  q = a->passOf[(y & 7) * 8 + (x & 7)];
  return q < p || (q == p && (y < Y || (y == Y && x < X)));
}

/* The nearest known pixel from (X, Y) in the direction (dx, dy), up to 8
   steps: its first byte on the canvas, or -1 */
static intptr_t cv_near(const rowargs_t *a, int dx, int dy, int p, intptr_t X, intptr_t Y) {
  for (intptr_t t = 1; t <= 8; t++)
    if (cv_known(a, X + dx * t, Y + dy * t, p, X, Y)) return ((Y + dy * t) * a->cvW + X + dx * t) * a->bpp;
  return -1;
}

/* The line's loop, compiled twice on x86-64 (ppam_row below): SSE2's, and
   SSE4.1's where the processor has it (one instruction for the mixer's
   32-bit products, which SSE2 makes of four; the slow model decodes about
   8% faster). Integer arithmetic only: both give the same bits. */
static inline __attribute__((always_inline)) void row_k(rowargs_t *a) {
  uint8_t *row = a->row;
  const uint8_t *prior = a->prior;
  const intptr_t rb = a->rb, bpp = a->bpp;
  const int hasPrior = (int)a->hasPrior;
  const uint32_t bmask = ((uint32_t)1 << a->bucketBits) - 1;
  const int bshift = 32 - (int)a->bucketBits;
  const int limit = (int)a->limit, wMax = (int)a->wMax, rate = (int)a->rate, smax = (int)a->stretchMax;
  const int enc = (int)a->encoding;
  uint32_t x1 = *a->x1, x2 = *a->x2, x = enc ? 0 : *a->x;
  intptr_t pos = *a->pos;
  uint8_t *buf = a->buf;
  const intptr_t len = a->len;
  intptr_t k = bpp - 1;
  ctr_t *t[NCTX];
  const int16_t *stretch = a->stretch;
  const int32_t *recip = a->recip;
  const int nmax = limit < 255 ? limit : 255;
  for (int i = 0; i < NCTX; i++) t[i] = a->t[i];
  /* the inputs past NIN stay 0: their lanes add nothing, change no weight */
  /* the canvas: the pixel's place, its nearest known neighbours (-1: none),
     the average of each channel's around it */
  static const int AX0[7] = {0, 4, 0, 2, 0, 1, 0}, ADX[7] = {8, 8, 4, 4, 2, 2, 1};
  const int cpass = (int)a->pass;
  intptr_t cX = 0, cself = 0, oL = -1, oR = -1, oU = -1, oD = -1, oUL = -1, oUU = -1, oLL = -1;
  int a4prev[16];

  for (intptr_t xx = 0; xx < rb; xx++) {
    int W, N, NW, NE, grad, avg, res, act;
    uint32_t base[NCTX], bkt[NCTX], idx[NCTX];
    int32_t st[NINP];
    int e16 = -1, e16b = 0, e2 = -1, e2b = 0;
    for (int i = NIN; i < NINP; i++) st[i] = 0;
    if (++k == bpp) k = 0;
    if (a->cv) {
      const intptr_t Y = a->yy;
      int L, U, R, D, UL, a2, a3, a4, s4, cp = 0, ip = 0, dL = 0, dU = 0, UU, LL, hR, hD;
      uint32_t npU = 0, npD = 0, cur = 0;
      if (k == 0) {
        /* a new pixel: where it is, where its neighbours are */
        cX = AX0[cpass] + (xx / bpp) * ADX[cpass];
        cself = (Y * a->cvW + cX) * bpp;
        oL = cv_near(a, -1, 0, cpass, cX, Y); oR = cv_near(a, 1, 0, cpass, cX, Y);
        oU = cv_near(a, 0, -1, cpass, cX, Y); oD = cv_near(a, 0, 1, cpass, cX, Y);
        oUL = cv_near(a, -1, -1, cpass, cX, Y);
        oUU = -1; oLL = -1;
        if (oU >= 0) {
          intptr_t uy = oU / bpp / a->cvW, y2 = 2 * uy - Y;
          if (cv_known(a, cX, y2, cpass, cX, Y)) oUU = (y2 * a->cvW + cX) * bpp;
        }
        if (oL >= 0) {
          intptr_t lx = (oL / bpp) % a->cvW, x2 = 2 * lx - cX;
          if (cv_known(a, x2, Y, cpass, cX, Y)) oLL = (Y * a->cvW + x2) * bpp;
        }
      }
      L = oL >= 0 ? a->cv[oL + k] : (oU >= 0 ? a->cv[oU + k] : 0);
      U = oU >= 0 ? a->cv[oU + k] : L;
      R = oR >= 0 ? a->cv[oR + k] : L;
      D = oD >= 0 ? a->cv[oD + k] : U;
      UL = oUL >= 0 ? a->cv[oUL + k] : U;
      UU = oUU >= 0 ? a->cv[oUU + k] : U;
      LL = oLL >= 0 ? a->cv[oLL + k] : L;
      hR = oR >= 0; hD = oD >= 0;
      a2 = hR ? (L + R + 1) >> 1 : clamp255(L + U - UL);
      a3 = hD ? (U + D + 1) >> 1 : U;
      s4 = 0; a4 = 0;
      if (oL >= 0) { a4 += L; s4++; }
      if (hR) { a4 += R; s4++; }
      if (oU >= 0) { a4 += U; s4++; }
      if (hD) { a4 += D; s4++; }
      a4 = s4 > 0 ? (a4 + s4 / 2) / s4 : 0;
      if (k > 0) {
        int q = a->cv[cself + k - 1], i1, j1;
        cp = q; ip = a4prev[(k - 1) & 15];
        i1 = oL >= 0 ? a->cv[oL + k - 1] : q;
        j1 = oU >= 0 ? a->cv[oU + k - 1] : i1;
        dL = q - i1; dU = q - j1;
      }
      a4prev[k & 15] = a4;
      {
        int d = abs_i(L - R) * hR + abs_i(U - D) * hD + abs_i(L - U);
        act = d == 0 ? 0 : d < 4 ? 1 : d < 8 ? 2 : d < 16 ? 3 : d < 32 ? 4 : d < 64 ? 5 : d < 128 ? 6 : 7;
      }
      {
        intptr_t nb = bpp < 4 ? bpp : 4;
        for (intptr_t i = 0; i < nb; i++) {
          npU = (npU << 8) | (oU >= 0 ? a->cv[oU + i] : 0);
          npD = (npD << 8) | (hD ? a->cv[oD + i] : (hR ? a->cv[oR + i] : 0));
        }
        for (intptr_t i = 0; i < k; i++) cur = (cur << 8) | a->cv[cself + i];
      }
      base[0] = hash3((uint32_t)k, (uint32_t)clamp255(U + dU), 3);
      base[1] = hash3((uint32_t)k, (uint32_t)clamp255(L + dL), 5);
      base[2] = hash3((uint32_t)k, (uint32_t)clamp255(2 * U - UU) | ((uint32_t)clamp255(2 * L - LL) << 8), 7);
      base[3] = hash3((uint32_t)k * 0x1000193u ^ cur, npU, 8);
      base[4] = hash3((uint32_t)k, (uint32_t)a2 | ((uint32_t)hR << 8), 9);
      base[5] = hash3((uint32_t)k, (uint32_t)a3 | ((uint32_t)hD << 8), 10);
      base[6] = hash3((uint32_t)k, (uint32_t)clamp255(a4 + cp - ip) | ((uint32_t)(cp - ip + 256) << 8), 12);
      base[7] = hash3((uint32_t)k * 0x1000193u ^ cur, npD, (uint32_t)(14 + hD));
      if (a->sample16 == 2) {
        /* 16-bit samples on the canvas: the high byte's contexts on whole
           samples (the neighbours', the channel before's residual over the
           average of its own); the low byte keeps the byte contexts above
           (U + dU and L + dL there are the low byte after its high one) but
           the average's, taken relative to the high byte; and the expected
           byte, as in the line model */
        const int lo = k & 1, c = k >> 1, sh = k - lo;
        int L16 = oL >= 0 ? CV16(a, oL + sh) : (oU >= 0 ? CV16(a, oU + sh) : 0);
        int U16 = oU >= 0 ? CV16(a, oU + sh) : L16;
        int R16 = oR >= 0 ? CV16(a, oR + sh) : L16;
        int D16 = oD >= 0 ? CV16(a, oD + sh) : U16;
        int UL16 = oUL >= 0 ? CV16(a, oUL + sh) : U16;
        int UU16 = oUU >= 0 ? CV16(a, oUU + sh) : U16;
        int LL16 = oLL >= 0 ? CV16(a, oLL + sh) : L16;
        int b2 = hR ? (L16 + R16 + 1) >> 1 : clamp16(L16 + U16 - UL16);
        int b3 = hD ? (U16 + D16 + 1) >> 1 : U16;
        int b4 = avg4(L16, R16, U16, D16, oL >= 0, hR, oU >= 0, hD);
        int r1 = 0, dL1 = 0, dU1 = 0, d, p6;
        if (c > 0) {
          /* the channel before: its value against its own neighbours */
          const intptr_t s1 = sh - 2;
          int q = CV16(a, cself + s1);
          int l1 = oL >= 0 ? CV16(a, oL + s1) : (oU >= 0 ? CV16(a, oU + s1) : 0);
          int u1 = oU >= 0 ? CV16(a, oU + s1) : l1;
          int rr1 = oR >= 0 ? CV16(a, oR + s1) : l1;
          int dd1 = oD >= 0 ? CV16(a, oD + s1) : u1;
          r1 = q - avg4(l1, rr1, u1, dd1, oL >= 0, hR, oU >= 0, hD);
          dL1 = q - l1; dU1 = q - u1;
        }
        d = abs_i(L16 - R16) * hR + abs_i(U16 - D16) * hD + abs_i(L16 - U16);
        act = d == 0 ? 0 : d < 16 ? 1 : d < 64 ? 2 : d < 256 ? 3 : d < 1024 ? 4 : d < 4096 ? 5 : d < 16384 ? 6 : 7;
        p6 = clamp16(b4 + r1);
        if (!lo) {
          const uint32_t cl = c > 0 ? (r1 < -255 ? 0 : r1 > 255 ? 2 : 1) : 3;
          base[0] = hash3((uint32_t)k, (uint32_t)clamp16(U16 + dU1) >> 8, 41);
          base[1] = hash3((uint32_t)k, (uint32_t)clamp16(L16 + dL1) >> 8, 42);
          base[2] = hash3((uint32_t)k, ((uint32_t)clamp16(2 * U16 - UU16) >> 8) | ((uint32_t)clamp16(2 * L16 - LL16) >> 8 << 8), 43);
          base[4] = hash3((uint32_t)k, ((uint32_t)b2 >> 8) | ((uint32_t)hR << 8), 44);
          base[5] = hash3((uint32_t)k, ((uint32_t)b3 >> 8) | ((uint32_t)hD << 8), 45);
          base[6] = hash3((uint32_t)k, ((uint32_t)p6 >> 8) | (cl << 8), 46);
          e16 = p6 >> 8;
          e16b = 4 + (act > 3 ? 3 : act);
        } else {
          const int hb = a->cv[cself + sh];
          const int fw = oL >= 0 && a->cv[oL + sh] == a->cv[oL + sh + 1];
          const int fn = oU >= 0 && a->cv[oU + sh] == a->cv[oU + sh + 1];
          int l6 = p6 - (hb << 8);
          if (l6 < -1) l6 = -1;
          if (l6 > 256) l6 = 256;
          base[6] = hash3((uint32_t)k, (uint32_t)(l6 + 1) | ((uint32_t)act << 9), 56);
          if (fw && fn) e16 = hb;
          else e16 = (p6 >> 8) == hb ? (p6 & 255) : (p6 >> 8) > hb ? 255 : 0;
          e16b = fw + 2 * fn;
        }
      }
    } else {
      W = xx >= bpp ? row[xx - bpp] : 0;
      N = hasPrior ? prior[xx] : W;
      NW = (hasPrior && xx >= bpp) ? prior[xx - bpp] : N;
      NE = (hasPrior && xx + bpp < rb) ? prior[xx + bpp] : N;
      grad = clamp255(W + N - NW);
      {
        int d = abs_i(W - NW) + abs_i(N - NW) + abs_i(N - NE);
        act = d == 0 ? 0 : d < 4 ? 1 : d < 8 ? 2 : d < 16 ? 3 : d < 32 ? 4 : d < 64 ? 5 : d < 128 ? 6 : 7;
      }
      avg = (W + N + 1) >> 1;
      int dW = 0, dN = 0, res2 = 0;
      if (k > 1) {
        /* the channel two before (R for B): its residual over its gradient */
        intptr_t i = xx - 2;
        int j = i >= bpp ? row[i - bpp] : 0;
        int nd = hasPrior ? prior[i] : j;
        int b = (hasPrior && i >= bpp) ? prior[i - bpp] : nd;
        res2 = row[i] - clamp255(j + nd - b);
      }
      if (k > 0) {
        intptr_t i = xx - 1;
        int j, nd, b;
        res = row[i];
        j = i >= bpp ? row[i - bpp] : 0;
        nd = hasPrior ? prior[i] : j;
        b = (hasPrior && i >= bpp) ? prior[i - bpp] : nd;
        dW = res - j;             /* the previous channel's change from W */
        dN = res - nd;            /* and from N */
        res -= clamp255(j + nd - b);
      } else res = 0;
      base[0] = hash3((uint32_t)k, (uint32_t)W, 1);
      base[1] = hash3((uint32_t)k, (uint32_t)N, 2);
      base[2] = hash3((uint32_t)k, (uint32_t)clamp255(N + dN), 3);
      base[3] = hash3((uint32_t)k, (uint32_t)avg + ((uint32_t)clamp255(NE) << 8), 4);
      base[4] = hash3((uint32_t)k, (uint32_t)clamp255(W + dW), 5);
      {
        int NN = (hasPrior && a->prior2) ? a->prior2[xx] : N;
        int WW = xx >= 2 * bpp ? row[xx - 2 * bpp] : W;
        base[5] = hash3((uint32_t)k, (uint32_t)clamp255(grad + (k > 1 ? (res + res2) / 2 : res)) | ((uint32_t)(res2 + 256) << 8), 7);
        base[6] = hash3((uint32_t)k, (uint32_t)clamp255(2 * N - NN) | ((uint32_t)clamp255(2 * W - WW) << 8), 8);
      }
      if (a->expect8) {
        /* samples of 8 bits or fewer (version 7): two expected bytes, as the
           match model's: the gradient corrected by the channels before's
           residuals, and N corrected by the channel before's change from
           its own N; their counters by the activity */
        e16 = clamp255(grad + (k > 1 ? (res + res2) / 2 : res)); e16b = 8 + act;
        e2 = clamp255(N + dN); e2b = 16 + act;
      }
      if (a->sample16 == 1) {
        /* 16-bit samples: predicted as 16-bit values. The high byte by the
           prediction's top bits; the low one by what the prediction leaves
           once the high byte is known */
        intptr_t s0 = xx - (k & 1);              /* the sample's high byte */
        int w16, n16, nw16, g16, a16;
        w16 = s0 >= bpp ? (row[s0 - bpp] << 8) | row[s0 - bpp + 1] : 0;
        n16 = hasPrior ? (prior[s0] << 8) | prior[s0 + 1] : w16;
        nw16 = (hasPrior && s0 >= bpp) ? (prior[s0 - bpp] << 8) | prior[s0 - bpp + 1] : n16;
        g16 = w16 + n16 - nw16;
        if (g16 < 0) g16 = 0;
        if (g16 > 65535) g16 = 65535;
        a16 = (w16 + n16 + 1) >> 1;
        if ((k & 1) == 0) {
          base[5] = hash3((uint32_t)k, (uint32_t)(g16 >> 4), 11);
          base[6] = hash3((uint32_t)k, (uint32_t)(a16 >> 4), 12);
        } else {
          int hi = row[s0] << 8, lg = g16 - hi, la = a16 - hi;
          if (lg < -1) lg = -1;
          if (lg > 256) lg = 256;
          if (la < -1) la = -1;
          if (la > 256) la = 256;
          base[5] = hash3((uint32_t)k, (uint32_t)(lg + 1), 13);
          base[6] = hash3((uint32_t)k, (uint32_t)(la + 1) | ((uint32_t)(lg + 1) << 9), 14);
        }
      }
      if (a->sample16 >= 2) {
        /* 16-bit samples (version 7): the contexts on whole samples, a
           channel two bytes back. The high byte by the predictions' high
           bytes; the low one by what they leave once the high byte is known,
           beside the byte contexts above, which see a low byte that follows
           its high one (a sample of 8 bits times 257). And a byte expected,
           as the match model's: the high byte of the gradient with the
           channel before's residual; the low byte the high one where W and N
           repeat it, else what the gradient leaves */
        const int lo = k & 1, c = k >> 1;
        const intptr_t s0 = xx - lo;
        int w16 = s0 >= bpp ? V16(row, s0 - bpp) : 0;
        int n16 = hasPrior ? V16(prior, s0) : w16;
        int nw16 = (hasPrior && s0 >= bpp) ? V16(prior, s0 - bpp) : n16;
        int ne16 = (hasPrior && s0 + bpp < rb) ? V16(prior, s0 + bpp) : n16;
        int nn16 = (hasPrior && a->prior2) ? V16(a->prior2, s0) : n16;
        int ww16 = s0 >= 2 * bpp ? V16(row, s0 - 2 * bpp) : w16;
        int g16 = clamp16(w16 + n16 - nw16);
        int d = abs_i(w16 - nw16) + abs_i(n16 - nw16) + abs_i(n16 - ne16);
        int r1 = 0, dw1 = 0, dn1 = 0, P[8];
        act = d == 0 ? 0 : d < 16 ? 1 : d < 64 ? 2 : d < 256 ? 3 : d < 1024 ? 4 : d < 4096 ? 5 : d < 16384 ? 6 : 7;
        if (c > 0) {
          /* the channel before: its change from W and N, its residual */
          intptr_t i = s0 - 2;
          int v = V16(row, i);
          int j = i >= bpp ? V16(row, i - bpp) : 0;
          int nd = hasPrior ? V16(prior, i) : j;
          int b = (hasPrior && i >= bpp) ? V16(prior, i - bpp) : nd;
          r1 = v - clamp16(j + nd - b); dw1 = v - j; dn1 = v - nd;
          if (a->sample16 == 3 && c == 2) {
            /* version 8: blue by green and red, the residual 2 to 1 */
            i = s0 - 4;
            v = V16(row, i);
            j = i >= bpp ? V16(row, i - bpp) : 0;
            nd = hasPrior ? V16(prior, i) : j;
            b = (hasPrior && i >= bpp) ? V16(prior, i - bpp) : nd;
            r1 = (2 * r1 + (v - clamp16(j + nd - b))) / 3;
            dw1 = (dw1 + (v - j)) / 2; dn1 = (dn1 + (v - nd)) / 2;
          }
        }
        P[0] = w16; P[1] = n16; P[2] = clamp16(n16 + dn1); P[3] = (w16 + n16 + 1) >> 1;
        P[4] = clamp16(w16 + dw1); P[5] = clamp16(g16 + r1); P[6] = clamp16(2 * n16 - nn16);
        P[7] = (w16 + ne16 + 1) >> 1;
        if (!lo) {
          const uint32_t cl = c > 0 ? (r1 < -255 ? 0 : r1 > 255 ? 2 : 1) : 3;
          base[0] = hash3((uint32_t)k, (uint32_t)P[0] >> 8, 21);
          base[1] = hash3((uint32_t)k, (uint32_t)P[1] >> 8, 22);
          base[2] = hash3((uint32_t)k, (uint32_t)P[2] >> 8, 23);
          base[3] = hash3((uint32_t)k, ((uint32_t)P[3] >> 8) | ((uint32_t)(ne16 >> 8) << 12), 24);
          base[4] = hash3((uint32_t)k, (uint32_t)P[4] >> 8, 25);
          base[5] = hash3((uint32_t)k, ((uint32_t)P[5] >> 8) | (cl << 12), 26);
          base[6] = hash3((uint32_t)k, ((uint32_t)P[6] >> 8) | ((uint32_t)clamp16(2 * w16 - ww16) >> 8 << 12), 27);
          e16 = P[5] >> 8;
          e16b = 4 + (act > 3 ? 3 : act);
        } else {
          const int hb = row[s0], fw = s0 >= bpp && row[s0 - bpp] == row[s0 - bpp + 1],
                    fn = hasPrior && prior[s0] == prior[s0 + 1];
          int L[8];
          for (int i = 0; i < 8; i++) {
            L[i] = P[i] - (hb << 8);
            if (L[i] < -1) L[i] = -1;
            if (L[i] > 256) L[i] = 256;
            L[i]++;
          }
          /* base[0], [1], [2] and [4]: the byte contexts */
          base[3] = hash3((uint32_t)k, (uint32_t)L[3] | ((uint32_t)act << 9), 34);
          base[5] = hash3((uint32_t)k, (uint32_t)L[5] | ((uint32_t)act << 9), 36);
          base[6] = hash3((uint32_t)k, (uint32_t)L[6] | ((uint32_t)L[7] << 9), 37);
          if (fw && fn) e16 = hb;
          else e16 = (g16 >> 8) == hb ? (g16 & 255) : (g16 >> 8) > hb ? 255 : 0;
          e16b = fw + 2 * fn;
        }
      }
      {
        /* the whole pixel above (up to 4 bytes), with the bytes of this
           pixel coded so far */
        uint32_t np = 0, cur = 0;
        intptr_t p0 = xx - k, nb = bpp < 4 ? bpp : 4;
        for (intptr_t i = 0; i < nb; i++) np = (np << 8) | (hasPrior ? prior[p0 + i] : 0);
        for (intptr_t i = 0; i < k; i++) cur = (cur << 8) | row[p0 + i];
        base[7] = hash3((uint32_t)k * 0x1000193u ^ cur, np, 10);
      }
    }

    int value = enc ? row[xx] : 0;
    uint32_t partial = 1;
    const intptr_t bpos = a->rowPos + xx;
    intptr_t mptr = *a->mptr, mlen = *a->mlen;
    int expected = mlen > 0 ? a->data[mptr] : 0;
    int mbucket = mlen > 15 ? 15 : (int)mlen;
    for (int i = 0; i < NCTX; i++) bkt[i] = ((bucket_hash(base[i], 0) >> bshift) & bmask) << 4;
    for (int j = 7; j >= 0; j--) {
      int node, dot, dot2, p, bit, err;
      int32_t *w, *w2;
      if (j == 3)
        for (int i = 0; i < NCTX; i++) bkt[i] = ((bucket_hash(base[i], partial) >> bshift) & bmask) << 4;
      if (j >= 4) node = (int)partial;
      else node = (1 << (3 - j)) | (int)(partial & ((1u << (3 - j)) - 1));
      w = a->w + ((k & 15) * 8 + j) * NINP;
      w2 = a->w + (128 + act * 8 + j) * NINP;
      for (int i = 0; i < NCTX; i++) {
        idx[i] = bkt[i] + (uint32_t)node;
        st[i] = stretch[(t[i][idx[i]].q ^ 0x8000) >> 4];
      }
      /* the match: while the bits so far agree with the byte it expects, its
         next bit, as sure as matches of its length have been */
      int mexp = -1;
      if (mlen > 0 && ((uint32_t)(expected | 256) >> (j + 1)) == partial) {
        mexp = (expected >> j) & 1;
        int sp = stretch[(a->mm[mbucket * 2 + mexp].q ^ 0x8000) >> 4];
        st[NCTX] = mexp ? sp : -sp;
      } else st[NCTX] = 0;
      st[NCTX + 1] = 256;
      /* the expected bytes (version 7), while the bits so far agree */
      int eexp = -1, eexp2 = -1;
      if (e2 >= 0 && ((uint32_t)(e2 | 256) >> (j + 1)) == partial) {
        eexp2 = (e2 >> j) & 1;
        int sp = stretch[(a->e16c[e2b * 2 + eexp2].q ^ 0x8000) >> 4];
        st[NCTX + 3] = eexp2 ? sp : -sp;
      } else st[NCTX + 3] = 0;
      if (e16 >= 0 && ((uint32_t)(e16 | 256) >> (j + 1)) == partial) {
        eexp = (e16 >> j) & 1;
        int sp = stretch[(a->e16c[e16b * 2 + eexp].q ^ 0x8000) >> 4];
        st[NCTX + 2] = eexp ? sp : -sp;
      } else st[NCTX + 2] = 0;
      {
        /* two weight sets, by channel and by the area's activity, averaged */
        v4 s1 = {0, 0, 0, 0}, s2 = {0, 0, 0, 0}, sv, wv, pr;
        for (int v = 0; v < NV; v++) {
          LOAD4(sv, st + 4 * v);
          LOAD4(wv, w + 4 * v); pr = wv * sv; s1 += DIV_POW2(pr, 13);
          LOAD4(wv, w2 + 4 * v); pr = wv * sv; s2 += DIV_POW2(pr, 13);
        }
        dot = HSUM4(s1);
        dot2 = HSUM4(s2);
      }
      dot = (dot + dot2) / 16;
      if (dot > smax) dot = smax;
      if (dot < -smax - 1) dot = -smax - 1;
      p = a->squash[dot + 2048];
      if (p < 1) p = 1;
      if (p > 65535) p = 65535;
      /* the APM: the mixer's output refined by the channel and the bits of
         the byte so far, interpolated between 33 points of its stretch */
      int sidx = dot + 2048, lo = sidx >> 7, wt = sidx & 127;
      uint16_t *ap = a->apm + (((k & 15) * 256 + partial) * 33);
      int pa = (ap[lo] * (128 - wt) + ap[lo + 1] * wt) >> 7;
      int pm = p;
      p = (p + 3 * pa) >> 2;
      if (p < 1) p = 1;
      if (p > 65535) p = 65535;
      {
        uint32_t xm = x1 + (uint32_t)(((uint64_t)(x2 - x1) * (uint32_t)p) >> 16);
        if (enc) {
          bit = (value >> j) & 1;
          if (bit) x2 = xm; else x1 = xm + 1;
          while (((x1 ^ x2) & 0xFF000000u) == 0) {
            buf[pos++] = (uint8_t)(x2 >> 24);
            x1 <<= 8;
            x2 = (x2 << 8) | 255;
          }
        } else {
          if (x <= xm) { bit = 1; x2 = xm; } else { bit = 0; x1 = xm + 1; }
          while (((x1 ^ x2) & 0xFF000000u) == 0) {
            uint8_t b = (pos >= 0 && pos < len) ? buf[pos] : 0;
            pos++;
            x1 <<= 8;
            x2 = (x2 << 8) | 255;
            x = (x << 8) | b;
          }
        }
      }
      {
        int ai = lo + (wt >> 6), g = bit ? 65535 : 0;
        ap[ai] = (uint16_t)(ap[ai] + (g - ap[ai]) / 64);
      }
      err = ((bit << 16) - pm) / 16;
      {
        const v4 er = {err * rate, err * rate, err * rate, err * rate};
        const v4 hi = {wMax, wMax, wMax, wMax}, lo = -hi;
        for (int v = 0; v < NV; v++) {
          v4 d, x, m;
          LOAD4(d, st + 4 * v); d = d * er; d = DIV_POW2(d, 16);
          LOAD4(x, w + 4 * v); x += d;
          m = x > hi; x = (x & ~m) | (hi & m);
          m = x < lo; x = (x & ~m) | (lo & m);
          STORE4(w + 4 * v, x);
          LOAD4(x, w2 + 4 * v); x += d;
          m = x > hi; x = (x & ~m) | (hi & m);
          m = x < lo; x = (x & ~m) | (lo & m);
          STORE4(w2 + 4 * v, x);
        }
      }
      for (int i = 0; i < NCTX; i++) {
        ctr_t *c = &t[i][idx[i]];
        ctr_update(c, bit ? 65535 : 1, recip, nmax);
      }
      if (mexp >= 0) {
        /* the counter learns whether the match was right */
        ctr_t *c = &a->mm[mbucket * 2 + mexp];
        ctr_update(c, (bit == mexp) ? 65535 : 1, recip, nmax);
      }
      if (eexp >= 0) ctr_update(&a->e16c[e16b * 2 + eexp], (bit == eexp) ? 65535 : 1, recip, nmax);
      if (eexp2 >= 0) ctr_update(&a->e16c[e2b * 2 + eexp2], (bit == eexp2) ? 65535 : 1, recip, nmax);
      partial = partial * 2 + (uint32_t)bit;
    }
    if (!enc) row[xx] = (uint8_t)(partial & 0xFF);
    if (a->cv) a->cv[cself + k] = (uint8_t)(partial & 0xFF);
    {
      /* the match goes on or ends; then the last MINLEN bytes' hash, where
         they were last, and a new match from there when there is none */
      const int byte = (int)(partial & 0xFF);
      if (mlen > 0 && a->data[mptr] == byte) { mlen++; mptr++; } else mlen = 0;
      if (bpos + 1 - a->bandStart >= MINLEN) {
        uint32_t h = 0;
        for (int i = 1; i <= MINLEN; i++) h = (h + a->data[bpos + 1 - i] + 1) * 2654435761u;
        h >>= (32 - a->mbits);
        if (mlen == 0) {
          intptr_t cand = a->mtab[h];
          if (cand > 0) {
            intptr_t l = 0;
            while (l < 32 && cand - 1 - l >= a->bandStart && a->data[cand - 1 - l] == a->data[bpos - l]) l++;
            if (l >= MINLEN) { mlen = l; mptr = cand; }
          }
        }
        a->mtab[h] = (uint32_t)(bpos + 1);
      }
      if (mlen > 65535) mlen = 65535;
      *a->mptr = mptr; *a->mlen = mlen;
    }
  }
  *a->x1 = x1; *a->x2 = x2;
  if (!enc) *a->x = x;
  *a->pos = pos;
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
static void row_base(rowargs_t *a) { row_k(a); }
__attribute__((target("sse4.1"))) static void row_sse41(rowargs_t *a) { row_k(a); }
/* -1 not yet asked; then whether row_sse41 runs (cpuid's leaf 1, ecx bit
   19), unless ppam_set_simd(0) said not (PPA_NOSSE41=1: the tests run
   both). Set the same by any thread: no lock needed. */
static volatile int use_sse41 = -1;
static int cpu_sse41(void) {
  unsigned ea, eb, ec, ed;
  if (!__get_cpuid(1, &ea, &eb, &ec, &ed)) return 0;
  return (ec >> 19) & 1;
}
void ppam_row(rowargs_t *a) {
  int u = use_sse41;
  if (u < 0) { u = cpu_sse41(); use_sse41 = u; }
  if (u) row_sse41(a); else row_base(a);
}
void ppam_set_simd(intptr_t allow) { use_sse41 = allow ? cpu_sse41() : 0; }
const char *ppam_simd(void) {
  if (use_sse41 < 0) use_sse41 = cpu_sse41();
  return use_sse41 ? "sse4.1" : "";
}
#else
void ppam_row(rowargs_t *a) { row_k(a); }
void ppam_set_simd(intptr_t allow) { (void)allow; }
const char *ppam_simd(void) { return ""; }
#endif

/* ---- ppamodel's byte model (TByteModel, CodeBytes), bit for bit what its
   Pascal reference does: the bytes kept as bytes (the structure, the
   streams that are not images, the static model's tables). Four hashed
   orders (0 to 3 bytes before) and a bias, mixed by the bit's position. */
typedef struct { uint16_t p; uint8_t n, pad; } abit_t;   /* ppaarith.TAdaptiveBit, p as p xor 0x8000 */

/* ppamodel.TBytesArgs */
typedef struct {
  abit_t *t[4];            /* TByteModel.t: 2^18 counters each */
  int32_t *w;              /* TByteModel.w: [8][5] */
  uint32_t *hist;          /* TByteModel.hist */
  uint8_t *data; intptr_t n;   /* the bytes: read when encoding, written when decoding */
  const int32_t *recip; const int16_t *stretch; const uint16_t *squash;
  uint32_t *x1, *x2, *x;   /* the coder's state (x: the decoder's only) */
  uint8_t *buf;            /* the encoder's output (room enough: the caller sees to it), or the decoder's input */
  intptr_t *pos;           /* where in buf */
  intptr_t len;            /* the decoder's input length */
  intptr_t encoding;
} bytesargs_t;

#define BT_BITS 18
#define BT_LIMIT 127
#define BT_WMAX (1 << 19)

static inline uint32_t byte_slot(int order, uint32_t hist, uint32_t partial) {
  uint32_t h = order == 0 ? 0 : order == 1 ? hist & 0xFF : order == 2 ? hist & 0xFFFF : hist & 0xFFFFFF;
  h = (h + ((uint32_t)order << 24)) * 2654435761u;
  return ((h >> (32 - BT_BITS)) ^ ((partial * 2246822519u) >> (32 - BT_BITS))) & ((1u << BT_BITS) - 1);
}

static inline __attribute__((always_inline)) void bytes_k(bytesargs_t *a, const int enc) {
  int32_t *const w = a->w;
  const int16_t *const st_tab = a->stretch;
  const uint16_t *const sq = a->squash;
  const int32_t *const recip = a->recip;
  uint32_t hist = *a->hist, x1 = *a->x1, x2 = *a->x2, x = enc ? 0 : *a->x;
  uint8_t *const buf = a->buf;
  intptr_t pos = *a->pos;
  const intptr_t len = a->len;
  for (intptr_t q = 0; q < a->n; q++) {
    const int value = enc ? a->data[q] : 0;
    uint32_t partial = 1;
    for (int j = 7; j >= 0; j--) {
      abit_t *c[4];
      int st[4], dot = 0;
      int32_t *const wj = w + j * 5;
      for (int i = 0; i < 4; i++) {
        c[i] = &a->t[i][byte_slot(i, hist, partial)];
        st[i] = st_tab[(c[i]->p ^ 0x8000) >> 4];
        dot += (wj[i] * st[i]) / 8192;
      }
      dot += (wj[4] * 256) / 8192;
      int d8 = dot / 8;
      d8 = d8 > 2047 ? 2047 : d8 < -2048 ? -2048 : d8;
      const int p = sq[d8 + 2048];
      const int pc = p < 1 ? 1 : p > 65535 ? 65535 : p;
      const uint32_t xm = x1 + (uint32_t)(((uint64_t)(x2 - x1) * (uint32_t)pc) >> 16);
      int bit;
      if (enc) {
        bit = (value >> j) & 1;
        if (bit) x2 = xm; else x1 = xm + 1;
        while (((x1 ^ x2) & 0xFF000000u) == 0) {
          buf[pos++] = (uint8_t)(x2 >> 24); x1 <<= 8; x2 = (x2 << 8) | 255;
        }
      } else {
        if (x <= xm) { bit = 1; x2 = xm; } else { bit = 0; x1 = xm + 1; }
        while (((x1 ^ x2) & 0xFF000000u) == 0) {
          const uint8_t b = (pos >= 0 && pos < len) ? buf[pos] : 0;
          pos++; x1 <<= 8; x2 = (x2 << 8) | 255; x = (x << 8) | b;
        }
      }
      const int err = ((bit << 16) - p) / 16;
      for (int i = 0; i < 4; i++) {
        int v = wj[i] + (st[i] * err * 12) / 65536;
        wj[i] = v > BT_WMAX ? BT_WMAX : v < -BT_WMAX ? -BT_WMAX : v;
      }
      {
        int v = wj[4] + (256 * err * 12) / 65536;
        wj[4] = v > BT_WMAX ? BT_WMAX : v < -BT_WMAX ? -BT_WMAX : v;
      }
      for (int i = 0; i < 4; i++) {
        /* TAdaptiveBit.Update on p xor 0x8000: toward the target by
           recip[n] / 65536 of the way, truncated toward zero */
        const int pp = c[i]->p ^ 0x8000;
        const int64_t prod = (int64_t)((bit ? 65535 : 1) - pp) * recip[c[i]->n];
        const int64_t dq = (prod + ((prod >> 63) & 0xFFFF)) >> 16;
        c[i]->p = (uint16_t)((pp + (int)dq) ^ 0x8000);
        if (c[i]->n < BT_LIMIT) c[i]->n++;
      }
      partial = partial * 2 + (uint32_t)bit;
    }
    const int v = (int)(partial & 0xFF);
    if (!enc) a->data[q] = (uint8_t)v;
    hist = ((hist << 8) | (uint32_t)v) & 0xFFFFFF;
  }
  *a->hist = hist; *a->x1 = x1; *a->x2 = x2;
  if (!enc) *a->x = x;
  *a->pos = pos;
}

void ppam_bytes(bytesargs_t *a) {
  if (a->encoding) bytes_k(a, 1); else bytes_k(a, 0);
}
