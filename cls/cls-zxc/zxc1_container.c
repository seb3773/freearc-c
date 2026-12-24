/* ZXC1 v1 stream encoder/decoder (hardened container with double CRC-32).
 * Streaming: fixed 12-byte header, 20-byte record headers, records of up to
 * b bytes (compressed as concatenated zxc blocks of at most 2 MiB), END record
 * with 64-bit total and cumulative CRC, then a 1-byte trailing-data probe.
 * Every negative callback code is propagated unchanged. */
#include "zxc1_format.h"

#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------- */
/* CLS I/O helpers: trickle-safe, exact propagation of negative codes          */
/* -------------------------------------------------------------------------- */

static int cls_write_all(CLS_CALLBACK cb, void *inst, const uint8_t *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        int want, r;
        if (chunk > (size_t)IO_SLICE)
            chunk = (size_t)IO_SLICE;
        want = (int)chunk;
        r = cb(inst, CLS_FULL_WRITE, (void *)(buf + off), want);
        if (r < 0)
            return r;
        if (r == 0 || r > want)
            return CLS_ERROR_WRITE;
        off += (size_t)r;
    }
    return CLS_OK;
}

/* Read exactly len bytes. EOF before len -> CLS_ERROR_BAD_COMPRESSED_DATA.
 * Any negative callback code is returned unchanged. */
static int cls_read_full(CLS_CALLBACK cb, void *inst, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        size_t chunk = len - got;
        int want, r;
        if (chunk > (size_t)IO_SLICE)
            chunk = (size_t)IO_SLICE;
        want = (int)chunk;
        r = cb(inst, CLS_FULL_READ, buf + got, want);
        if (r < 0)
            return r;
        if (r == 0)
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        if (r > want)
            return CLS_ERROR_READ;
        got += (size_t)r;
    }
    return CLS_OK;
}

/* Read up to len bytes (input side of compression). Returns 0..len or <0.
 * A short read is not EOF; the loop asks again until len or EOF (0). */
static int cls_read_upto(CLS_CALLBACK cb, void *inst, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        size_t chunk = len - got;
        int want, r;
        if (chunk > (size_t)IO_SLICE)
            chunk = (size_t)IO_SLICE;
        want = (int)chunk;
        r = cb(inst, CLS_FULL_READ, buf + got, want);
        if (r < 0)
            return r;
        if (r == 0)
            break;
        if (r > want)
            return CLS_ERROR_READ;
        got += (size_t)r;
    }
    return (int)got;
}

/* -------------------------------------------------------------------------- */
/* ZXC1 v1 container                                                          */
/* -------------------------------------------------------------------------- */

static int write_stream_header(CLS_CALLBACK cb, void *inst)
{
    uint8_t h[12];
    memcpy(h, ZXC1_MAGIC, 4);
    h[4] = (uint8_t)ZXC1_VERSION; /* version */
    h[5] = 0;                     /* flags */
    h[6] = 0;                     /* reserved[0] */
    h[7] = 0;                     /* reserved[1] */
    zxc1_wr_u32(h + 8, zxc1_crc32_buf(h, 8));
    return cls_write_all(cb, inst, h, sizeof(h));
}

static void put_rec_header(uint8_t h[20], uint8_t kind, uint32_t raw_len, uint32_t pay_len,
                           uint32_t raw_crc, uint32_t pay_crc)
{
    h[0] = kind;
    h[1] = 0;
    h[2] = 0;
    h[3] = 0;
    zxc1_wr_u32(h + 4, raw_len);
    zxc1_wr_u32(h + 8, pay_len);
    zxc1_wr_u32(h + 12, raw_crc);
    zxc1_wr_u32(h + 16, pay_crc);
}

