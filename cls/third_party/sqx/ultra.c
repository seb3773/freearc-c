/* ultra.c — SQX 2.0 Method 7 ("Ultra") decompression engine
 * LZ77 + Carryless Range Coder + Fenwick Tree Probability Models
 * Pure C99, freestanding, zero external dependencies.
 */
#include "ultra.h"
#include "bitw.h"
#include <stdlib.h>
#include <string.h>

#define TOTAL_MODEL_DWORDS 283216u

static const uint32_t ULTRA_DIST_BASE[50] = {
    0, 1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768,
    1024, 1536, 2048, 3072, 4096, 6144, 8192, 12288, 16384, 24576, 32768, 49152,
    65536, 98304, 131072, 196608, 262144, 393216, 524288, 786432, 1048576, 1572864,
    2097152, 3145728, 4194304, 6291456, 8388608, 12582912, 16777216, 25165824
};

static const uint8_t ULTRA_DIST_EXTRA[50] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8,
    9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15, 16, 16,
    17, 17, 18, 18, 19, 19, 20, 20, 21, 21, 22, 22, 23, 23
};

static const uint32_t ULTRA_LEN_BASE[9] = { 2, 3, 4, 6, 10, 18, 34, 66, 130 };
static const uint8_t ULTRA_LEN_NSYM[9]  = { 0, 0, 2, 4, 8, 16, 32, 64, 128 };
static const uint8_t ULTRA_LEN_INCR[9]  = { 0, 0, 1, 1, 2,  2,  2,  4,   4 };

/* --- Range Coder Core --- */

static void rc_start(sqx_ultra_rc *rc, sqx_bits *b)
{
    rc->low = 0;
    rc->range = 0xFFFFFFFFu;
    rc->code = 0;
    for (int i = 0; i < 4; i++) {
        rc->code = (rc->code << 8) | sqx_bits_get(b, 8);
    }
}

static inline void rc_normalize(sqx_ultra_rc *rc, sqx_bits *b)
{
    while ((rc->low ^ (rc->low + rc->range)) < SQX_ULTRA_RC_TOP ||
           (rc->range < SQX_ULTRA_RC_BOT &&
            ((rc->range = (0u - rc->low) & (SQX_ULTRA_RC_BOT - 1)), 1))) {
        rc->code = (rc->code << 8) | sqx_bits_get(b, 8);
        rc->range <<= 8;
        rc->low <<= 8;
    }
}

static uint32_t rc_decode_bits(sqx_ultra_rc *rc, sqx_bits *b, int nbits)
{
    uint32_t val = 0;
    for (int i = 0; i < nbits; i++) {
        rc->range >>= 1;
        uint32_t bit;
        if (rc->code - rc->low < rc->range) {
            bit = 0;
        } else {
            bit = 1;
            rc->low += rc->range;
        }
        val = (val << 1) | bit;
        rc_normalize(rc, b);
    }
    return val;
}

/* --- Bit Model --- */

static void bit_model_init(sqx_ultra_bitmodel *m, uint32_t incr, uint32_t max_freq)
{
    m->incr = incr;
    m->max_freq = max_freq;
    m->freq[0] = incr;
    m->freq[1] = incr;
    m->tot_freq = incr * 2;
}

static void bit_model_reset(sqx_ultra_bitmodel *m)
{
    m->freq[0] = m->incr;
    m->freq[1] = m->incr;
    m->tot_freq = m->incr * 2;
}

static inline int bit_model_decode(sqx_ultra_bitmodel *m, sqx_ultra_rc *rc, sqx_bits *b)
{
    uint32_t r_step = rc->range / m->tot_freq;
    rc->range = r_step;
    uint32_t count;
    if (r_step == 0)
        count = m->tot_freq;
    else
        count = (rc->code - rc->low) / r_step;

    int bit;
    if (count < m->freq[0]) {
        bit = 0;
        rc->range = r_step * m->freq[0];
        m->freq[0] += m->incr;
    } else if (count < m->tot_freq) {
        bit = 1;
        rc->low += r_step * m->freq[0];
        rc->range = r_step * m->freq[1];
        m->freq[1] += m->incr;
    } else {
        bit = 0;
    }
    rc_normalize(rc, b);

    m->tot_freq += m->incr;
    if (m->tot_freq > m->max_freq) {
        m->freq[0] -= (m->freq[0] >> 1);
        m->freq[1] -= (m->freq[1] >> 1);
        m->tot_freq = m->freq[0] + m->freq[1];
    }
    return bit;
}

/* --- Fenwick Model --- */

static void fenwick_reset(sqx_ultra_fenwick *m)
{
    m->tot_freq = m->nsym * m->incr;
    for (uint32_t i = 0; i < m->nsym; i++) {
        m->freq[i] = m->incr;
        m->tree[i] = 0;
    }
    m->tree[0] = m->incr;
    for (uint32_t i = 1; i < m->nsym; i++) {
        uint32_t idx = i;
        while (idx < m->nsym) {
            m->tree[idx] += m->incr;
            idx += idx & (-idx);
        }
    }
}

