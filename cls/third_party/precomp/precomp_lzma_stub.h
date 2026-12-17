// On-the-fly LZMA2 is intentionally disabled. These symbols keep the
// unchanged call sites compiling. init_encoder_mt always fails.
#ifndef PRECOMP_LZMA_STUB_H
#define PRECOMP_LZMA_STUB_H

#include <stddef.h>
#include <stdint.h>

struct lzma_stream {
    const uint8_t* next_in;
    size_t avail_in;
    uint64_t total_in;
    uint8_t* next_out;
    size_t avail_out;
    uint64_t total_out;
};

#define LZMA_STREAM_INIT {0, 0, 0, 0, 0, 0}

enum lzma_ret {
    LZMA_OK = 0,
    LZMA_STREAM_END = 1,
    LZMA_NO_CHECK = 2,
    LZMA_UNSUPPORTED_CHECK = 3,
    LZMA_GET_CHECK = 4,
    LZMA_MEM_ERROR = 5,
    LZMA_MEMLIMIT_ERROR = 6,
    LZMA_FORMAT_ERROR = 7,
    LZMA_OPTIONS_ERROR = 8,
    LZMA_DATA_ERROR = 9,
    LZMA_BUF_ERROR = 10,
    LZMA_PROG_ERROR = 11
};

enum lzma_action {
    LZMA_RUN = 0,
    LZMA_SYNC_FLUSH = 1,
    LZMA_FULL_FLUSH = 2,
    LZMA_FINISH = 3
};

struct lzma_init_mt_extra_parameters {
    bool enable_filter_x86;
    bool enable_filter_powerpc;
    bool enable_filter_ia64;
    bool enable_filter_arm;
    bool enable_filter_armthumb;
    bool enable_filter_sparc;
    bool enable_filter_delta;
    int filter_delta_distance;
    int lc, lp, pb;
};

inline lzma_ret lzma_code(lzma_stream*, lzma_action) { return LZMA_PROG_ERROR; }
inline void lzma_end(lzma_stream*) {}
inline void lzma_get_progress(lzma_stream*, uint64_t* in_pos, uint64_t* out_pos) {
    if (in_pos) *in_pos = 0;
    if (out_pos) *out_pos = 0;
}

inline bool init_encoder_mt(lzma_stream*, int, uint64_t, uint64_t&, uint64_t&,
                            const lzma_init_mt_extra_parameters&) {
    return false;
}
inline bool init_decoder(lzma_stream*) { return false; }

#define LZMA_LC_DEFAULT 3
#define LZMA_LP_DEFAULT 0
#define LZMA_PB_DEFAULT 2
#define LZMA_LCLP_MIN 0
#define LZMA_LCLP_MAX 4
#define LZMA_PB_MIN 0
#define LZMA_PB_MAX 4
#define LZMA_DELTA_DIST_MIN 1
#define LZMA_DELTA_DIST_MAX 256
#define LZMA_FILTERS_MAX 4

#endif
