/* tovyCT decode kernels.
 *
 * Hot loops of the decoder, in C so the compiler can keep them tight and so
 * assembly can be dropped in where it pays. The inverse BWT is the important
 * one: it is a dependent chain of random reads, one memory latency per byte, so
 * the encoder stores the row of the LF chain at every chunk boundary and this
 * walks several independent chunks at once. Eight chains give the out-of-order
 * engine eight loads in flight where the straightforward walk has one.
 *
 * The LF table is the caller's: it is the one large buffer of the decode path
 * (4 bytes per BWT byte), and the caller decides how long to keep it (behind a
 * guard page) instead of the kernel asking the allocator for it every time.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define BWT_CHAINS 8

/* The plain walk: one dependent chain, one byte per step. */
static void walk_plain(const uint8_t *bp, const uint32_t *lf, int32_t n,
                       uint8_t *out)
{
    int32_t i, row = 0;
    for (i = n - 1; i >= 0; i--)
    {
        out[i] = bp[row];
        row = (int32_t)lf[row];
    }
}

/* The walk over a packed table: lf[i] carries the row in the low 24 bits and
 * the BWT byte in the top 8, so a step is one load and the BWT itself is never
 * read again. Chunks are walked in groups, so the chains interleave and the
 * loads overlap. */
static void walk_packed(const uint32_t *lf, int32_t n, const int32_t *samples,
                        int32_t nsamples, int32_t rate, uint8_t *out)
{
    int32_t i, c, j = 0;

    if (!samples || nsamples <= 0 || rate <= 0)
    {
        /* No sample rows: the plain walk, from the packed table. */
        int32_t row = 0;
        for (i = n - 1; i >= 0; i--)
        {
            uint32_t v = lf[row];
            out[i] = (uint8_t)(v >> 24);
            row = (int32_t)(v & 0xFFFFFFu);
        }
        return;
    }

    while (j < nsamples)
    {
        uint32_t rows[BWT_CHAINS];
        int32_t ends[BWT_CHAINS], starts[BWT_CHAINS], lens[BWT_CHAINS];
        int32_t maxlen = 0, ngroup;

        ngroup = nsamples - j;
        if (ngroup > BWT_CHAINS)
            ngroup = BWT_CHAINS;

        for (c = 0; c < ngroup; c++)
        {
            int32_t chunk = j + c;
            int32_t e = (int32_t)(((int64_t)(chunk + 1) * rate) - 1);
            if (e > n - 1)
                e = n - 1;
            rows[c] = (uint32_t)samples[chunk];
            if ((int32_t)rows[c] > n || (int32_t)rows[c] < 0)
                rows[c] = 0;
            ends[c] = e;
            starts[c] = chunk * rate;
            lens[c] = e - starts[c] + 1;
            if (lens[c] > maxlen)
                maxlen = lens[c];
        }

        for (i = 0; i < maxlen; i++)
        {
            for (c = 0; c < ngroup; c++)
            {
                if (i < lens[c])
                {
                    int32_t pos = ends[c] - i;
                    uint32_t v = lf[rows[c]];
                    out[pos] = (uint8_t)(v >> 24);
                    rows[c] = v & 0xFFFFFFu;
                }
            }
        }

        j += ngroup;
    }
}

/* The walk over the two arrays, for blocks of 2^24 bytes or more: the byte
 * comes from the BWT and the next row from the table, so a step is two loads.
 * Same grouping as walk_packed. */
static void walk_unpacked(const uint8_t *bp, const uint32_t *lf, int32_t n,
                          const int32_t *samples, int32_t nsamples, int32_t rate,
                          uint8_t *out)
{
    int32_t i, c, j = 0;

    while (j < nsamples)
    {
        uint32_t rows[BWT_CHAINS];
        int32_t ends[BWT_CHAINS], starts[BWT_CHAINS], lens[BWT_CHAINS];
        int32_t maxlen = 0, ngroup;

        ngroup = nsamples - j;
        if (ngroup > BWT_CHAINS)
            ngroup = BWT_CHAINS;

        for (c = 0; c < ngroup; c++)
        {
            int32_t chunk = j + c;
            int32_t e = (int32_t)(((int64_t)(chunk + 1) * rate) - 1);
            if (e > n - 1)
                e = n - 1;
            rows[c] = (uint32_t)samples[chunk];
            if ((int32_t)rows[c] > n || (int32_t)rows[c] < 0)
                rows[c] = 0;
            ends[c] = e;
            starts[c] = chunk * rate;
            lens[c] = e - starts[c] + 1;
            if (lens[c] > maxlen)
                maxlen = lens[c];
        }

        for (i = 0; i < maxlen; i++)
        {
            for (c = 0; c < ngroup; c++)
            {
                if (i < lens[c])
                {
                    int32_t pos = ends[c] - i;
                    out[pos] = bp[rows[c]];
                    rows[c] = lf[rows[c]];
                }
            }
        }

        j += ngroup;
    }
}

/* Fills lf[0..n] for the sentinel-extended BWT, reading the transform as it
 * is stored (no sentinel): position i of the input is position i (i < primary)
 * or i + 1 of the extended array, and position primary is the sentinel, which
 * sorts first. The two halves are separate loops so both stay simple. */