static void fenwick_init(sqx_ultra_fenwick *m, uint32_t nsym, uint32_t incr, uint32_t max_freq,
                         uint32_t *freq_buf, uint32_t *tree_buf)
{
    m->nsym = nsym;
    m->incr = incr;
    m->max_freq = max_freq;
    m->freq = freq_buf;
    m->tree = tree_buf;

    uint32_t p = 1;
    while (nsym > p) {
        p <<= 1;
    }
    p >>= 1;
    m->power_of_2 = p;

    fenwick_reset(m);
}

static uint32_t fenwick_decode(sqx_ultra_fenwick *m, sqx_ultra_rc *rc, sqx_bits *b)
{
    uint32_t r_step = rc->range / m->tot_freq;
    rc->range = r_step;
    uint32_t count;
    if (r_step == 0)
        count = m->tot_freq;
    else
        count = (rc->code - rc->low) / r_step;

    if (count >= m->tot_freq)
        return 0;

    uint32_t sym;
    uint32_t cum_freq;
    if (count < m->tree[0]) {
        sym = 0;
        cum_freq = 0;
    } else {
        uint32_t cnt = count - m->tree[0] + 1;
        uint32_t idx = 0;
        uint32_t step = m->power_of_2;
        while (step > 0) {
            uint32_t cand = idx + step;
            if (cand < m->nsym && cnt > m->tree[cand]) {
                idx = cand;
                cnt -= m->tree[cand];
            }
            step >>= 1;
        }
        sym = idx + 1;
        if (sym >= m->nsym)
            sym = m->nsym - 1;

        cum_freq = m->tree[0];
        uint32_t k = sym - 1;
        while (k > 0) {
            cum_freq += m->tree[k];
            k &= (k - 1);
        }
    }

    rc->low += r_step * cum_freq;
    rc->range = r_step * m->freq[sym];
    rc_normalize(rc, b);

    /* Update model */
    uint32_t incr = m->incr;
    m->freq[sym] += incr;
    if (sym == 0) {
        m->tree[0] += incr;
    } else {
        uint32_t idx = sym;
        while (idx < m->nsym) {
            m->tree[idx] += incr;
            idx += idx & (-idx);
        }
    }
    m->tot_freq += incr;

    if (m->tot_freq > m->max_freq) {
        for (uint32_t i = 0; i < m->nsym; i++) {
            uint32_t d = m->freq[i] >> 1;
            if (i == 0) {
                m->tree[0] -= d;
            } else {
                uint32_t idx = i;
                while (idx < m->nsym) {
                    m->tree[idx] -= d;
                    idx += idx & (-idx);
                }
            }
            m->tot_freq -= d;
            m->freq[i] -= d;
        }
    }

    return sym;
}

/* --- Byte Model --- */

static inline uint32_t byte_model_decode(sqx_ultra_bytemodel *m, sqx_ultra_rc *rc, sqx_bits *b)
{
    uint32_t hi = fenwick_decode(&m->high_model, rc, b);
    uint32_t lo = fenwick_decode(&m->low_models[hi], rc, b);
    return (hi << 4) | lo;
}

/* --- Ultra Engine Initialization --- */

