#include "mp12_mpeg.h"

#include <stdlib.h>
#include <string.h>

static const int MP12_BITRATES[5][15] = {
    {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448},
    {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384},
    {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320},
    {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256},
    {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160}};

static const int MP12_RATES[3][3] = {
    {44100, 48000, 32000}, {22050, 24000, 16000}, {11025, 12000, 8000}};

static const mp12_qclass MP12_CLASSES[17] = {
    {3, 5}, {5, 7}, {9, 10}, {0, 3}, {0, 4}, {0, 5}, {0, 6}, {0, 7}, {0, 8},
    {0, 9}, {0, 10}, {0, 11}, {0, 12}, {0, 13}, {0, 14}, {0, 15}, {0, 16}};

static const int MP12_CLASS_OF[6][16] = {
    {-1, 0, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16},
    {-1, 0, 1, 3, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 16},
    {-1, 0, 1, 3, 2, 4, 5, 16, -1, -1, -1, -1, -1, -1, -1, -1},
    {-1, 0, 1, 16, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1},
    {-1, 0, 1, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
    {-1, 0, 1, 3, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14}};

static const int MP12_SBLIMITS[5] = {27, 30, 8, 12, 30};

enum { MP12_MAX_FREE = 8192 };

MP12_API int mp12_decode_header(uint32_t h, mp12_hdr *hd) {
    int v, row;
    int64_t slots;
    memset(hd, 0, sizeof *hd);
    if ((h >> 21) != 0x7FFu)
        return 0;
    v = (int)((h >> 19) & 3u);
    if (v == 0)
        hd->ver = MP12_MV_MPEG25;
    else if (v == 2)
        hd->ver = MP12_MV_MPEG2;
    else if (v == 3)
        hd->ver = MP12_MV_MPEG1;
    else
        return 0;
    switch ((h >> 17) & 3u) {
    case 1: hd->layer = 3; break;
    case 2: hd->layer = 2; break;
    case 3: hd->layer = 1; break;
    default: return 0;
    }
    if (hd->ver == MP12_MV_MPEG25 && hd->layer != 3)
        return 0;
    hd->has_crc = ((h >> 16) & 1u) == 0;
    hd->bitrate_index = (int)((h >> 12) & 15u);
    if (hd->bitrate_index == 15)
        return 0;
    hd->rate_index = (int)((h >> 10) & 3u);
    if (hd->rate_index == 3)
        return 0;
    hd->padding = (int)((h >> 9) & 1u);
    hd->mode = (int)((h >> 6) & 3u);
    hd->mode_ext = (int)((h >> 4) & 3u);
    if ((h & 3u) == 2)
        return 0;
    hd->raw = h;
    if (hd->ver == MP12_MV_MPEG1)
        row = hd->layer - 1;
    else if (hd->layer == 1)
        row = 3;
    else
        row = 4;
    hd->bitrate = MP12_BITRATES[row][hd->bitrate_index];
    hd->sample_rate = MP12_RATES[hd->ver][hd->rate_index];
    hd->channels = (hd->mode == 3) ? 1 : 2;
    if (hd->layer == 1) {
        hd->samples_per_frame = 384;
        hd->slot_bytes = 4;
    } else if (hd->layer == 2) {
        hd->samples_per_frame = 1152;
        hd->slot_bytes = 1;
    } else {
        hd->slot_bytes = 1;
        hd->samples_per_frame = (hd->ver == MP12_MV_MPEG1) ? 1152 : 576;
    }
    if (hd->bitrate > 0) {
        slots = (int64_t)hd->samples_per_frame / 8 * hd->bitrate * 1000 / hd->sample_rate /
                hd->slot_bytes;
        hd->frame_bytes = (int)((slots + hd->padding) * hd->slot_bytes);
    }
    return 1;
}

MP12_API uint32_t mp12_header_at(const uint8_t *d, size_t n, int64_t pos) {
    size_t p;
    if (pos < 0 || (uint64_t)pos + 4u > n)
        return 0;
    p = (size_t)pos;
    return ((uint32_t)d[p] << 24) | ((uint32_t)d[p + 1] << 16) | ((uint32_t)d[p + 2] << 8) |
           (uint32_t)d[p + 3];
}

MP12_API int mp12_frame_length(const mp12_hdr *hd, int free_bytes) {
    if (hd->bitrate_index != 0)
        return hd->frame_bytes;
    return free_bytes + hd->padding * hd->slot_bytes;
}

MP12_API int mp12_min_frame(const mp12_hdr *hd) {
    return 4 + (hd->has_crc ? 2 : 0);
}

MP12_API int mp12_same_stream(const mp12_hdr *a, const mp12_hdr *b) {
    return a->ver == b->ver && a->layer == b->layer && a->rate_index == b->rate_index &&
           ((a->bitrate_index == 0) == (b->bitrate_index == 0));
}

MP12_API int mp12_mpeg_crc(uint32_t h, const uint8_t *d, size_t n, int64_t first, int bits) {
    int crc = 0xFFFF;
    int i;
    for (i = 15; i >= 0; i--) {
        int b = (int)((h >> i) & 1u);
        int top = (crc >> 15) & 1;
        crc = (crc << 1) & 0xFFFF;
        if ((top ^ b) != 0)
            crc ^= 0x8005;
    }
    for (i = 0; i < bits; i++) {
        int64_t p = first * 8 + i;
        int b = 0;
        int top;
        if (p >= 0) {
            size_t at = (size_t)(p >> 3);
            int sh = 7 - (int)(p & 7);
            if (at < n)
                b = (d[at] >> sh) & 1;
        }
        top = (crc >> 15) & 1;
        crc = (crc << 1) & 0xFFFF;
        if ((top ^ b) != 0)
            crc ^= 0x8005;
    }
    return crc;
}

static int sb_kind(int table, int sb) {
    if (table == 0 || table == 1) {
        if (sb < 3)
            return 0;
        if (sb < 11)
            return 1;
        if (sb < 23)
            return 2;
        return 3;
    }
    if (table == 2 || table == 3)
        return 4;
    return (sb < 4) ? 5 : 4;
}

MP12_API int mp12_alloc_bits(int table, int sb) {
    if (table == 0 || table == 1) {
        if (sb < 11)
            return 4;
        if (sb < 23)
            return 3;
        return 2;
    }
    if (table == 2 || table == 3)
        return (sb < 2) ? 4 : 3;
    if (sb < 4)
        return 4;
    if (sb < 11)
        return 3;
    return 2;
}

MP12_API mp12_qclass mp12_qclass_of(int table, int sb, int a) {
    int k;
    mp12_qclass q;
    k = MP12_CLASS_OF[sb_kind(table, sb)][a & 15];
    if (k < 0) {
        q.levels = -1;
        q.bits = 0;
        return q;
    }
    return MP12_CLASSES[k];
}

MP12_API void mp12_l2_table(const mp12_hdr *hd, int64_t len, int *table, int *sblimit) {
    int64_t br, per;
    if (hd->ver != MP12_MV_MPEG1) {
        *table = 4;
    } else {
        br = hd->bitrate;
        if (br == 0)
            br = len * (int64_t)hd->sample_rate / 144000;
        per = br / hd->channels;
        if (per <= 48)
            *table = (hd->sample_rate == 32000) ? 3 : 2;
        else if (per <= 80)
            *table = 0;
        else if (hd->sample_rate == 48000)
            *table = 0;
        else
            *table = 1;
    }
    *sblimit = MP12_SBLIMITS[*table];
}

typedef struct mp12_br {
    const uint8_t *d;
    size_t n;
    int64_t pos;
    int64_t limit;
} mp12_br;

typedef struct mp12_bw {
    uint8_t *d;
    size_t cap;
    int64_t pos;
    int ok;
} mp12_bw;

static uint32_t br_get(mp12_br *r, int nbits) {
    uint32_t result = 0;
    int i;
    for (i = 0; i < nbits; i++) {
        result <<= 1;
        if (r->pos < r->limit) {
            size_t at = (size_t)(r->pos >> 3);
            int sh = 7 - (int)(r->pos & 7);
            if (at < r->n)
                result |= (uint32_t)((r->d[at] >> sh) & 1u);
        }
        r->pos++;
    }
    return result;
}

static void bw_put(mp12_bw *w, uint32_t v, int nbits) {
    if (!w->ok || nbits <= 0)
        return;
    while (nbits > 0) {
        int off = (int)(w->pos & 7);
        int take = 8 - off;
        size_t at;
        uint32_t c;
        if (take > nbits)
            take = nbits;
        at = (size_t)(w->pos >> 3);
        if (at >= w->cap) {
            w->ok = 0;
            return;
        }
        c = (v >> (nbits - take)) & ((1u << take) - 1u);
        w->d[at] = (uint8_t)(w->d[at] | (uint8_t)(c << (8 - off - take)));
        w->pos += take;
        nbits -= take;
    }
}

static void fld(int32_t *v, int nbits, mp12_br *r, mp12_bw *w) {
    if (w == NULL)
        *v = (int32_t)br_get(r, nbits);
    else
        bw_put(w, (uint32_t)*v, nbits);
}

static int l12_walk(mp12_l12 *f, mp12_br *r, mp12_bw *w, int64_t limit) {
    int sb, ch, gr, s, k, b, nb, chs;
    int reading = (w == NULL);
    for (sb = 0; sb < f->sblimit; sb++) {
        chs = (sb < f->bound) ? f->nch : 1;
        nb = (f->layer == 1) ? 4 : mp12_alloc_bits(f->table, sb);
        for (ch = 0; ch < chs; ch++)
            fld(&f->alloc[ch][sb], nb, r, w);
        if (chs < f->nch)
            f->alloc[1][sb] = f->alloc[0][sb];
        for (ch = 0; ch < f->nch; ch++) {
            if (f->layer == 1) {
                if (f->alloc[ch][sb] == 15) {
                    f->why = 1;
                    return 0;
                }
            } else if (f->alloc[ch][sb] != 0 &&
                       mp12_qclass_of(f->table, sb, f->alloc[ch][sb]).levels < 0) {
                f->why = 1;
                return 0;
            }
        }
    }
    if (f->layer == 2) {
        for (sb = 0; sb < f->sblimit; sb++)
            for (ch = 0; ch < f->nch; ch++)
                if (f->alloc[ch][sb] != 0)
                    fld(&f->scfsi[ch][sb], 2, r, w);
    }
    if (reading)
        f->crc_end = r->pos;
    if (reading && r->pos > limit) {
        f->why = 3;
        return 0;
    }
    for (sb = 0; sb < f->sblimit; sb++) {
        for (ch = 0; ch < f->nch; ch++) {
            int32_t si;
            if (f->alloc[ch][sb] == 0)
                continue;
            if (f->layer == 1) {
                fld(&f->scf[ch][sb][0], 6, r, w);
                continue;
            }
            si = f->scfsi[ch][sb];
            if (si == 0) {
                fld(&f->scf[ch][sb][0], 6, r, w);
                fld(&f->scf[ch][sb][1], 6, r, w);
                fld(&f->scf[ch][sb][2], 6, r, w);
            } else if (si == 1) {
                fld(&f->scf[ch][sb][0], 6, r, w);
                fld(&f->scf[ch][sb][2], 6, r, w);
                f->scf[ch][sb][1] = f->scf[ch][sb][0];
            } else if (si == 2) {
                fld(&f->scf[ch][sb][0], 6, r, w);
                f->scf[ch][sb][1] = f->scf[ch][sb][0];
                f->scf[ch][sb][2] = f->scf[ch][sb][0];
            } else {
                fld(&f->scf[ch][sb][0], 6, r, w);
                fld(&f->scf[ch][sb][1], 6, r, w);
                f->scf[ch][sb][2] = f->scf[ch][sb][1];
            }
        }
    }
    if (reading && r->pos > limit) {
        f->why = 3;
        return 0;
    }
    if (f->layer == 1) {
        for (s = 0; s < 12; s++) {
            for (sb = 0; sb < 32; sb++) {
                chs = (sb < f->bound) ? f->nch : 1;
                for (ch = 0; ch < chs; ch++)
                    if (f->alloc[ch][sb] != 0)
                        fld(&f->smp[ch][sb][s], f->alloc[ch][sb] + 1, r, w);
                if (chs < f->nch)
                    f->smp[1][sb][s] = f->smp[0][sb][s];
            }
        }
    } else {
        for (gr = 0; gr < 12; gr++) {
            for (sb = 0; sb < f->sblimit; sb++) {
                chs = (sb < f->bound) ? f->nch : 1;
                for (ch = 0; ch < chs; ch++) {
                    mp12_qclass q;
                    int l, code;
                    if (f->alloc[ch][sb] == 0)
                        continue;
                    q = mp12_qclass_of(f->table, sb, f->alloc[ch][sb]);
                    if (q.levels > 0) {
                        l = q.levels;
                        if (reading) {
                            code = (int)br_get(r, q.bits);
                            if (code >= l * l * l) {
                                f->smp[ch][sb][gr * 3] = code;
                                f->smp[ch][sb][gr * 3 + 1] = -1;
                                f->smp[ch][sb][gr * 3 + 2] = -1;
                                f->odd_codes++;
                            } else {
                                for (k = 0; k < 3; k++) {
                                    f->smp[ch][sb][gr * 3 + k] = code % l;
                                    code /= l;
                                }
                            }
                        } else {
                            if (f->smp[ch][sb][gr * 3 + 1] < 0)
                                code = f->smp[ch][sb][gr * 3];
                            else
                                code = f->smp[ch][sb][gr * 3] +
                                       l * (f->smp[ch][sb][gr * 3 + 1] + l * f->smp[ch][sb][gr * 3 + 2]);
                            bw_put(w, (uint32_t)code, q.bits);
                        }
                    } else {
                        for (k = 0; k < 3; k++)
                            fld(&f->smp[ch][sb][gr * 3 + k], q.bits, r, w);
                    }
                }
                if (chs < f->nch)
                    for (b = 0; b < 3; b++)
                        f->smp[1][sb][gr * 3 + b] = f->smp[0][sb][gr * 3 + b];
                if (reading && r->pos > limit) {
                    f->why = 3;
                    return 0;
                }
            }
        }
    }
    if (reading && r->pos > limit) {
        f->why = 3;
        return 0;
    }
    if (w && !w->ok)
        return 0;
    if (reading)
        f->end_bit = (int)r->pos;
    return 1;
}

MP12_API int mp12_parse_l12(const uint8_t *d, size_t n, int64_t pos, int64_t len,
                           const mp12_hdr *hd, mp12_l12 *f) {
    mp12_br r;
    int first;
    memset(f, 0, sizeof *f);
    if (hd->layer == 3 || len < 4 + (hd->has_crc ? 2 : 0))
        return 0;
    if (pos < 0 || len < 0 || (uint64_t)pos + (uint64_t)len > n)
        return 0;
    f->layer = hd->layer;
    f->nch = hd->channels;
    if (f->layer == 1) {
        f->sblimit = 32;
        f->table = -1;
    } else {
        mp12_l2_table(hd, len, &f->table, &f->sblimit);
    }
    f->bound = (hd->mode == 1) ? 4 * (hd->mode_ext + 1) : 32;
    if (f->bound > f->sblimit)
        f->bound = f->sblimit;
    first = 4 + (hd->has_crc ? 2 : 0);
    r.d = d;
    r.n = n;
    r.pos = (pos + first) * 8;
    r.limit = (pos + len) * 8;
    if (!l12_walk(f, &r, NULL, r.limit))
        return 0;
    f->end_bit = f->end_bit - (int)(pos * 8);
    f->crc_bits = (int)(f->crc_end - (pos + first) * 8);
    return 1;
}

MP12_API int mp12_write_l12(const mp12_l12 *f, uint8_t *dst, size_t cap, int64_t *nbits) {
    mp12_l12 g;
    mp12_br r;
    mp12_bw w;
    g = *f;
    memset(&r, 0, sizeof r);
    memset(dst, 0, cap);
    w.d = dst;
    w.cap = cap;
    w.pos = 0;
    w.ok = 1;
    if (!l12_walk(&g, &r, &w, (int64_t)1 << 62))
        return 0;
    *nbits = w.pos;
    return 1;
}

static int bytes_are(const uint8_t *d, size_t n, int64_t pos, const char *s) {
    size_t i, L = strlen(s);
    if (pos < 0 || (uint64_t)pos + L > n)
        return 0;
    for (i = 0; i < L; i++)
        if (d[(size_t)pos + i] != (uint8_t)s[i])
            return 0;
    return 1;
}

static int64_t le32(const uint8_t *d, int64_t pos) {
    size_t p = (size_t)pos;
    return (int64_t)d[p] | ((int64_t)d[p + 1] << 8) | ((int64_t)d[p + 2] << 16) |
           ((int64_t)d[p + 3] << 24);
}

static int64_t id3v2_length(const uint8_t *d, size_t n, int64_t pos, int64_t limit) {
    int i;
    int64_t size = 0;
    if (pos < 0 || pos + 10 > limit || (uint64_t)(pos + 10) > n)
        return 0;
    if (d[pos] != 'I' || d[pos + 1] != 'D' || d[pos + 2] != '3')
        return 0;
    if (d[pos + 3] < 2 || d[pos + 3] > 4 || d[pos + 4] == 0xFF)
        return 0;
    for (i = 6; i <= 9; i++) {
        if (d[pos + i] >= 0x80)
            return 0;
        size = (size << 7) | d[pos + i];
    }
    size += 10;
    if (d[pos + 3] == 4 && (d[pos + 5] & 0x10) != 0)
        size += 10;
    if (pos + size <= limit && (uint64_t)(pos + size) <= n)
        return size;
    return 0;
}

static int64_t peel_tail(const uint8_t *d, size_t n, int64_t start, mp12_seg *tails, int *nt) {
    int64_t e = (int64_t)n;
    int have_v1 = 0;
    *nt = 0;
    for (;;) {
        int found = 0;
        if (*nt > 7)
            break;
        if (!have_v1 && e - start >= 128 && bytes_are(d, n, e - 128, "TAG")) {
            tails[*nt].kind = 0;
            tails[*nt].off = e - 128;
            tails[*nt].len = 128;
            (*nt)++;
            e -= 128;
            have_v1 = 1;
            found = 1;
        } else if (e - start >= 32 && bytes_are(d, n, e - 32, "APETAGEX")) {
            int64_t size = le32(d, e - 20);
            int64_t flags = le32(d, e - 12);
            int64_t total = size;
            if ((flags & 0x80000000LL) != 0)
                total += 32;
            if (size >= 32 && total <= e - start &&
                (total == size || bytes_are(d, n, e - total, "APETAGEX"))) {
                tails[*nt].kind = 0;
                tails[*nt].off = e - total;
                tails[*nt].len = total;
                (*nt)++;
                e -= total;
                found = 1;
            }
        } else if (e - start >= 15 + 11 && bytes_are(d, n, e - 9, "LYRICS200")) {
            int64_t size = 0;
            int i;
            for (i = 0; i < 6; i++) {
                uint8_t c = d[e - 15 + i];
                if (c >= '0' && c <= '9')
                    size = size * 10 + (c - '0');
                else
                    size = -1000000;
            }
            {
                int64_t total = size + 15;
                if (size >= 11 && total <= e - start && bytes_are(d, n, e - total, "LYRICSBEGIN")) {
                    tails[*nt].kind = 0;
                    tails[*nt].off = e - total;
                    tails[*nt].len = total;
                    (*nt)++;
                    e -= total;
                    found = 1;
                }
            }
        }
        if (!found)
            break;
    }
    return e;
}

static int run_starts(const uint8_t *d, size_t n, int64_t pos, int64_t audio_end, int free_bytes,
                      int minrun) {
    mp12_hdr first, hd;
    int64_t cur;
    int count = 0;
    if (pos + 4 > audio_end || !mp12_decode_header(mp12_header_at(d, n, pos), &first))
        return 0;
    if (first.layer != 1 && first.layer != 2)
        return 0;
    cur = pos;
    while (cur + 4 <= audio_end && count < minrun) {
        int len;
        if (!mp12_decode_header(mp12_header_at(d, n, cur), &hd) || !mp12_same_stream(&first, &hd))
            break;
        if (hd.layer != 1 && hd.layer != 2)
            break;
        len = mp12_frame_length(&hd, free_bytes);
        if (len < mp12_min_frame(&hd) || cur + len > audio_end)
            break;
        count++;
        cur += len;
    }
    if (count >= minrun)
        return 1;
    if (count >= 1 && (cur == audio_end || id3v2_length(d, n, cur, audio_end) > 0))
        return 1;
    return 0;
}

static int add_seg(mp12_seg **segs, size_t *nseg, size_t *cap, int kind, int64_t off, int64_t len,
                   size_t nbytes) {
    mp12_seg *p;
    size_t nc;
    if (len <= 0)
        return 1;
    if (kind == 0 && *nseg > 0 && (*segs)[*nseg - 1].kind == 0 &&
        (*segs)[*nseg - 1].off + (*segs)[*nseg - 1].len == off) {
        (*segs)[*nseg - 1].len += len;
        return 1;
    }
    if (*nseg == *cap) {
        nc = *cap ? *cap * 2 : 16;
        if (nc > nbytes + 8)
            nc = nbytes + 8;
        if (nc <= *nseg)
            return 0;
        p = (mp12_seg *)realloc(*segs, nc * sizeof *p);
        if (!p)
            return 0;
        *segs = p;
        *cap = nc;
    }
    (*segs)[*nseg].kind = kind;
    (*segs)[*nseg].off = off;
    (*segs)[*nseg].len = len;
    (*nseg)++;
    return 1;
}

MP12_API int mp12_scan(const uint8_t *d, size_t n, int minrun, mp12_seg **out, size_t *out_n) {
    mp12_seg tails[8];
    int nt = 0, i;
    int64_t audio_end, pos, raw_from, id_len, q;
    size_t cap = 0;
    mp12_hdr hd, h2;
    if (minrun < 1)
        minrun = 1;
    if (minrun > 16)
        minrun = 16;
    *out = NULL;
    *out_n = 0;
    audio_end = peel_tail(d, n, 0, tails, &nt);
    pos = 0;
    raw_from = 0;
    while (pos < audio_end) {
        int found = 0, free_bytes = 0;
        id_len = id3v2_length(d, n, pos, audio_end);
        if (id_len > 0) {
            if (!add_seg(out, out_n, &cap, 0, raw_from, pos - raw_from, n) ||
                !add_seg(out, out_n, &cap, 0, pos, id_len, n))
                goto oom;
            pos += id_len;
            raw_from = pos;
            continue;
        }
        if ((size_t)pos < n && d[pos] == 0xFF && pos + 4 <= audio_end &&
            mp12_decode_header(mp12_header_at(d, n, pos), &hd) &&
            (hd.layer == 1 || hd.layer == 2)) {
            if (hd.bitrate_index != 0) {
                found = run_starts(d, n, pos, audio_end, 0, minrun);
            } else {
                q = pos + mp12_min_frame(&hd);
                while (!found && q + 4 <= audio_end && q - pos <= MP12_MAX_FREE) {
                    int dist;
                    if ((size_t)q < n && d[q] == 0xFF &&
                        mp12_decode_header(mp12_header_at(d, n, q), &h2) &&
                        mp12_same_stream(&hd, &h2)) {
                        dist = (int)(q - pos) - hd.padding * hd.slot_bytes;
                        if (dist >= mp12_min_frame(&hd) && hd.slot_bytes > 0 &&
                            dist % hd.slot_bytes == 0) {
                            found = run_starts(d, n, pos, audio_end, dist, minrun);
                            if (found)
                                free_bytes = dist;
                        }
                    }
                    q++;
                }
            }
        }
        if (!found) {
            pos++;
            continue;
        }
        if (!add_seg(out, out_n, &cap, 0, raw_from, pos - raw_from, n))
            goto oom;
        while (pos + 4 <= audio_end && mp12_decode_header(mp12_header_at(d, n, pos), &h2) &&
               mp12_same_stream(&hd, &h2) && (h2.layer == 1 || h2.layer == 2)) {
            int len = mp12_frame_length(&h2, free_bytes);
            if (len < mp12_min_frame(&h2) || pos + len > audio_end)
                break;
            if (!add_seg(out, out_n, &cap, 1, pos, len, n))
                goto oom;
            pos += len;
        }
        raw_from = pos;
    }
    if (!add_seg(out, out_n, &cap, 0, raw_from, audio_end - raw_from, n))
        goto oom;
    for (i = nt - 1; i >= 0; i--) {
        if (!add_seg(out, out_n, &cap, 0, tails[i].off, tails[i].len, n))
            goto oom;
    }
    return 0;
oom:
    free(*out);
    *out = NULL;
    *out_n = 0;
    return -1;
}
