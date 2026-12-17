/*
 * mp2.c - MP2 frame header parsing, bitstream parse/rebuild and CRC.
 *
 * Reconstructed from cls-unpackmp2-x64.dll:
 *   header/frame-size helper : parts of packer/decoder
 *   frame parse     (0x14950) -> um2_frame_parse
 *   frame rebuild   (0x150b0) -> um2_frame_rebuild
 *   frame CRC       (0x15750) -> um2_frame_crc
 */
#include "um2_internal.h"
#include <string.h>

static int mode_bitrate_forbidden(int mode, uint32_t bitrate)
{
    if (mode == 3)
        return bitrate == 224 || bitrate == 256 ||
               bitrate == 320 || bitrate == 384;
    return bitrate == 32 || bitrate == 48 ||
           bitrate == 56 || bitrate == 80;
}

/*
 * The DLL's scfsi mapping is unusual and shared by frame parse/rebuild and by
 * both block codecs:
 *   0 -> sf0, sf1, sf2   1 -> sf0, sf2
 *   2 -> sf0 only        3 -> sf0, sf1
 * Values outside 0..3 (only possible in a malformed block) behave like 2.
 */
static const uint8_t sf_extra_count_table[4] = { 2, 1, 0, 1 };
static const uint8_t sf_extra_slots[4][2] = {
    { 1, 2 }, { 2, 0 }, { 0, 0 }, { 1, 0 }
};

unsigned um2_sf_extra_count(unsigned scfsi)
{
    return (scfsi < 4) ? sf_extra_count_table[scfsi] : 0;
}

unsigned um2_sf_extra_slot(unsigned scfsi, unsigned index)
{
    if (scfsi >= 4 || index >= sf_extra_count_table[scfsi])
        return 0;
    return sf_extra_slots[scfsi][index];
}

int um2_header_valid(const uint8_t hdr[4])
{
    uint32_t L;
    uint32_t version, layer, br_idx, sr_idx, emphasis;
    uint32_t sr, br, factor, mode;

    if (!hdr || hdr[0] != 0xff)
        return 0;
    L = um2_rd32le(hdr);
    if ((L & 0xe000u) != 0xe000u)
        return 0;

    version = (L >> 11) & 3u;
    layer = (L >> 9) & 3u;
    br_idx = (L >> 20) & 15u;
    sr_idx = (L >> 18) & 3u;
    emphasis = (L >> 24) & 3u;

    if (version == 1 || layer != 2)
        return 0;
    if (br_idx == 0 || br_idx == 15)
        return 0;
    if (sr_idx == 3 || emphasis == 2)
        return 0;

    sr = um2_sr[version][sr_idx];
    if (!sr)
        return 0;
    br = (version == 3) ? um2_br_mpeg1[br_idx] : um2_br_lsf[br_idx];
    if (!br)
        return 0;
    factor = um2_factor[version * 4u + layer];
    if (!factor)
        return 0;
    mode = (L >> 30) & 3u;
    if (mode_bitrate_forbidden((int)mode, br))
        return 0;
    return 1;
}

uint32_t um2_calc_frame_size(uint32_t L)
{
    uint32_t version = (L >> 11) & 3u;
    uint32_t layer = (L >> 9) & 3u;
    uint32_t br_idx = (L >> 20) & 15u;
    uint32_t sr_idx = (L >> 18) & 3u;
    uint32_t pad = (L >> 17) & 1u;
    uint32_t sr = um2_sr[version][sr_idx];
    uint32_t br = (version == 3) ? um2_br_mpeg1[br_idx]
                                 : um2_br_lsf[br_idx];
    uint32_t factor = um2_factor[version * 4u + layer];
    uint64_t num = (uint64_t)br * factor * 1000u;

    if (pad) {
        uint32_t div = um2_pad_div[version];
        if (div) {
            uint32_t rem = (uint32_t)(num % div);
            if (rem)
                num += div - rem;
        }
    }
    if (sr == 0)
        return 0;
    return (uint32_t)(num / ((uint64_t)sr * 8u));
}