void sqx_ultra_init(sqx_ultra *u)
{
    memset(u, 0, sizeof(*u));
    u->model_pool = (uint32_t *)malloc(sizeof(uint32_t) * TOTAL_MODEL_DWORDS);
    if (!u->model_pool)
        return;

    uint32_t *p = u->model_pool;

    /* Binary bit models */
    for (int i = 0; i < 64; i++)
        bit_model_init(&u->is_match[i], 8, 1023);
    for (int i = 0; i < 16; i++)
        bit_model_init(&u->is_rep[i], 8, 1023);

    /* Literal models for state 0 */
    for (int i = 0; i < 256; i++) {
        fenwick_init(&u->lit_state0[i].high_model, 16, 1, 511, p, p + 16);
        p += 32;
        for (int j = 0; j < 16; j++) {
            fenwick_init(&u->lit_state0[i].low_models[j], 16, 1, 511, p, p + 16);
            p += 32;
        }
    }

    /* Literal models for state other */
    for (int i = 0; i < 256; i++) {
        fenwick_init(&u->lit_state_other[i].high_model, 16, 2, 511, p, p + 16);
        p += 32;
        for (int j = 0; j < 16; j++) {
            fenwick_init(&u->lit_state_other[i].low_models[j], 16, 2, 511, p, p + 16);
            p += 32;
        }
    }

    /* Distance models */
    for (int i = 0; i < 4; i++) {
        fenwick_init(&u->dist_slot[i], 50, 4, 1023, p, p + 50);
        p += 100;
    }
    fenwick_init(&u->dist_low4, 16, 4, 1023, p, p + 16);
    p += 32;

    /* Length slot models */
    for (int i = 0; i < 4; i++) {
        fenwick_init(&u->len_slot[i], 9, 8, 1023, p, p + 9);
        p += 18;
    }
    for (int i = 0; i < 4; i++) {
        fenwick_init(&u->rep_len_slot[i], 9, 8, 1023, p, p + 9);
        p += 18;
    }

    /* Length sub-models */
    for (int st = 0; st < 4; st++) {
        for (int sl = 0; sl < 9; sl++) {
            uint32_t nsym = ULTRA_LEN_NSYM[sl];
            if (nsym > 0) {
                fenwick_init(&u->len_sub[st][sl], nsym, ULTRA_LEN_INCR[sl], 255, p, p + nsym);
                p += nsym * 2;
            }
        }
    }
    for (int st = 0; st < 4; st++) {
        for (int sl = 0; sl < 9; sl++) {
            uint32_t nsym = ULTRA_LEN_NSYM[sl];
            if (nsym > 0) {
                fenwick_init(&u->rep_len_sub[st][sl], nsym, ULTRA_LEN_INCR[sl], 255, p, p + nsym);
                p += nsym * 2;
            }
        }
    }

    /* Rep index models */
    for (int i = 0; i < 4; i++) {
        fenwick_init(&u->rep_index[i], 6, 4, 1023, p, p + 6);
        p += 12;
    }
}

void sqx_ultra_free(sqx_ultra *u)
{
    if (u->model_pool) {
        free(u->model_pool);
        u->model_pool = NULL;
    }
    if (u->win) {
        free(u->win);
        u->win = NULL;
    }
    if (u->out) {
        free(u->out);
        u->out = NULL;
    }
    u->initialized = 0;
}

static void ultra_reset_models(sqx_ultra *u)
{
    for (int i = 0; i < 64; i++)
        bit_model_reset(&u->is_match[i]);
    for (int i = 0; i < 16; i++)
        bit_model_reset(&u->is_rep[i]);

    for (int i = 0; i < 256; i++) {
        fenwick_reset(&u->lit_state0[i].high_model);
        for (int j = 0; j < 16; j++)
            fenwick_reset(&u->lit_state0[i].low_models[j]);
    }

    for (int i = 0; i < 256; i++) {
        fenwick_reset(&u->lit_state_other[i].high_model);
        for (int j = 0; j < 16; j++)
            fenwick_reset(&u->lit_state_other[i].low_models[j]);
    }

    for (int i = 0; i < 4; i++)
        fenwick_reset(&u->dist_slot[i]);
    fenwick_reset(&u->dist_low4);

    for (int i = 0; i < 4; i++) {
        fenwick_reset(&u->len_slot[i]);
        fenwick_reset(&u->rep_len_slot[i]);
    }

    for (int st = 0; st < 4; st++) {
        for (int sl = 2; sl < 9; sl++) {
            fenwick_reset(&u->len_sub[st][sl]);
            fenwick_reset(&u->rep_len_sub[st][sl]);
        }
    }

    for (int i = 0; i < 4; i++)
        fenwick_reset(&u->rep_index[i]);
}

static uint32_t ultra_decode_length(sqx_ultra *u, int is_rep)
{
    sqx_ultra_fenwick *slot_model = is_rep ? &u->rep_len_slot[u->state] : &u->len_slot[u->state];
    uint32_t slot = fenwick_decode(slot_model, &u->rc, &u->bits);
    if (slot >= 9)
        slot = 8;

    uint32_t sub = 0;
    if (ULTRA_LEN_NSYM[slot] > 0) {
        sqx_ultra_fenwick *sub_model = is_rep ? &u->rep_len_sub[u->state][slot] : &u->len_sub[u->state][slot];
        sub = fenwick_decode(sub_model, &u->rc, &u->bits);
    }
    uint32_t length = ULTRA_LEN_BASE[slot] + sub;
    if (length == 257) {
        length = 257 + rc_decode_bits(&u->rc, &u->bits, 14);
    }
    return length;
}

/* --- Decompression Entry Point --- */

