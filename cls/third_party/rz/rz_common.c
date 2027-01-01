#include "rz_common.h"

/* Slice-by-8 CRC-32 (IEEE 802.3), shared by encoder and decoder.  This file
 * is part of the hot build so the encoder-side CRC loop is compiled -O3. */

static uint32_t crc_tab[8][256];
static int crc_ready;

static void crc_init(void)
{
    if (crc_ready)
        return;
    uint32_t *t0 = crc_tab[0];
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++)
            c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
        t0[i] = c;
    }
    for (int k = 1; k < 8; k++) {
        const uint32_t *prev = crc_tab[k - 1];
        uint32_t *cur = crc_tab[k];
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = prev[i];
            cur[i] = (c >> 8) ^ t0[c & 0xffu];
        }
    }
    crc_ready = 1;
}

uint32_t rz_crc32_update(uint32_t c, const uint8_t *p, size_t n)
{
    if (!crc_ready)
        crc_init();
    const uint32_t *t0 = crc_tab[0], *t1 = crc_tab[1], *t2 = crc_tab[2], *t3 = crc_tab[3];
    const uint32_t *t4 = crc_tab[4], *t5 = crc_tab[5], *t6 = crc_tab[6], *t7 = crc_tab[7];
    while (n >= 8) {
        uint32_t lo = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                      ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        uint32_t hi = (uint32_t)p[4] | ((uint32_t)p[5] << 8) |
                      ((uint32_t)p[6] << 16) | ((uint32_t)p[7] << 24);
        uint32_t x = c ^ lo;
        c = t7[x & 0xffu] ^ t6[(x >> 8) & 0xffu] ^ t5[(x >> 16) & 0xffu] ^ t4[x >> 24] ^
            t3[hi & 0xffu] ^ t2[(hi >> 8) & 0xffu] ^ t1[(hi >> 16) & 0xffu] ^ t0[hi >> 24];
        p += 8;
        n -= 8;
    }
    while (n--)
        c = t0[(c ^ *p++) & 0xffu] ^ (c >> 8);
    return c;
}
