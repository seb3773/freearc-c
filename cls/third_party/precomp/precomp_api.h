// In-memory entry points. Precomp never sees a host FILE* or a disk path.
#ifndef PRECOMP_API_H
#define PRECOMP_API_H

#include <stddef.h>
#include <stdint.h>
#include <vector>

enum PrecompStatus {
    PRECOMP_OK = 0,
    PRECOMP_ERROR = 1,
    PRECOMP_BAD_DATA = 2,
    PRECOMP_NOMEM = 3
};

struct PrecompOptions {
    bool fast;
    bool intense;
    bool brute;
    int depth;
    unsigned min_ident;
    bool pdf;
    bool zip;
    bool gzip;
    bool png;
    bool gif;
    bool jpg;
    bool mp3;
    bool swf;
    bool bzip2;
    bool base64;
    bool brunsli;
    bool packjpg;
    bool mjpeg;
    bool brotli;
    bool prog_only;
    bool pdf_bmp;
};

PrecompOptions precomp_default_options();

// out receives the PCF byte stream. anything_compressed is false when the
// scan recompressed nothing (same meaning as the CLI status
// RETURN_NOTHING_DECOMPRESSED).
PrecompStatus precompress_memory(const uint8_t* in, size_t in_size,
                                  std::vector<uint8_t>& out,
                                  const PrecompOptions& opts,
                                  bool& anything_compressed);

PrecompStatus decompress_memory(const uint8_t* in, size_t in_size,
                                 std::vector<uint8_t>& out,
                                 size_t max_output = 0);

void precomp_reset_state();

#endif