int sqx_ultra_decode(sqx_ultra *u, const uint8_t *data, size_t dlen,
                     uint64_t orig_size, int solid, uint32_t dict_size)
{
    if (orig_size > 0xFFFFFFFFu)
        return 0;

    if (!u->model_pool) {
        sqx_ultra_init(u);
        if (!u->model_pool)
            return 0;
    }

    /* Window buffer management */
    if (dict_size == 0)
        dict_size = 4194304; /* Default 4 MB */
    /* Ensure power of 2 */
    uint32_t p2 = 32768;
    while (p2 < dict_size && p2 < 0x40000000u)
        p2 <<= 1;
    dict_size = p2;

    if (!u->win || u->win_size != dict_size) {
        if (u->win) free(u->win);
        u->win = (uint8_t *)malloc(dict_size);
        if (!u->win) return 0;
        u->win_size = dict_size;
        u->win_mask = dict_size - 1;
        u->win_pos = 0;
        memset(u->win, 0, dict_size);
        u->initialized = 0;
    }

    /* Output buffer */
    if (orig_size > u->out_cap) {
        size_t ncap = (size_t)orig_size + 1024;
        uint8_t *nout = (uint8_t *)realloc(u->out, ncap);
        if (!nout) return 0;
        u->out = nout;
        u->out_cap = ncap;
    }
    u->out_len = 0;

    if (orig_size == 0)
        return 1;

    /* Handle solid continuation */
    if (!solid || !u->initialized) {
        ultra_reset_models(u);
        u->win_pos = 0;
        memset(u->win, 0, u->win_size);
    }

    /* Reset per-stream state */
    u->state = 0;
    u->prev_state = 0;
    u->prev_byte = 0;
    u->rep[0] = u->rep[1] = u->rep[2] = u->rep[3] = 0;
    u->saved_rep_dist = 0;
    u->saved_rep_len = 0;

    sqx_bits_init(&u->bits, data, dlen);
    rc_start(&u->rc, &u->bits);

    uint64_t pos = 0;

    while (u->out_len < orig_size) {
        uint32_t pos_state = (uint32_t)(pos & 3);
        uint32_t ctx_match = (u->prev_state * 4 + u->state) * 4 + pos_state;
        int is_m = bit_model_decode(&u->is_match[ctx_match], &u->rc, &u->bits);

        if (is_m == 0) {
            /* Literal */
            sqx_ultra_bytemodel *bm = (u->state == 0) ? &u->lit_state0[u->prev_byte] : &u->lit_state_other[u->prev_byte];
            uint32_t sym = byte_model_decode(bm, &u->rc, &u->bits);

            u->win[u->win_pos] = (uint8_t)sym;
            u->win_pos = (u->win_pos + 1) & u->win_mask;
            u->out[u->out_len++] = (uint8_t)sym;

            u->prev_byte = sym;
            u->prev_state = u->state;
            u->state = 0;
            pos++;
        } else {
            /* Match or Repeat match */
            uint32_t ctx_rep = u->prev_state * 4 + u->state;
            int is_rep = bit_model_decode(&u->is_rep[ctx_rep], &u->rc, &u->bits);

            uint32_t dist, length, next_state;

            if (is_rep) {
                uint32_t rep_idx = fenwick_decode(&u->rep_index[u->state], &u->rc, &u->bits);
                if (rep_idx == 4) {
                    dist = u->rep[0] + 1;
                    length = 1;
                    next_state = 3;
                } else if (rep_idx == 5) {
                    dist = u->saved_rep_dist + 1;
                    length = u->saved_rep_len;
                    next_state = 2;
                } else {
                    if (rep_idx > 3) rep_idx = 3;
                    length = ultra_decode_length(u, 1);
                    uint32_t rep_dist = u->rep[rep_idx];
                    u->saved_rep_len = length;
                    u->saved_rep_dist = rep_dist;
                    for (uint32_t i = rep_idx; i > 0; i--) {
                        u->rep[i] = u->rep[i - 1];
                    }
                    u->rep[0] = rep_dist;
                    dist = rep_dist + 1;
                    next_state = 2;
                }
            } else {
                length = ultra_decode_length(u, 0);
                uint32_t dist_idx = (length == 2) ? 0 : (length == 3) ? 1 : (length == 4) ? 2 : 3;
                uint32_t dist_slot = fenwick_decode(&u->dist_slot[dist_idx], &u->rc, &u->bits);
                if (dist_slot >= 50) dist_slot = 49;

                uint32_t base = ULTRA_DIST_BASE[dist_slot];
                uint32_t extra = ULTRA_DIST_EXTRA[dist_slot];
                if (extra == 0) {
                    dist = base;
                } else if (extra < 4) {
                    dist = base + rc_decode_bits(&u->rc, &u->bits, extra);
                } else {
                    uint32_t direct = rc_decode_bits(&u->rc, &u->bits, extra - 4);
                    uint32_t low4 = fenwick_decode(&u->dist_low4, &u->rc, &u->bits);
                    dist = base + (direct << 4) + low4;
                }

                u->rep[3] = u->rep[2];
                u->rep[2] = u->rep[1];
                u->rep[1] = u->rep[0];
                u->rep[0] = dist;
                dist = dist + 1;
                next_state = 1;
            }

            /* Copy match bytes */
            for (uint32_t i = 0; i < length && u->out_len < orig_size; i++) {
                uint32_t src_pos = (u->win_pos - dist) & u->win_mask;
                uint8_t b = u->win[src_pos];
                u->win[u->win_pos] = b;
                u->win_pos = (u->win_pos + 1) & u->win_mask;
                u->out[u->out_len++] = b;
            }

            u->prev_byte = u->win[(u->win_pos - dist) & u->win_mask];
            u->prev_state = u->state;
            u->state = next_state;
            pos += length;
        }
    }

    u->initialized = 1;
    return (u->out_len == orig_size);
}

