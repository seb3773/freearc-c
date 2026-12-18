#ifndef MP12_MPEG_H
#define MP12_MPEG_H
#include <stddef.h>
#include <stdint.h>

#ifndef MP12_API
#if defined(MP12_AMALGAM)
#define MP12_API static
#else
#define MP12_API
#endif
#endif

enum { MP12_MV_MPEG1 = 0, MP12_MV_MPEG2 = 1, MP12_MV_MPEG25 = 2 };

typedef struct mp12_hdr {
    uint32_t raw;
    int ver;
    int layer;
    int has_crc;
    int bitrate_index;
    int rate_index;
    int padding;
    int mode;
    int mode_ext;
    int bitrate;
    int sample_rate;
    int channels;
    int samples_per_frame;
    int slot_bytes;
    int frame_bytes;
} mp12_hdr;

typedef struct mp12_qclass {
    int levels;
    int bits;
} mp12_qclass;

typedef struct mp12_l12 {
    int layer, nch, sblimit, bound, table;
    int32_t alloc[2][32];
    int32_t scfsi[2][32];
    int32_t scf[2][32][3];
    int32_t smp[2][32][36];
    int end_bit;
    int crc_bits;
    int why;
    int odd_codes;
    int64_t crc_end;
} mp12_l12;

typedef struct mp12_seg {
    int kind; /* 0 raw, 1 Layer I/II frame */
    int64_t off;
    int64_t len;
} mp12_seg;

MP12_API int mp12_decode_header(uint32_t h, mp12_hdr *hd);
MP12_API uint32_t mp12_header_at(const uint8_t *d, size_t n, int64_t pos);
MP12_API int mp12_frame_length(const mp12_hdr *hd, int free_bytes);
MP12_API int mp12_min_frame(const mp12_hdr *hd);
MP12_API int mp12_same_stream(const mp12_hdr *a, const mp12_hdr *b);
MP12_API int mp12_mpeg_crc(uint32_t h, const uint8_t *d, size_t n, int64_t first, int bits);
MP12_API int mp12_alloc_bits(int table, int sb);
MP12_API mp12_qclass mp12_qclass_of(int table, int sb, int a);
MP12_API void mp12_l2_table(const mp12_hdr *hd, int64_t len, int *table, int *sblimit);
MP12_API int mp12_parse_l12(const uint8_t *d, size_t n, int64_t pos, int64_t len,
                           const mp12_hdr *hd, mp12_l12 *f);
MP12_API int mp12_write_l12(const mp12_l12 *f, uint8_t *dst, size_t cap, int64_t *nbits);
/* 0 ok, -1 out of memory. *out is malloc'd (may be NULL if *out_n == 0). */
MP12_API int mp12_scan(const uint8_t *d, size_t n, int minrun, mp12_seg **out, size_t *out_n);

#endif
