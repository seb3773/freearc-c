/*
 * block.c - ".um2" block packer and unpacker.
 *
 * Reconstructed from cls-unpackmp2-x64.dll:
 *   block packer   (0x16640, plus 0x189d0/0x18c70) -> um2_block_encode
 *   block unpacker (0x16f90, plus 0x17860/0x18250/0x18550) -> um2_block_decode
 */
#include "block.h"
#include <stdlib.h>
#include <string.h>

/* --------------------------- block encoding ----------------------------- */

int um2_block_encode(um2_bytebuf *out, const um2_frame *frames, unsigned count)
{
    static const uint8_t magic[4] = { 'u', 'm', '2', 2 };
    int sb;
    unsigned i, ch, g, bitsval;

    if (!um2_buf_write(out, magic, 4))
        return 0;
    if (!um2_buf_put(out, (uint8_t)(count & 0xffu)))
        return 0;
    if (!um2_buf_put(out, (uint8_t)((count >> 8) & 0xffu)))
        return 0;

    /* Segment 1: optional frame headers + allocation bytes. */
    for (sb = 0; sb < 30; sb++) {
        for (i = 0; i < count; i++) {
            const um2_frame *fr = &frames[i];
            uint8_t alloc_byte = 0;

            if (sb < fr->sblimit) {
                if (sb < fr->bound) {
                    alloc_byte = (uint8_t)(((fr->alloc[1][sb] & 0x0f) << 4) |
                                           (fr->alloc[0][sb] & 0x0f));
                } else {
                    alloc_byte = (uint8_t)(fr->alloc[0][sb] & 0x0f);
                }
            }
            if (sb == 0) {
                if (i == 0 || fr->hdr != frames[i - 1].hdr ||
                    alloc_byte == 0xff) {
                    uint8_t hb[4];
                    hb[0] = (uint8_t)(fr->hdr & 0xffu);
                    hb[1] = (uint8_t)((fr->hdr >> 8) & 0xffu);
                    hb[2] = (uint8_t)((fr->hdr >> 16) & 0xffu);
                    hb[3] = (uint8_t)((fr->hdr >> 24) & 0xffu);
                    if (!um2_buf_write(out, hb, 4))
                        return 0;
                }
            }
            if (sb < fr->sblimit) {
                if (!um2_buf_put(out, alloc_byte))
                    return 0;
            }
        }
    }

    /* Segment 2: scfsi. */
    for (sb = 0; sb < 30; sb++) {
        for (i = 0; i < count; i++) {
            const um2_frame *fr = &frames[i];
            if (sb < fr->sblimit) {
                for (ch = 0; ch < (unsigned)fr->channels; ch++) {
                    if (um2_sf_present(fr, (int)ch, sb)) {
                        if (!um2_buf_put(out,
                                         (uint8_t)(fr->scfsi[ch][sb] & 3u)))
                            return 0;
                    }
                }
            }
        }
    }

    /* Segment 3: scalefactors (with the original scfsi 2/3 mapping). */
    for (sb = 0; sb < 30; sb++) {
        for (i = 0; i < count; i++) {
            const um2_frame *fr = &frames[i];
            if (sb < fr->sblimit) {
                for (ch = 0; ch < (unsigned)fr->channels; ch++) {
                    if (um2_sf_present(fr, (int)ch, sb)) {
                        uint8_t sc = fr->scfsi[ch][sb];
                        unsigned cnt, k;
                        if (!um2_buf_put(out,
                                         (uint8_t)(fr->sf[ch][0][sb] & 0x3f)))
                            return 0;
                        cnt = um2_sf_extra_count(sc);
                        for (k = 0; k < cnt; k++) {
                            unsigned slot = um2_sf_extra_slot(sc, k);
                            if (!um2_buf_put(out,
                                             (uint8_t)(fr->sf[ch][slot][sb] & 0x3f)))
                                return 0;
                        }
                    }
                }
            }
        }
    }

    /* Segment 4: samples, ordered by coded bit width (3..16). */
    for (bitsval = 3; bitsval <= 16; bitsval++) {
        for (sb = 0; sb < 30; sb++) {
            for (i = 0; i < count; i++) {
                const um2_frame *fr = &frames[i];
                unsigned nb;
                if (sb >= fr->sblimit)
                    continue;
                nb = (unsigned)um2_subband_channels(fr, sb);
                for (ch = 0; ch < nb; ch++) {
                    int grouped;
                    if (um2_sample_bits(fr, (int)ch, sb) != bitsval)
                        continue;
                    grouped = um2_sample_grouped(fr, (int)ch, sb);
                    for (g = 0; g < 36; g += 3) {
                        uint16_t vals[3];
                        unsigned nv = 1, k;
                        vals[0] = fr->samples[ch][g][sb];
                        if (!grouped) {
                            vals[1] = fr->samples[ch][g + 1][sb];
                            vals[2] = fr->samples[ch][g + 2][sb];
                            nv = 3;
                        }
                        for (k = 0; k < nv; k++) {
                            uint16_t v = vals[k];
                            if (bitsval <= 8) {
                                if (!um2_buf_put(out, (uint8_t)(v & 0xffu)))
                                    return 0;
                            } else {
                                if (!um2_buf_put(out, (uint8_t)(v & 0xffu)))
                                    return 0;
                                if (!um2_buf_put(out,
                                                 (uint8_t)((v >> 8) & 0xffu)))
                                    return 0;
                            }
                        }
                    }
                }
            }
        }
    }

    /* Segment 5: raw filler bytes. */
    for (i = 0; i < count; i++) {
        const um2_frame *fr = &frames[i];
        if (fr->filler_size > 0) {
            if (!um2_buf_write(out, fr->filler, fr->filler_size))
                return 0;
        }
    }
    return 1;
}