/* ====================================================================== */
/* Ultra encoder (method 7): LZ77 + carryless range coder                 */
/* ====================================================================== */

/* Range encoder core -- exact inverse of the decoder primitive above. */
typedef struct {
    uint32_t  low;
    uint32_t  range;
    sqx_bitw *w;
} sqx_ultra_rce;

static void uenc_rc_norm(sqx_ultra_rce *rc)
{
    for (;;) {
        uint32_t low = rc->low;
        uint32_t rng = rc->range;
        if ((low ^ (low + rng)) < SQX_ULTRA_RC_TOP) {
            /* emit below */
        } else if (rng < SQX_ULTRA_RC_BOT) {
            rc->range = (0u - low) & (SQX_ULTRA_RC_BOT - 1);
            /* emit below */
        } else {
            break;
        }
        sqx_bitw_put(rc->w, rc->low >> 24, 8);
        rc->range <<= 8;
        rc->low <<= 8;
    }
}

static void uenc_rc_put(sqx_ultra_rce *rc, uint32_t cum, uint32_t freq,
                        uint32_t total)
{
    uint32_t q = rc->range / total;
    rc->low += cum * q;
    rc->range = freq * q;
    uenc_rc_norm(rc);
}

static void uenc_rc_bits(sqx_ultra_rce *rc, uint32_t val, int nbits)
{
    for (int i = nbits - 1; i >= 0; i--) {
        rc->range >>= 1;
        if ((val >> i) & 1u)
            rc->low += rc->range;
        uenc_rc_norm(rc);
    }
}

static void uenc_rc_flush(sqx_ultra_rce *rc)
{
    for (int i = 0; i < 4; i++) {
        sqx_bitw_put(rc->w, rc->low >> 24, 8);
        rc->low <<= 8;
    }
}

/* Binary probability model encode (mirrors bit_model_decode). */
static void uenc_bit(sqx_ultra_bitmodel *m, sqx_ultra_rce *rc, int bit)
{
    if (bit) {
        uenc_rc_put(rc, m->freq[0], m->freq[1], m->tot_freq);
        m->freq[1] += m->incr;
    } else {
        uenc_rc_put(rc, 0, m->freq[0], m->tot_freq);
        m->freq[0] += m->incr;
    }
    m->tot_freq += m->incr;
    if (m->tot_freq > m->max_freq) {
        m->freq[0] -= (m->freq[0] >> 1);
        m->freq[1] -= (m->freq[1] >> 1);
        m->tot_freq = m->freq[0] + m->freq[1];
    }
}

/* Fenwick-tree model encode (mirrors fenwick_decode). */
static void uenc_fenwick(sqx_ultra_fenwick *m, sqx_ultra_rce *rc,
                         uint32_t sym)
{
    uint32_t cum;

    if (sym == 0) {
        cum = 0;
    } else {
        uint32_t k = sym - 1;
        cum = m->tree[0];
        while (k > 0) {
            cum += m->tree[k];
            k &= k - 1;
        }
    }
    uenc_rc_put(rc, cum, m->freq[sym], m->tot_freq);

    /* Update model (mirrors sync in decoder + D800). */
    m->freq[sym] += m->incr;
    if (sym == 0) {
        m->tree[0] += m->incr;
    } else {
        uint32_t idx = sym;
        while (idx < m->nsym) {
            m->tree[idx] += m->incr;
            idx += idx & (0u - idx);
        }
    }
    m->tot_freq += m->incr;

    if (m->tot_freq > m->max_freq) {
        for (uint32_t i = 0; i < m->nsym; i++) {
            uint32_t d = m->freq[i] >> 1;
            if (i == 0) {
                m->tree[0] -= d;
            } else {
                uint32_t idx = i;
                while (idx < m->nsym) {
                    m->tree[idx] -= d;
                    idx += idx & (0u - idx);
                }
            }
            m->tot_freq -= d;
            m->freq[i] -= d;
        }
    }
}

static void uenc_byte(sqx_ultra_bytemodel *m, sqx_ultra_rce *rc,
                      uint32_t byte)
{
    uint32_t hi = byte >> 4;
    uenc_fenwick(&m->high_model, rc, hi);
    uenc_fenwick(&m->low_models[hi], rc, byte & 15u);
}

