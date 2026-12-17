/*
 * tables.c - constant tables extracted from cls-unpackmp2-x64.dll.
 *
 * RVAs of the original tables are noted for traceability with the
 * disassembly documentation (see docs/ANALYSE.md).
 */
#include "um2_internal.h"

/* RVA 0xd43c: MPEG version -> LSF class (MPEG1 = 0, MPEG2 = 1, MPEG2.5 = 2) */
const uint8_t um2_lsf[4] = { 2, 3, 1, 0 };

/* RVA 0xd340: sample-rate pointer table; entries are at d570/d428/d500/d790 */
const uint32_t um2_sr[4][4] = {
    { 11025, 12000,  8000, 0 },   /* MPEG 2.5 (version 0) */
    {     0,     0,     0, 0 },   /* reserved (version 1) */
    { 22050, 24000, 16000, 0 },   /* MPEG 2   (version 2) */
    { 44100, 48000, 32000, 0 }    /* MPEG 1   (version 3) */
};

/* RVA 0xd750: Layer II bitrates for MPEG2/2.5 (kbit/s) */
const uint8_t um2_br_lsf[16] = {
    0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0
};

/* RVA 0xd360: Layer II bitrates for MPEG1 (kbit/s) */
const uint16_t um2_br_mpeg1[16] = {
    0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0
};

/* RVA 0xd3b0: frame-size factors indexed by version*4 + layer */
const uint16_t um2_factor[16] = {
    0, 576, 1152, 384,
    0,   0,    0,   0,
    0, 576, 1152, 384,
    0, 1152, 1152, 384
};

/* RVA 0xd3f8: padding divisors indexed by version (rounding bug preserved) */
const uint8_t um2_pad_div[4] = { 0, 8, 8, 32 };

/* RVA 0xd708: subband limit per allocation selector */
const uint8_t um2_sblimit[5] = { 27, 30, 8, 12, 30 };

/* RVA 0xd510: number of allocation bits per subband, 3 selector groups */
static const uint8_t nbal_group[3][30] = {
    { 4,4,4,4,4,4,4,4,4,4,4, 3,3,3,3,3,3,3,3,3,3,3,3, 2,2,2,2,2,2,2 },
    { 4,4, 3,3,3,3,3,3,3,3,3,3, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0 },
    { 4,4,4,4, 3,3,3,3,3,3,3, 2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2 }
};

/*
 * Allocation tables.  Each 16-bit entry is:
 *   high byte = number of bits per MPEG codeword
 *   low byte  = 0 for three separate codewords, non-zero for one grouped codeword
 * The values come from RVAs d580 (A), d5d0 (B), d5a0 (C),
 * d408 (D), d5b0 (E), d908 (F).
 *
 * Only the reachable code range is stored:
 *   A, B, D, E: 4-bit allocation codes (16 entries)
 *   C:          3-bit allocation codes (8 entries; overlapping data after
 *               entry 7 belongs to table E in the DLL image)
 *   F:          2-bit allocation codes (4 entries)
 */
static const uint16_t TBL_A[16] = {
    0, 0x0503, 0x0300, 0x0400, 0x0500, 0x0600, 0x0700, 0x0800,
    0x0900, 0x0A00, 0x0B00, 0x0C00, 0x0D00, 0x0E00, 0x0F00, 0x1000
};
static const uint16_t TBL_B[16] = {
    0, 0x0503, 0x0705, 0x0300, 0x0A09, 0x0400, 0x0500, 0x0600,
    0x0700, 0x0800, 0x0900, 0x0A00, 0x0B00, 0x0C00, 0x0D00, 0x1000
};
static const uint16_t TBL_C[8] = {
    0, 0x0503, 0x0705, 0x0300, 0x0A09, 0x0400, 0x0500, 0x1000
};
static const uint16_t TBL_D[16] = {
    0, 0x0503, 0x0705, 0x0A09, 0x0400, 0x0500, 0x0600, 0x0700,
    0x0800, 0x0900, 0x0A00, 0x0B00, 0x0C00, 0x0D00, 0x0E00, 0x0F00
};
static const uint16_t TBL_E[16] = {
    0, 0x0503, 0x0705, 0x0300, 0x0A09, 0x0400, 0x0500, 0x0600,
    0x0700, 0x0800, 0x0900, 0x0A00, 0x0B00, 0x0C00, 0x0D00, 0x0E00
};
static const uint16_t TBL_F[4] = {
    0, 0x0503, 0x0705, 0x1000
};

typedef struct {
    const uint16_t *values;
    unsigned count;
} alloc_table_def;

static const alloc_table_def alloc_tables[6] = {
    { TBL_A, 16 }, { TBL_B, 16 }, { TBL_C, 8 },
    { TBL_D, 16 }, { TBL_E, 16 }, { TBL_F, 4 }
};

/*
 * RVA 0x3fe50: allocation table pointer map, 3 groups of 30 subbands.
 * Values are indices into alloc_tables; -1 means unused (nbal == 0 there).
 * Group 0: A*3 + B*8 + C*12 + F*7
 * Group 1: D*12 + unused*18
 * Group 2: E*4 + D*26
 */
static const int8_t alloc_group[3][30] = {
    { 0,0,0, 1,1,1,1,1,1,1,1, 2,2,2,2,2,2,2,2,2,2,2,2, 5,5,5,5,5,5,5 },
    { 3,3,3,3,3,3,3,3,3,3,3,3, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1 },
    { 4,4,4,4, 3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3 }
};

uint16_t um2_alloc_entry(int selector, int sb, unsigned code)
{
    int group = selector >> 1;
    int idx;

    if (group < 0 || group > 2 || sb < 0 || sb >= 30)
        return 0;
    idx = alloc_group[group][sb];
    if (idx < 0 || code >= alloc_tables[idx].count)
        return 0;
    return alloc_tables[idx].values[code];
}

unsigned um2_nbal_entry(int selector, int sb)
{
    int group = selector >> 1;

    if (group < 0 || group > 2 || sb < 0 || sb >= 30)
        return 0;
    return nbal_group[group][sb];
}