void um2_frame_set_header(um2_frame *fr, const uint8_t hdr[4])
{
    uint32_t L = um2_rd32le(hdr);
    uint32_t version, sr_idx, br_idx;
    uint32_t avg;

    fr->hdr = L;
    memcpy(fr->buf, hdr, 4);
    version = (L >> 11) & 3u;
    sr_idx = (L >> 18) & 3u;
    br_idx = (L >> 20) & 15u;

    fr->lsf = um2_lsf[version];
    fr->sr = um2_sr[version][sr_idx];
    fr->bitrate = (version == 3) ? um2_br_mpeg1[br_idx]
                                 : um2_br_lsf[br_idx];
    fr->frame_size = um2_calc_frame_size(L);
    fr->mode = (int)((L >> 30) & 3u);
    fr->mode_ext = (int)((L >> 28) & 3u);
    fr->flag = (int)((L >> 16) & 1u);
    fr->channels = (fr->mode == 3) ? 1 : 2;

    avg = fr->bitrate / (uint32_t)fr->channels;
    if (fr->lsf != 0)
        fr->selector = 4;
    else if (avg <= 0x30u)
        fr->selector = 2 + (fr->sr == 32000u ? 1 : 0);
    else if (avg <= 0x50u)
        fr->selector = 0;
    else
        fr->selector = (fr->sr == 48000u) ? 0 : 1;

    fr->sblimit = um2_sblimit[fr->selector];
    fr->bound = fr->sblimit;
    if (fr->mode == 1)
        fr->bound = fr->mode_ext * 4 + 4;
    else if (fr->mode == 3)
        fr->bound = 0;
}

/* ---- bit reader (MSB first, no error state beyond bounds check) ---- */

typedef struct {
    const uint8_t *buf;
    uint32_t pos;
    uint32_t limit_bits;
} bit_reader;

static int br_read(bit_reader *br, unsigned nbits, uint32_t *value)
{
    uint32_t v = 0;
    unsigned i;

    if (nbits > 32 || br->pos + nbits > br->limit_bits)
        return 0;
    for (i = 0; i < nbits; i++) {
        uint32_t p = br->pos + i;
        uint32_t bit = (br->buf[p >> 3] >> (7u - (p & 7u))) & 1u;
        v = (v << 1) | bit;
    }
    br->pos += nbits;
    *value = v;
    return 1;
}

/* ---- bit writer ---- */

typedef struct {
    uint8_t *buf;
    uint32_t pos;
    uint32_t limit_bits;
} bit_writer;

static int bw_write(bit_writer *bw, uint32_t value, unsigned nbits)
{
    unsigned i;

    if (nbits == 0)
        return 1;
    if (bw->pos + nbits > bw->limit_bits)
        return 0;
    for (i = 0; i < nbits; i++) {
        unsigned shift = nbits - 1u - i;
        uint32_t p = bw->pos + i;
        uint32_t bit = (value >> shift) & 1u;
        uint8_t mask = (uint8_t)(1u << (7u - (p & 7u)));
        if (bit)
            bw->buf[p >> 3] |= mask;
        else
            bw->buf[p >> 3] &= (uint8_t)~mask;
    }
    bw->pos += nbits;
    return 1;
}

static uint16_t crc16_bit(uint16_t crc, uint32_t bit)
{
    uint16_t top = (uint16_t)((crc >> 15) & 1u);
    crc = (uint16_t)(crc << 1);
    if (top ^ bit)
        crc ^= 0x8005u;
    return crc;
}

uint16_t um2_frame_crc(const um2_frame *fr)
{
    uint16_t crc = 0xFFFFu;
    unsigned i;
    uint32_t p;

    /* Header bytes 2 and 3, MSB first. */
    for (i = 2; i < 4; i++) {
        unsigned k;
        for (k = 0; k < 8; k++)
            crc = crc16_bit(crc, (fr->buf[i] >> (7u - k)) & 1u);
    }
    /* Allocation + scfsi bits, from byte 6 to fr->bitpos (exclusive). */
    for (p = 48; p < fr->bitpos; p++)
        crc = crc16_bit(crc, (fr->buf[p >> 3] >> (7u - (p & 7u))) & 1u);
    return crc;
}