/* Encode a match/repeat length using slot 0..8 + optional sub-model + 14b. */
static void uenc_length(sqx_ultra *u, sqx_ultra_rce *rc, int is_rep,
                        uint32_t length, uint32_t state)
{
    uint32_t slot, sub = 0;

    if (length < 4)
        slot = length - 2;                       /* 2 -> 0, 3 -> 1 */
    else if (length < 6)
        slot = 2;
    else if (length < 10)
        slot = 3;
    else if (length < 18)
        slot = 4;
    else if (length < 34)
        slot = 5;
    else if (length < 66)
        slot = 6;
    else if (length < 130)
        slot = 7;
    else
        slot = 8;

    if (slot >= 2) {
        if (slot == 8 && length >= 257)
            sub = ULTRA_LEN_NSYM[8] - 1u;
        else
            sub = length - ULTRA_LEN_BASE[slot];
    }

    {   /* slot mode */
        sqx_ultra_fenwick *ms = is_rep ? &u->rep_len_slot[state]
                                       : &u->len_slot[state];
        uenc_fenwick(ms, rc, slot);
        if (ULTRA_LEN_NSYM[slot] > 0) {
            sqx_ultra_fenwick *ss = is_rep
                ? &u->rep_len_sub[state][slot]
                : &u->len_sub[state][slot];
            uenc_fenwick(ss, rc, sub);
        }
    }
    if (length >= 257)
        uenc_rc_bits(rc, length - 257, 14);
}

static void uenc_distance(sqx_ultra *u, sqx_ultra_rce *rc,
                          uint32_t length, uint32_t d)
{
    uint32_t slot = 0, extra, base, direct;
    uint32_t dist_idx = (length == 2) ? 0 : (length == 3) ? 1
                     : (length == 4) ? 2 : 3;

    while (slot < 49u) {
        uint32_t e = ULTRA_DIST_EXTRA[slot];
        uint32_t hi = ULTRA_DIST_BASE[slot] + (1u << e) - 1u;
        if (d <= hi)
            break;
        slot++;
    }
    base = ULTRA_DIST_BASE[slot];
    extra = ULTRA_DIST_EXTRA[slot];

    uenc_fenwick(&u->dist_slot[dist_idx], rc, slot);
    if (extra == 0)
        return;
    direct = d - base;
    if (extra < 4) {
        uenc_rc_bits(rc, direct, (int)extra);
    } else {
        uenc_rc_bits(rc, direct >> 4, (int)(extra - 4));
        uenc_fenwick(&u->dist_low4, rc, direct & 15u);
    }
}

/* ---------------------------------------------------------- LZ matcher */

#define UM_HASH_BITS 16
#define UM_HASH_SIZE (1u << UM_HASH_BITS)
#define UM_MIN_MATCH 2u
#define UM_MAX_MATCH 16640u

static inline uint32_t um_hash3(const uint8_t *p)
{
    uint32_t v = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
    return (v * 2654435761u) >> (32 - UM_HASH_BITS);
}

static inline uint32_t um_hash2(const uint8_t *p)
{
    return ((uint32_t)p[0] << 8) | p[1];
}

static uint32_t um_match_len(const uint8_t *a, const uint8_t *b,
                             uint32_t maxlen)
{
    uint32_t l = 0;
    while (l + 8 <= maxlen) {
        uint64_t xa, xb, diff;
        memcpy(&xa, a + l, 8);
        memcpy(&xb, b + l, 8);
        diff = xa ^ xb;
        if (diff) {
            while (l < maxlen && a[l] == b[l])
                l++;
            return l;
        }
        l += 8;
    }
    while (l < maxlen && a[l] == b[l])
        l++;
    return l;
}

typedef struct {
    const uint8_t *buf;
    uint32_t n, dic;
    uint32_t prev_size, prev_mask;
    int      ring;
    int      max_chain;
    int32_t *prev;
    int32_t *head;
    int32_t *last2;
} um_matcher;

static int um_matcher_init(um_matcher *m, const uint8_t *buf, uint32_t n,
                           uint32_t dic, int max_chain)
{
    uint32_t psize;

    if (dic == 0)
        dic = 32768u;
    if (dic < n) {
        uint32_t p2 = 32768u;
        while (p2 < dic && p2 < 0x80000000u)
            p2 <<= 1;
        if (p2 > n) {
            psize = n ? n : 1u;
            m->ring = 0;
        } else {
            psize = p2;
            m->ring = 1;
        }
    } else {
        psize = n ? n : 1u;
        m->ring = 0;
    }
    m->buf = buf;
    m->n = n;
    m->dic = dic;
    m->prev_size = psize;
    m->prev_mask = psize - 1u;
    m->max_chain = max_chain;
    m->prev = (int32_t *)malloc(sizeof(int32_t) * (size_t)psize);
    m->head = (int32_t *)malloc(sizeof(int32_t) * UM_HASH_SIZE);
    m->last2 = (int32_t *)malloc(sizeof(int32_t) * 65536u);
    if (!m->prev || !m->head || !m->last2) {
        free(m->prev); free(m->head); free(m->last2);
        m->prev = m->head = m->last2 = NULL;
        return 0;
    }
    memset(m->prev, 0xFF, sizeof(int32_t) * (size_t)psize);
    memset(m->head, 0xFF, sizeof(int32_t) * UM_HASH_SIZE);
    memset(m->last2, 0xFF, sizeof(int32_t) * 65536u);
    return 1;
}