/* --------------------------- block decoding ----------------------------- */

static um2_blk_result corrupt_frames(um2_frame *frames, char *err,
                                     size_t err_cap, const char *msg)
{
    um2_set_error(err, err_cap, "%s", msg);
    free(frames);
    return UM2_BLK_CORRUPT;
}

static int read_sample(const uint8_t *data, size_t end, size_t *p,
                       unsigned bitsval, uint16_t *out)
{
    if (bitsval <= 8) {
        if (*p >= end)
            return 0;
        *out = data[(*p)++];
        return 1;
    }
    if (end - *p < 2)
        return 0;
    *out = (uint16_t)((uint16_t)data[*p] |
                      ((uint16_t)data[*p + 1] << 8));
    *p += 2;
    return 1;
}

um2_blk_result um2_block_decode(const uint8_t *data, size_t len, size_t pos,
                                 unsigned fpb, size_t *consumed,
                                 um2_bytebuf *out,
                                 char *err, size_t err_cap)
{
    static const uint8_t magic[4] = { 'u', 'm', '2', 2 };
    unsigned count;
    size_t p, end;
    um2_frame *frames;
    int sb;
    unsigned i, ch, g, bitsval;

    if (len - pos < 6)
        return UM2_BLK_NOT_BLOCK;
    if (memcmp(data + pos, magic, 4) != 0)
        return UM2_BLK_NOT_BLOCK;
    count = (unsigned)data[pos + 4] | ((unsigned)data[pos + 5] << 8);
    if (count == 0)
        return UM2_BLK_NOT_BLOCK;
    if (count > fpb) {
        um2_set_error(err, err_cap,
                      "Corrupted header, %u frames of %u in configuration",
                      count, fpb);
        return UM2_BLK_CORRUPT;
    }

    p = pos + 6;
    end = len;
    if ((size_t)count > end - p) {
        um2_set_error(err, err_cap, "Truncated block");
        return UM2_BLK_CORRUPT;
    }
    frames = (um2_frame *)calloc(count, sizeof(um2_frame));
    if (!frames) {
        um2_set_error(err, err_cap, "Out of memory");
        return UM2_BLK_NOMEM;
    }

    /* Segment 1: frame headers and allocation bytes. */
    for (sb = 0; sb < 30; sb++) {
        for (i = 0; i < count; i++) {
            um2_frame *fr = &frames[i];

            if (sb == 0) {
                uint8_t hdr4[4];
                if (p < end && data[p] == 0xff) {
                    if (end - p < 4)
                        return corrupt_frames(frames, err, err_cap,
                                              "Truncated block");
                    memcpy(hdr4, data + p, 4);
                    p += 4;
                    if (!um2_header_valid(hdr4))
                        return corrupt_frames(frames, err, err_cap,
                                              "Invalid frame header in block!");
                    um2_frame_set_header(fr, hdr4);
                } else {
                    uint32_t prev;
                    if (i == 0)
                        return corrupt_frames(frames, err, err_cap,
                                              "Missing first frame header in block!");
                    prev = frames[i - 1].hdr;
                    hdr4[0] = (uint8_t)(prev & 0xffu);
                    hdr4[1] = (uint8_t)((prev >> 8) & 0xffu);
                    hdr4[2] = (uint8_t)((prev >> 16) & 0xffu);
                    hdr4[3] = (uint8_t)((prev >> 24) & 0xffu);
                    um2_frame_set_header(fr, hdr4);
                }
            }
            if (sb < fr->sblimit) {
                uint8_t b;
                if (p >= end)
                    return corrupt_frames(frames, err, err_cap,
                                          "Truncated block");
                b = data[p++];
                if (sb < fr->bound) {
                    unsigned c0 = b & 0x0fu;
                    unsigned c1 = (b >> 4) & 0x0fu;
                    fr->alloc[0][sb] = (uint8_t)c0;
                    fr->alloc[1][sb] = (uint8_t)c1;
                    fr->bitwidth[0][sb] =
                        um2_alloc_entry(fr->selector, sb, c0);
                    fr->bitwidth[1][sb] =
                        um2_alloc_entry(fr->selector, sb, c1);
                } else {
                    unsigned c0 = b & 0x0fu;
                    uint16_t bw;
                    fr->alloc[0][sb] = (uint8_t)c0;
                    bw = um2_alloc_entry(fr->selector, sb, c0);
                    fr->bitwidth[0][sb] = bw;
                    fr->bitwidth[1][sb] = bw;
                }
            }
        }
    }

    /* Segment 2: scfsi. */
    for (sb = 0; sb < 30; sb++) {
        for (i = 0; i < count; i++) {
            um2_frame *fr = &frames[i];
            if (sb < fr->sblimit) {
                for (ch = 0; ch < (unsigned)fr->channels; ch++) {
                    if (um2_sf_present(fr, (int)ch, sb)) {
                        if (p >= end)
                            return corrupt_frames(frames, err, err_cap,
                                                  "Truncated block");
                        fr->scfsi[ch][sb] = data[p++];
                    }
                }
            }
        }
    }

    /* Segment 3: scalefactors. */
    for (sb = 0; sb < 30; sb++) {
        for (i = 0; i < count; i++) {
            um2_frame *fr = &frames[i];
            if (sb < fr->sblimit) {
                for (ch = 0; ch < (unsigned)fr->channels; ch++) {
                    if (um2_sf_present(fr, (int)ch, sb)) {
                        uint8_t sc;
                        unsigned cnt, k;
                        if (p >= end)
                            return corrupt_frames(frames, err, err_cap,
                                                  "Truncated block");
                        fr->sf[ch][0][sb] = data[p++];
                        sc = fr->scfsi[ch][sb];
                        cnt = um2_sf_extra_count(sc);
                        if (end - p < cnt)
                            return corrupt_frames(frames, err, err_cap,
                                                  "Truncated block");
                        for (k = 0; k < cnt; k++) {
                            unsigned slot = um2_sf_extra_slot(sc, k);
                            fr->sf[ch][slot][sb] = data[p++];
                        }
                    }
                }
            }
        }
    }

    /* Segment 4: samples, ordered by coded bit width (3..16). */
    for (bitsval = 3; bitsval <= 16; bitsval++) {
        for (sb = 0; sb < 30; sb++) {
            for (i = 0; i < count; i++) {
                um2_frame *fr = &frames[i];
                unsigned nb;
                if (sb >= fr->sblimit)
                    continue;
                nb = (unsigned)um2_subband_channels(fr, sb);
                for (ch = 0; ch < nb; ch++) {
                    int grouped;
                    if (um2_sample_bits(fr, (int)ch, sb) != bitsval)
                        continue;
                    grouped = um2_sample_grouped(fr, (int)ch, sb);
                    for (g = 0; g < 36; g += 3) {
                        if (!read_sample(data, end, &p, bitsval,
                                         &fr->samples[ch][g][sb]))
                            return corrupt_frames(frames, err, err_cap,
                                                  "EOF while reading samples!");
                        if (!grouped) {
                            if (!read_sample(data, end, &p, bitsval,
                                             &fr->samples[ch][g + 1][sb]))
                                return corrupt_frames(frames, err, err_cap,
                                                      "EOF while reading samples!");
                            if (!read_sample(data, end, &p, bitsval,
                                             &fr->samples[ch][g + 2][sb]))
                                return corrupt_frames(frames, err, err_cap,
                                                      "EOF while reading samples!");
                        }
                    }
                }
            }
        }
    }

    /* Rebuild frames and copy the raw tail (filler) bytes. */
    for (i = 0; i < count; i++) {
        um2_frame *fr = &frames[i];
        uint32_t c;

        fr->filler_size = 0;
        if (!um2_frame_rebuild(fr))
            return corrupt_frames(frames, err, err_cap, "Frame rebuild failed!");
        c = fr->bitpos >> 3;
        if (fr->frame_size > c) {
            size_t n = (size_t)fr->frame_size - c;
            if (end - p < n)
                return corrupt_frames(frames, err, err_cap,
                                      "Truncated block");
            fr->buf[c] |= data[p];
            if (n > 1)
                memcpy(fr->buf + c + 1, data + p + 1, n - 1);
            p += n;
        }
        if (!um2_buf_write(out, fr->buf, fr->frame_size)) {
            free(frames);
            um2_set_error(err, err_cap, "Out of memory");
            return UM2_BLK_NOMEM;
        }
    }

    free(frames);
    *consumed = p;
    return UM2_BLK_OK;
}