int zxc1_compress_stream(CLS_CALLBACK cb, void *inst, const ZxcOpts *o)
{
    uint8_t *raw = NULL, *pay = NULL;
    uint8_t rh[20];
    zxc_cctx *cctx = NULL;
    uint64_t total = 0;
    uint32_t crc_state = 0xFFFFFFFFu;
    uint32_t bparam;
    uint64_t nseg, pay_cap;
    int rc;

    if (o->block < MIN_BLOCK || o->block > MAX_BLOCK || o->level < 1 || o->level > 7)
        return CLS_ERROR_INVALID_COMPRESSOR;
    bparam = zxc1_block_param(o);
    nseg = ((uint64_t)o->block + SEG_MAX - 1ULL) / SEG_MAX;
    pay_cap = (uint64_t)o->block + nseg * 96ULL + 64ULL;

    raw = (uint8_t *)malloc((size_t)o->block);
    pay = (uint8_t *)malloc((size_t)pay_cap);
    cctx = zxc_create_cctx();
    if (!raw || !pay || !cctx) {
        rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto done;
    }
    if (zxc_cctx_set_param(cctx, ZXC_C_BLOCK_SIZE, (int64_t)bparam) != ZXC_OK ||
        zxc_cctx_set_param(cctx, ZXC_C_LEVEL, (int64_t)o->level) != ZXC_OK ||
        zxc_cctx_set_param(cctx, ZXC_C_CHECKSUM, (int64_t)o->chk) != ZXC_OK) {
        rc = CLS_ERROR_GENERAL;
        goto done;
    }

    rc = write_stream_header(cb, inst);
    if (rc != CLS_OK)
        goto done;

    for (;;) {
        int n = cls_read_upto(cb, inst, raw, (size_t)o->block);
        uint32_t raw_len, raw_crc;
        uint32_t off = 0;
        size_t pos = 0;
        int fallback = 0;

        if (n < 0) {
            rc = n;
            goto done;
        }
        if (n == 0)
            break;
        raw_len = (uint32_t)n;
        raw_crc = zxc1_crc32_buf(raw, raw_len);

        while (off < raw_len) {
            uint32_t seg = raw_len - off;
            size_t bound;
            int64_t cs;

            if (seg > SEG_MAX)
                seg = SEG_MAX;
            bound = zxc_compress_block_bound((size_t)seg);
            if (bound == 0 || (uint64_t)pos + (uint64_t)bound > pay_cap) {
                fallback = 1;
                break;
            }
            cs = zxc_compress_block(cctx, raw + off, (size_t)seg, pay + pos,
                                    (size_t)(pay_cap - (uint64_t)pos));
            if (cs < 0) {
                if (cs == ZXC_ERROR_MEMORY) {
                    rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
                    goto done;
                }
                fallback = 1;
                break;
            }
            if (cs == 0 || (uint64_t)cs > pay_cap - (uint64_t)pos) {
                fallback = 1;
                break;
            }
            pos += (size_t)cs;
            off += seg;
        }

        if (!fallback && pos > 0 && pos < (size_t)raw_len && pos <= (size_t)UINT32_MAX) {
            uint32_t pay_len = (uint32_t)pos;
            uint32_t pay_crc = zxc1_crc32_buf(pay, pay_len);
            put_rec_header(rh, (uint8_t)REC_ZXC, raw_len, pay_len, raw_crc, pay_crc);
            rc = cls_write_all(cb, inst, rh, sizeof(rh));
            if (rc == CLS_OK)
                rc = cls_write_all(cb, inst, pay, (size_t)pay_len);
        } else {
            put_rec_header(rh, (uint8_t)REC_RAW, raw_len, raw_len, raw_crc, raw_crc);
            rc = cls_write_all(cb, inst, rh, sizeof(rh));
            if (rc == CLS_OK)
                rc = cls_write_all(cb, inst, raw, (size_t)raw_len);
        }
        if (rc != CLS_OK)
            goto done;

        total += (uint64_t)raw_len;
        crc_state = zxc1_crc32_update(crc_state, raw, (size_t)raw_len);
    }

    put_rec_header(rh, (uint8_t)REC_END, (uint32_t)(total & 0xFFFFFFFFu),
                   (uint32_t)((total >> 32) & 0xFFFFFFFFu), crc_state ^ 0xFFFFFFFFu, 0u);
    rc = cls_write_all(cb, inst, rh, sizeof(rh));

done:
    if (cctx)
        zxc_free_cctx(cctx);
    free(pay);
    free(raw);
    return rc;
}

/* Walk the ZXC blocks of a record payload to determine whether they carry the
 * optional 4-byte rapidhash checksum (chk=1), using the fixed segment layout:
 * every block except the last decodes to SEG_MAX bytes. The walk is fully
 * bounds-checked; the real ZXC decoder validates headers and data afterwards. */