static void um_matcher_free(um_matcher *m)
{
    free(m->prev); free(m->head); free(m->last2);
    m->prev = m->head = m->last2 = NULL;
}

static inline uint32_t um_slot(const um_matcher *m, uint32_t pos)
{
    return m->ring ? (pos & m->prev_mask) : pos;
}

static inline void um_insert(um_matcher *m, uint32_t pos)
{
    if (pos + 1u < m->n)
        m->last2[um_hash2(m->buf + pos)] = (int32_t)pos;
    if (pos + 2u < m->n) {
        uint32_t h = um_hash3(m->buf + pos);
        uint32_t s = um_slot(m, pos);
        m->prev[s] = m->head[h];
        m->head[h] = (int32_t)pos;
    }
}

static void um_insert_range(um_matcher *m, uint32_t pos, uint32_t n)
{
    for (uint32_t i = 0; i < n && pos + i < m->n; i++)
        um_insert(m, pos + i);
}

static uint32_t um_find_match(um_matcher *m, uint32_t pos,
                              uint32_t *out_dist)
{
    uint32_t maxlen = m->n - pos;
    uint32_t best_len = 0, best_dist = 0;
    int chain;

    if (maxlen > UM_MAX_MATCH)
        maxlen = UM_MAX_MATCH;
    if (maxlen < UM_MIN_MATCH)
        return 0;

    /* Short 2-byte candidate table (also handles last positions). */
    if (pos + 1u < m->n) {
        int32_t c = m->last2[um_hash2(m->buf + pos)];
        if (c >= 0) {
            uint32_t cand = (uint32_t)c;
            if (cand < pos) {
                uint32_t dist = pos - cand;
                if (dist >= 1u && dist <= m->dic) {
                    uint32_t l = um_match_len(m->buf + pos,
                                              m->buf + pos - dist, maxlen);
                    if (l > best_len) {
                        best_len = l;
                        best_dist = dist;
                    }
                }
            }
        }
    }

    /* Hash chain of 3-byte prefixes. */
    chain = m->max_chain;
    if (maxlen >= 3u && pos + 2u < m->n) {
        int32_t cand = m->head[um_hash3(m->buf + pos)];
        while (cand >= 0 && chain-- > 0) {
            uint32_t c = (uint32_t)cand;
            int32_t next;
            uint32_t dist;
            if (c >= pos)
                break;
            dist = pos - c;
            if (dist > m->dic || dist > pos)
                break;
            next = m->prev[um_slot(m, c)];
            if (next >= (int32_t)c)
                next = -1;
            if (best_len < maxlen &&
                m->buf[c] == m->buf[pos] &&
                m->buf[c + 1] == m->buf[pos + 1] &&
                m->buf[c + 2] == m->buf[pos + 2]) {
                uint32_t l = um_match_len(m->buf + pos, m->buf + c, maxlen);
                if (l > best_len) {
                    best_len = l;
                    best_dist = dist;
                    if (l == maxlen)
                        break;
                }
            }
            cand = next;
        }
    }

    if (best_len >= UM_MIN_MATCH) {
        *out_dist = best_dist;
        return best_len;
    }
    return 0;
}