static void build_lf(const uint8_t *bwt, int32_t n, int32_t primary, uint32_t *lf)
{
    uint32_t cnt[257], start[257], rank[257];
    int32_t i, s;

    for (i = 0; i < 257; i++)
        cnt[i] = 0;
    cnt[0] = 1;                             /* the sentinel */
    for (i = 0; i < n; i++)
        cnt[bwt[i] + 1]++;

    start[0] = 0;
    for (i = 1; i < 257; i++)
        start[i] = start[i - 1] + cnt[i - 1];

    for (i = 0; i < 257; i++)
        rank[i] = 0;
    for (i = 0; i < primary; i++)
    {
        s = (int32_t)bwt[i] + 1;
        lf[i] = start[s] + rank[s];
        rank[s]++;
    }
    lf[primary] = start[0] + rank[0];
    for (i = primary; i < n; i++)
    {
        s = (int32_t)bwt[i] + 1;
        lf[i + 1] = start[s] + rank[s];
        rank[s]++;
    }
}

/* Same, for the sentinel-extended copy itself: bp[0..n], bp[primary] is the
 * sentinel. */
static void build_lf_ext(const uint8_t *bp, int32_t n, int32_t primary, uint32_t *lf)
{
    uint32_t cnt[257], start[257], rank[257];
    int32_t i, s;

    for (i = 0; i < 257; i++)
        cnt[i] = 0;
    cnt[0] = 1;
    for (i = 0; i <= n; i++)
        if (i != primary)
            cnt[bp[i] + 1]++;

    start[0] = 0;
    for (i = 1; i < 257; i++)
        start[i] = start[i - 1] + cnt[i - 1];

    for (i = 0; i < 257; i++)
        rank[i] = 0;
    for (i = 0; i <= n; i++)
    {
        s = (i == primary) ? 0 : (int32_t)bp[i] + 1;
        lf[i] = start[s] + rank[s];
        rank[s]++;
    }
}

/* Packs the BWT byte into the top bits of the LF entry: positions are below
 * 2^24 for every block this codec allows, so the walk needs one load per step
 * instead of two. The sentinel entry keeps a zero byte. */
static void pack_lf(const uint8_t *bwt, int32_t n, int32_t primary, uint32_t *lf)
{
    int32_t i;

    for (i = 0; i < primary; i++)
        lf[i] |= ((uint32_t)bwt[i]) << 24;
    for (i = primary; i < n; i++)
        lf[i + 1] |= ((uint32_t)bwt[i]) << 24;
}

/* Inverse BWT.
 *
 * bwt[0..n-1] is the transform with the sentinel row removed, primary is where
 * it was. samples[j] is the LF chain row of output position end(j), where
 * end(j) = min((j+1)*rate, n) - 1: the encoder computes it from the inverse
 * suffix array, so the decoder never has to walk to find a starting point.
 * lf is the caller's table of n + 1 entries; nothing is written when it is
 * NULL.
 */
void tvct_bwt_inverse(const uint8_t *bwt, int32_t n, int32_t primary,
                      const int32_t *samples, int32_t nsamples, int32_t rate,
                      uint32_t *lf, uint8_t *out)
{
    uint8_t *bp;

    if (n <= 0 || !lf)
        return;
    if (primary < 0 || primary > n)
        primary = 0;

    if (n < (1 << 24))
    {
        build_lf(bwt, n, primary, lf);
        pack_lf(bwt, n, primary, lf);
        walk_packed(lf, n, samples, nsamples, rate, out);
        return;
    }

    /* 2^24 bytes or more: the byte cannot ride in the table, so the walk reads
     * a sentinel-extended copy of the BWT. */
    bp = (uint8_t *)malloc((size_t)n + 1);
    if (!bp)
        return;
    memcpy(bp, bwt, (size_t)primary);
    bp[primary] = 0;
    memcpy(bp + primary + 1, bwt + primary, (size_t)(n - primary));
    build_lf_ext(bp, n, primary, lf);
    if (samples && nsamples > 0 && rate > 0)
        walk_unpacked(bp, lf, n, samples, nsamples, rate, out);
    else
        walk_plain(bp, lf, n, out);
    free(bp);
}

/* Inverse BWT whose output overwrites its input.
 *
 * Below 2^24 bytes the walk reads only the packed table, which carries the BWT
 * byte in the top byte of every entry, so the input is dead once the table is
 * built: the caller passes one buffer as both the BWT and the output and saves
 * a separate output buffer. Above that size the walk still reads the BWT bytes,
 * so it runs from tvct_bwt_inverse's internal copy while the output overwrites
 * the caller's buffer.
 */
void tvct_bwt_inverse_inplace(uint8_t *buf, int32_t n, int32_t primary,
                              const int32_t *samples, int32_t nsamples, int32_t rate,
                              uint32_t *lf)
{
    if (n <= 0 || !lf)
        return;
    if (n >= (1 << 24))
    {
        tvct_bwt_inverse(buf, n, primary, samples, nsamples, rate, lf, buf);
        return;
    }
    if (primary < 0 || primary > n)
        primary = 0;
    build_lf(buf, n, primary, lf);
    pack_lf(buf, n, primary, lf);
    walk_packed(lf, n, samples, nsamples, rate, buf);
}