static int zxc_walk_payload(const uint8_t *pay, uint32_t pay_len, uint32_t raw_len, int *out_chk)
{
    int pass;
    for (pass = 0; pass < 2; pass++) {
        int chk = (pass == 0) ? 1 : 0;
        uint32_t rem = raw_len;
        size_t pos = 0;
        int ok = 1;

        while (rem > 0) {
            const uint8_t *p;
            uint8_t type;
            uint32_t comp;
            size_t total;
            uint32_t seg = rem > SEG_MAX ? SEG_MAX : rem;

            if ((size_t)pay_len - pos < 8u) {
                ok = 0;
                break;
            }
            p = pay + pos;
            type = p[0];
            if ((p[1] | p[2]) != 0 || (type != 0 && type != 1 && type != 2)) {
                ok = 0;
                break;
            }
            comp = zxc1_rd_u32(p + 3);
            if (comp == 0 || (uint64_t)comp > (uint64_t)seg) {
                ok = 0;
                break;
            }
            total = 8u + (size_t)comp + (chk ? 4u : 0u);
            if (total > (size_t)pay_len - pos) {
                ok = 0;
                break;
            }
            pos += total;
            rem -= seg;
        }
        if (ok && pos == (size_t)pay_len) {
            *out_chk = chk;
            return 1;
        }
    }
    return 0;
}

static int ensure_buf(uint8_t **buf, size_t *cap, size_t need)
{
    uint8_t *nb;
    if (*cap >= need)
        return CLS_OK;
    nb = (uint8_t *)realloc(*buf, need);
    if (!nb)
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
    *buf = nb;
    *cap = need;
    return CLS_OK;
}

