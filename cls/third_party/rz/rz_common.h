#ifndef RZ_COMMON_H
#define RZ_COMMON_H

#include <stddef.h>
#include <stdint.h>

/* CRC-32 (IEEE 802.3), slice-by-8 implementation shared by all modules. */
uint32_t rz_crc32_update(uint32_t c, const uint8_t *p, size_t n);

/* Small codec helpers shared by the encoder and decoder:
 * base/extra split tables, command-stream field packing and the
 * case-insensitive path comparison used for archive ordering. */

static const int BASE_BYTE[16] = {
    0, 1, 2, 4, 8, 0x10, 0x20, 0x40, 0x80, 0xC0, 0xE0, 0xF0, 0xF8, 0xFC, 0xFE, 0xFF
};
static const int BASE_WORD[32] = {
    0, 1, 2, 4, 8, 0x10, 0x20, 0x40, 0x80, 0x100, 0x200, 0x400, 0x800, 0x1000, 0x2000, 0x4000,
    0x8000, 0xC000, 0xE000, 0xF000, 0xF800, 0xFC00, 0xFE00, 0xFF00, 0xFF80, 0xFFC0, 0xFFE0, 0xFFF0,
    0xFFF8, 0xFFFC, 0xFFFE, 0xFFFF
};
static const int EXTRA_DWORD[32] = {
    31, 28, 26, 24, 22, 20, 18, 16, 14, 12, 10, 8, 6, 4, 2, 0,
    2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 31, 0
};
static const uint8_t TAB_BYTE[16] = {
    0, 0, 1, 2, 3, 4, 5, 6, 6, 5, 4, 3, 2, 1, 0, 0
};
static const uint8_t TAB_WORD[32] = {
    0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
    14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 0
};

static inline uint32_t cmd_shift_ref(uint32_t value) {
    if (value == 0)
        return 16;
    unsigned msb = 0;
    uint32_t v = value;
    while (v >>= 1)
        msb++;
    uint32_t ref = msb >= 5 ? msb - 5u : 0u;
    return ref < 16 ? 16 : ref;
}

static inline uint32_t cmd_pack_shift(uint64_t r15, uint32_t shift_ref) {
    uint32_t edi = 8;
    int cl = (int)shift_ref + 8;
    if ((int64_t)(r15 >> (unsigned)cl) > 0) {
        unsigned msb = 0;
        uint64_t t = r15;
        while (t >>= 1)
            msb++;
        edi = 64u - shift_ref - (msb ^ 0x3fu);
        if (edi > 16)
            edi = 16;
    }
    return edi;
}

static inline int ci_cmp(const char *a, const char *b) {
    for (;;) {
        unsigned char ca = (unsigned char)*a++, cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + 32);
        if (ca != cb) return ca < cb ? -1 : 1;
        if (!ca) return 0;
    }
}

#endif