int um2_frame_parse(um2_frame *fr)
{
    uint32_t fs = fr->frame_size;
    uint32_t start = fr->flag ? 48u : 32u;
    bit_reader br;
    int sb, ch;
    uint32_t code, v;
    unsigned g;

    if (fs > UM2_FRAME_BUF)
        return 0;
    if ((uint64_t)fs * 8u < start)
        return 0;

    br.buf = fr->buf;
    br.pos = start;
    br.limit_bits = UM2_FRAME_BUF * 8u;

    /* Allocation: subband outer, channel inner. */
    for (sb = 0; sb < fr->sblimit; sb++) {
        int nb = um2_subband_channels(fr, sb);
        for (ch = 0; ch < nb; ch++) {
            if (!br_read(&br, um2_nbal_entry(fr->selector, sb), &code))
                return 0;
            fr->alloc[ch][sb] = (uint8_t)code;
            v = um2_alloc_entry(fr->selector, sb, code);
            fr->bitwidth[ch][sb] = (uint16_t)v;
            if (sb >= fr->bound)
                fr->bitwidth[1][sb] = (uint16_t)v;
        }
    }

    /* scfsi: only for subbands with non-zero bit width. */
    for (sb = 0; sb < fr->sblimit; sb++) {
        for (ch = 0; ch < fr->channels; ch++) {
            if (um2_sf_present(fr, ch, sb)) {
                if (!br_read(&br, 2, &v))
                    return 0;
                fr->scfsi[ch][sb] = (uint8_t)v;
            }
        }
    }

    /* Scalefactors (shared DLL scfsi mapping helper). */
    for (sb = 0; sb < fr->sblimit; sb++) {
        for (ch = 0; ch < fr->channels; ch++) {
            if (um2_sf_present(fr, ch, sb)) {
                uint8_t sc = fr->scfsi[ch][sb];
                unsigned cnt, k;
                if (!br_read(&br, 6, &v))
                    return 0;
                fr->sf[ch][0][sb] = (uint8_t)v;
                cnt = um2_sf_extra_count(sc);
                for (k = 0; k < cnt; k++) {
                    unsigned slot = um2_sf_extra_slot(sc, k);
                    if (!br_read(&br, 6, &v))
                        return 0;
                    fr->sf[ch][slot][sb] = (uint8_t)v;
                }
            }
        }
    }

    /* Samples: groups of 3, subband outer, channel inner. */
    for (g = 0; g < 36; g += 3) {
        for (sb = 0; sb < fr->sblimit; sb++) {
            int nb = um2_subband_channels(fr, sb);
            for (ch = 0; ch < nb; ch++) {
                unsigned high = um2_sample_bits(fr, ch, sb);
                if (high != 0) {
                    if (!br_read(&br, high, &v))
                        return 0;
                    fr->samples[ch][g][sb] = (uint16_t)v;
                    if (!um2_sample_grouped(fr, ch, sb)) {
                        if (!br_read(&br, high, &v))
                            return 0;
                        fr->samples[ch][g + 1][sb] = (uint16_t)v;
                        if (!br_read(&br, high, &v))
                            return 0;
                        fr->samples[ch][g + 2][sb] = (uint16_t)v;
                    }
                }
            }
        }
    }

    /* Filler bytes up to frame_size; the DLL rejects >= 512 entries. */
    fr->filler_size = 0;
    while ((br.pos >> 3) < fs) {
        unsigned r = br.pos & 7u;
        unsigned nbits = 8u - r;
        if (r == 0) {
            v = fr->buf[br.pos >> 3];
            br.pos += 8;
        } else {
            if (!br_read(&br, nbits, &v))
                return 0;
        }
        if (fr->filler_size >= UM2_MAX_FILLER)
            return 0;
        fr->filler[fr->filler_size++] = (uint8_t)(v & 0xffu);
        if (fr->filler_size >= UM2_MAX_FILLER)
            return 0;
    }
    return (br.pos >> 3) >= fs;
}

