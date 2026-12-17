/*
 * um2_internal.h - internal definitions for the unpackmp2 engine port.
 */
#ifndef UM2_INTERNAL_H
#define UM2_INTERNAL_H

#include "um2.h"

#define UM2_FRAME_BUF       0x700u   /* fixed frame buffer size in the original DLL */
#define UM2_MAX_FILLER      0x200u   /* "Frame padding exceeded" threshold         */

typedef struct {
    uint32_t hdr;                 /* 32-bit header value (little-endian bytes in buf) */
    uint8_t  buf[UM2_FRAME_BUF];
    uint32_t bitpos;

    uint16_t bitwidth[2][30];     /* high byte = bits per codeword, low = group flag */
    uint8_t  alloc[2][30];
    uint8_t  scfsi[2][30];
    uint8_t  sf[2][3][30];
    uint16_t samples[2][36][30];
    uint8_t  filler[UM2_MAX_FILLER];
    uint32_t filler_size;

    uint32_t sr;
    uint32_t frame_size;
    uint32_t bitrate;
    int lsf;
    int mode;
    int mode_ext;
    int flag;                     /* header bit 16: MPEG private bit, not CRC flag */
    int channels;
    int selector;
    int sblimit;
    int bound;
} um2_frame;

/* Shared frame traversal helpers (keeps parse/rebuild/block codec in sync). */
static inline int um2_subband_channels(const um2_frame *fr, int sb)
{
    return (sb < fr->bound) ? 2 : 1;
}

static inline int um2_sf_present(const um2_frame *fr, int ch, int sb)
{
    return (fr->bitwidth[ch][sb] >> 8) != 0;
}

static inline unsigned um2_sample_bits(const um2_frame *fr, int ch, int sb)
{
    return fr->bitwidth[ch][sb] >> 8;
}

static inline int um2_sample_grouped(const um2_frame *fr, int ch, int sb)
{
    return (fr->bitwidth[ch][sb] & 0xffu) != 0;
}

/* Shared scfsi/scalefactor mapping (DLL quirk: 2 -> sf0, 3 -> sf0+sf1). */
unsigned um2_sf_extra_count(unsigned scfsi);
unsigned um2_sf_extra_slot(unsigned scfsi, unsigned index);

/* tables.c */
extern const uint8_t  um2_lsf[4];
extern const uint32_t um2_sr[4][4];
extern const uint8_t  um2_br_lsf[16];
extern const uint16_t um2_br_mpeg1[16];
extern const uint16_t um2_factor[16];
extern const uint8_t  um2_pad_div[4];
extern const uint8_t  um2_sblimit[5];

uint16_t um2_alloc_entry(int selector, int sb, unsigned code);
unsigned um2_nbal_entry(int selector, int sb);

/* mp2.c */
int      um2_header_valid(const uint8_t hdr[4]);
uint32_t um2_calc_frame_size(uint32_t hdr);
void     um2_frame_set_header(um2_frame *fr, const uint8_t hdr[4]);
int      um2_frame_parse(um2_frame *fr);
int      um2_frame_rebuild(um2_frame *fr);
uint16_t um2_frame_crc(const um2_frame *fr);

/* Shared error helpers (error.c). */
void um2_set_error(char *err, size_t err_cap, const char *fmt, ...);
void um2_clear_error(char *err, size_t err_cap);

static inline uint32_t um2_rd32le(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

#endif /* UM2_INTERNAL_H */