int sqx_ultra_encode(sqx_ultra *u, const uint8_t *src, size_t len,
                     uint32_t dict_size, uint8_t **out, size_t *out_len)
{
    sqx_bitw w;
    sqx_ultra_rce rc;
    um_matcher m;
    uint32_t state = 0, prev_state = 0, prev_byte = 0;
    uint32_t rep[4] = { 0, 0, 0, 0 };
    uint32_t pos = 0;

    *out = NULL;
    *out_len = 0;
    if (len > 0x7FFFFFFFu)
        return 0;
    if (len == 0)
        return 1;
    if (!u->model_pool) {
        sqx_ultra_init(u);
        if (!u->model_pool)
            return 0;
    }
    if (dict_size == 0)
        dict_size = 32768u;
    if (dict_size > 33554432u)
        dict_size = 33554432u;
    /* Need at least 1 byte dictionary for any match. */
    if (dict_size < 1)
        dict_size = 1;

    ultra_reset_models(u);
    sqx_bitw_init(&w, 0);
    if (w.err)
        return 0;
    rc.low = 0;
    rc.range = 0xFFFFFFFFu;
    rc.w = &w;

    if (!um_matcher_init(&m, src, (uint32_t)len, dict_size, 96)) {
        sqx_bitw_free(&w);
        return 0;
    }

    while (pos < (uint32_t)len) {
        uint32_t maxlen = (uint32_t)len - pos;
        uint32_t rlen = 0, ridx = 0, rd = 0;
        uint32_t nlen = 0, ndist = 0;
        int choice = 0; /* 0 literal, 1 repeat index, 2 repeat byte, 3 normal */


        if (maxlen > UM_MAX_MATCH)
            maxlen = UM_MAX_MATCH;

        /* 1) repeat-distance matches */
        if (maxlen >= 2u) {
            for (uint32_t i = 0; i < 4u; i++) {
                uint32_t d = rep[i] + 1u;
                if (d > pos)
                    continue;
                {
                    uint32_t l = um_match_len(src + pos, src + pos - d,
                                              maxlen);
                    if (l > rlen) {
                        rlen = l;
                        ridx = i;
                        rd = rep[i];
                    }
                }
            }
            if (rlen < 2u) {
                rlen = 0;
                ridx = 0;
                rd = 0;
            }
        }

        /* 2) standard LZ match.
         * Length-2 matches at long distances cost more than two literals;
         * keep them only for nearby pairs (cheap distance code). */
        if (maxlen >= 2u) {
            ndist = 0;
            nlen = um_find_match(&m, pos, &ndist);
            if (nlen == 2u && ndist > 256u) {
                nlen = 0;
                ndist = 0;
            }
            if (nlen < 2u) {
                nlen = 0;
                ndist = 0;
            }
        }

        /* Token selection: repeat forms are cheap (no distance symbol). */
        if (rlen >= 2u && (nlen == 0 || rlen + 1u >= nlen)) {
            choice = 1;
        } else if (nlen >= 2u) {
            choice = 3;
        } else if (pos >= 1u && rep[0] + 1u <= pos &&
                   src[pos] == src[pos - (rep[0] + 1u)]) {
            choice = 2;                   /* single-byte repeat (rep idx 4) */
        } else {
            choice = 0;
        }

        {
            uint32_t ps = pos & 3u;
            uint32_t ctx_match = (prev_state * 4u + state) * 4u + ps;
            uint32_t ctx_rep = prev_state * 4u + state;
            uint32_t after, actual_d, len_tok;

            if (choice == 0) {
                uenc_bit(&u->is_match[ctx_match], &rc, 0);
                {
                    sqx_ultra_bytemodel *bm = (state == 0)
                        ? &u->lit_state0[prev_byte]
                        : &u->lit_state_other[prev_byte];
                    uenc_byte(bm, &rc, src[pos]);
                }
                prev_byte = src[pos];
                prev_state = state;
                state = 0;
                um_insert(&m, pos);
                pos++;
                continue;
            }

            uenc_bit(&u->is_match[ctx_match], &rc, 1);

            if (choice == 1) {
                /* Repeat from one of rep[0..3]. */
                uenc_bit(&u->is_rep[ctx_rep], &rc, 1);
                uenc_fenwick(&u->rep_index[state], &rc, ridx);
                len_tok = rlen;
                uenc_length(u, &rc, 1, len_tok, state);
                actual_d = rd + 1u;
                for (uint32_t i = ridx; i > 0; i--)
                    rep[i] = rep[i - 1u];
                rep[0] = rd;
                after = pos + len_tok;
                prev_state = state;
                state = 2;
            } else if (choice == 2) {
                /* Single-byte repeat (rep index 4). */
                uenc_bit(&u->is_rep[ctx_rep], &rc, 1);
                uenc_fenwick(&u->rep_index[state], &rc, 4);
                len_tok = 1;
                actual_d = rep[0] + 1u;
                after = pos + 1u;
                prev_state = state;
                state = 3;
            } else {
                uint32_t d = ndist - 1u;
                /* Normal match. */
                uenc_bit(&u->is_rep[ctx_rep], &rc, 0);
                len_tok = nlen;
                uenc_length(u, &rc, 0, len_tok, state);
                uenc_distance(u, &rc, len_tok, d);
                rep[3] = rep[2];
                rep[2] = rep[1];
                rep[1] = rep[0];
                rep[0] = d;
                actual_d = ndist;
                after = pos + len_tok;
                prev_state = state;
                state = 1;
            }

            /* Match output advance and prev_byte update (mirror decoder). */
            prev_byte = (after >= actual_d && after - actual_d < len)
                        ? src[after - actual_d] : 0u;
            um_insert_range(&m, pos, len_tok);
            pos = after;
        }
    }

    uenc_rc_flush(&rc);
    sqx_bitw_flush(&w);

    um_matcher_free(&m);

    if (w.err) {
        sqx_bitw_free(&w);
        return 0;
    }
    *out = w.buf;
    *out_len = w.len;
    u->out_len = 0;
    return 1;
}