static int decode_raw_record(CLS_CALLBACK cb, void *inst, uint8_t **pay, size_t *pay_cap,
                             uint32_t raw_len, uint32_t pay_len, uint32_t raw_crc, uint32_t pay_crc)
{
    int rc;
    if (raw_len == 0 || raw_len > MAX_BLOCK || pay_len != raw_len || raw_crc != pay_crc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    rc = ensure_buf(pay, pay_cap, (size_t)raw_len);
    if (rc != CLS_OK)
        return rc;
    rc = cls_read_full(cb, inst, *pay, (size_t)raw_len);
    if (rc != CLS_OK)
        return rc;
    if (zxc1_crc32_buf(*pay, (size_t)raw_len) != raw_crc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    return cls_write_all(cb, inst, *pay, (size_t)raw_len);
}

static int decode_zxc_record(CLS_CALLBACK cb, void *inst, zxc_dctx **dctxp,
                             uint8_t **pay, size_t *pay_cap,
                             uint8_t **raw, size_t *raw_cap,
                             uint32_t raw_len, uint32_t pay_len, uint32_t raw_crc, uint32_t pay_crc)
{
    int chk = 0;
    uint32_t src_off = 0, dst_off = 0, rem;
    int rc;

    if (raw_len == 0 || raw_len > MAX_BLOCK)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (pay_len < 8u || pay_len > raw_len)
        return CLS_ERROR_BAD_COMPRESSED_DATA;

    rc = ensure_buf(pay, pay_cap, (size_t)pay_len);
    if (rc != CLS_OK)
        return rc;
    rc = cls_read_full(cb, inst, *pay, (size_t)pay_len);
    if (rc != CLS_OK)
        return rc;
    /* Gate: payload CRC-32 is checked before any ZXC decoder call. */
    if (zxc1_crc32_buf(*pay, (size_t)pay_len) != pay_crc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;

    if (!zxc_walk_payload(*pay, pay_len, raw_len, &chk))
        return CLS_ERROR_BAD_COMPRESSED_DATA;

    rc = ensure_buf(raw, raw_cap, (size_t)raw_len);
    if (rc != CLS_OK)
        return rc;

    if (!*dctxp) {
        *dctxp = zxc_create_dctx();
        if (!*dctxp)
            return CLS_ERROR_NOT_ENOUGH_MEMORY;
    }
    if (zxc_dctx_set_param(*dctxp, ZXC_D_CHECKSUM, chk ? 1 : 0) != ZXC_OK)
        return CLS_ERROR_GENERAL;

    rem = raw_len;
    while (rem > 0) {
        uint32_t seg = rem > SEG_MAX ? SEG_MAX : rem;
        uint32_t comp;
        size_t block_bytes;
        int64_t ds;

        if ((size_t)pay_len - src_off < 8u)
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        comp = zxc1_rd_u32(*pay + src_off + 3);
        block_bytes = 8u + (size_t)comp + (chk ? 4u : 0u);
        if (comp == 0 || (uint64_t)comp > (uint64_t)seg ||
            block_bytes > (size_t)pay_len - src_off)
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        ds = zxc_decompress_block_safe(*dctxp, *pay + src_off, block_bytes,
                                       *raw + dst_off, (size_t)seg);
        if (ds < 0) {
            if (ds == ZXC_ERROR_MEMORY)
                return CLS_ERROR_NOT_ENOUGH_MEMORY;
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        }
        if ((uint64_t)ds != (uint64_t)seg)
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        src_off += (uint32_t)block_bytes;
        dst_off += seg;
        rem -= seg;
    }
    if (src_off != pay_len)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (zxc1_crc32_buf(*raw, (size_t)raw_len) != raw_crc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    return cls_write_all(cb, inst, *raw, (size_t)raw_len);
}

int zxc1_decompress_stream(CLS_CALLBACK cb, void *inst)
{
    uint8_t hdr[12];
    uint8_t *pay = NULL, *raw = NULL;
    size_t pay_cap = 0, raw_cap = 0;
    zxc_dctx *dctx = NULL;
    uint64_t total = 0;
    uint32_t crc_state = 0xFFFFFFFFu;
    int rc;

    rc = cls_read_full(cb, inst, hdr, sizeof(hdr));
    if (rc != CLS_OK)
        return rc;
    if (memcmp(hdr, ZXC1_MAGIC, 4) != 0 || hdr[4] != (uint8_t)ZXC1_VERSION ||
        hdr[5] != 0 || hdr[6] != 0 || hdr[7] != 0 ||
        zxc1_rd_u32(hdr + 8) != zxc1_crc32_buf(hdr, 8))
        return CLS_ERROR_BAD_COMPRESSED_DATA;

    for (;;) {
        uint8_t rh[20];
        uint8_t kind;
        uint32_t raw_len, pay_len, raw_crc, pay_crc;

        rc = cls_read_full(cb, inst, rh, sizeof(rh));
        if (rc != CLS_OK)
            goto done;
        kind = rh[0];
        if (rh[1] != 0 || rh[2] != 0 || rh[3] != 0) {
            rc = CLS_ERROR_BAD_COMPRESSED_DATA;
            goto done;
        }
        raw_len = zxc1_rd_u32(rh + 4);
        pay_len = zxc1_rd_u32(rh + 8);
        raw_crc = zxc1_rd_u32(rh + 12);
        pay_crc = zxc1_rd_u32(rh + 16);

        if (kind == (uint8_t)REC_END) {
            uint8_t extra;
            int pr;
            if (pay_crc != 0 ||
                ((uint64_t)raw_len | ((uint64_t)pay_len << 32)) != total ||
                raw_crc != (crc_state ^ 0xFFFFFFFFu)) {
                rc = CLS_ERROR_BAD_COMPRESSED_DATA;
                goto done;
            }
            pr = cb(inst, CLS_PARTIAL_READ, &extra, 1);
            if (pr == CLS_ERROR_NOT_IMPLEMENTED)
                pr = cb(inst, CLS_FULL_READ, &extra, 1);
            if (pr < 0) {
                rc = pr;
                goto done;
            }
            rc = (pr > 0) ? CLS_ERROR_BAD_COMPRESSED_DATA : CLS_OK;
            goto done;
        }
        if (kind == (uint8_t)REC_RAW) {
            rc = decode_raw_record(cb, inst, &pay, &pay_cap, raw_len, pay_len, raw_crc, pay_crc);
            if (rc != CLS_OK)
                goto done;
            total += (uint64_t)raw_len;
            crc_state = zxc1_crc32_update(crc_state, pay, (size_t)raw_len);
        } else if (kind == (uint8_t)REC_ZXC) {
            rc = decode_zxc_record(cb, inst, &dctx, &pay, &pay_cap, &raw, &raw_cap,
                                   raw_len, pay_len, raw_crc, pay_crc);
            if (rc != CLS_OK)
                goto done;
            total += (uint64_t)raw_len;
            crc_state = zxc1_crc32_update(crc_state, raw, (size_t)raw_len);
        } else {
            rc = CLS_ERROR_BAD_COMPRESSED_DATA;
            goto done;
        }
    }

done:
    if (dctx)
        zxc_free_dctx(dctx);
    free(pay);
    free(raw);
    return rc;
}