int um2_frame_rebuild(um2_frame *fr)
{
    uint32_t start = fr->flag ? 48u : 32u;
    bit_writer bw;
    int sb, ch;
    unsigned g;
    uint32_t v;

    if (fr->frame_size > UM2_FRAME_BUF)
        return 0;

    memset(fr->buf + (start >> 3), 0, UM2_FRAME_BUF - (start >> 3));
    bw.buf = fr->buf;
    bw.pos = start;
    bw.limit_bits = UM2_FRAME_BUF * 8u;

    /* Allocation */
    for (sb = 0; sb < fr->sblimit; sb++) {
        int nb = um2_subband_channels(fr, sb);
        for (ch = 0; ch < nb; ch++) {
            if (!bw_write(&bw, fr->alloc[ch][sb],
                          um2_nbal_entry(fr->selector, sb)))
                return 0;
        }
    }

    /* scfsi */
    for (sb = 0; sb < fr->sblimit; sb++) {
        for (ch = 0; ch < fr->channels; ch++) {
            if (um2_sf_present(fr, ch, sb)) {
                if (!bw_write(&bw, fr->scfsi[ch][sb], 2))
                    return 0;
            }
        }
    }

    fr->bitpos = bw.pos;

    /*
     * CRC is computed only when the MPEG "private" bit (bit 16) is set.
     * This is a quirk of the original DLL: bit 16 is not the protection bit.
     */
    if (fr->flag) {
        uint16_t crc = um2_frame_crc(fr);
        fr->buf[4] = (uint8_t)(crc >> 8);
        fr->buf[5] = (uint8_t)(crc & 0xffu);
    }

    /* Scalefactors */
    for (sb = 0; sb < fr->sblimit; sb++) {
        for (ch = 0; ch < fr->channels; ch++) {
            if (um2_sf_present(fr, ch, sb)) {
                uint8_t sc = fr->scfsi[ch][sb];
                unsigned cnt, k;
                if (!bw_write(&bw, fr->sf[ch][0][sb], 6))
                    return 0;
                cnt = um2_sf_extra_count(sc);
                for (k = 0; k < cnt; k++) {
                    unsigned slot = um2_sf_extra_slot(sc, k);
                    if (!bw_write(&bw, fr->sf[ch][slot][sb], 6))
                        return 0;
                }
            }
        }
    }

    /* Samples */
    for (g = 0; g < 36; g += 3) {
        for (sb = 0; sb < fr->sblimit; sb++) {
            int nb = um2_subband_channels(fr, sb);
            for (ch = 0; ch < nb; ch++) {
                unsigned high = um2_sample_bits(fr, ch, sb);
                if (high != 0) {
                    if ((bw.pos >> 3) >= fr->frame_size)
                        return 0;
                    if (!bw_write(&bw, fr->samples[ch][g][sb], high))
                        return 0;
                    if (!um2_sample_grouped(fr, ch, sb)) {
                        if (!bw_write(&bw, fr->samples[ch][g + 1][sb], high))
                            return 0;
                        if (!bw_write(&bw, fr->samples[ch][g + 2][sb], high))
                            return 0;
                    }
                }
            }
        }
    }

    fr->bitpos = bw.pos;

    /* Filler */
    if ((bw.pos >> 3) != fr->frame_size) {
        uint32_t i;
        if (fr->filler_size == 0)
            return 1;
        for (i = 0; i < fr->filler_size; i++) {
            uint32_t r = bw.pos & 7u;
            unsigned n = 8u - r;
            if (n == 0)
                continue;
            v = fr->filler[i] & ((1u << n) - 1u);
            if (!bw_write(&bw, v, n))
                return 0;
        }
    }
    fr->bitpos = bw.pos;
    return 1;
}
