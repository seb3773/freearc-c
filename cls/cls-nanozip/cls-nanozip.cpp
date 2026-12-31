// cls-nanozip.cpp -- FreeArc CLS v0.10 plugin exposing the NanoZip engines
// (lzpf, lzhd/lzhds, optimum1/2, CM) fully in-process (no external binary, no
// temporary files).
//
// Stream framing (NZPK v1, multi-chunk):
//   Header (16 bytes):
//     "NZPK" | version=1 | mode(0..6) | flags=0 | reserved=0 |
//     block_size u32 (chunk streaming size) | reserved2 u32 = 0
//   Records, repeated until the EOF record:
//     type u8 (1=chunk, 0=EOF) | flags u8 (bit0=STORED, other bits reserved 0) |
//     reserved u16 = 0 | raw_size u32 | comp_size u32 | crc32 u32 |
//     payload[comp_size]
//   EOF record: 16 zero bytes. Trailing bytes after it are rejected.
//
// All state inside the NanoZip engines is global, so the DLL serializes every
// operation with a lightweight OS mutex and declares CLS_THREAD_SAFE = 0.
#include "cls.h"
#include "nz_cls_codec.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <stdexcept>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif

#ifdef _WIN32
#define CLS_NZ_EXPORT __declspec(dllexport)
#else
#define CLS_NZ_EXPORT __attribute__((visibility("default")))
#endif

namespace {

using u8  = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

constexpr u32 kHeaderSize = 16;
constexpr u32 kRecordHeaderSize = 16;
constexpr u32 kDefaultMemBytes = 128u << 20;
constexpr u32 kDefaultChunkBytes = 16u << 20;
constexpr u32 kStoreMargin = 16;

// ---------------------------------------------------------------------------
// Lightweight OS mutex (no <mutex>/<thread>: Win64 MinGW uses win32 threads).
// ---------------------------------------------------------------------------
#if defined(_WIN32)
CRITICAL_SECTION g_mutex;
volatile LONG g_mutex_state = 0;

void lock_global() {
    if (InterlockedCompareExchange(&g_mutex_state, 1, 0) == 0) {
        InitializeCriticalSection(&g_mutex);
        InterlockedExchange(&g_mutex_state, 2);
    } else {
        while (g_mutex_state != 2) SwitchToThread();
    }
    EnterCriticalSection(&g_mutex);
}
void unlock_global() { LeaveCriticalSection(&g_mutex); }
#else
pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
void lock_global() { pthread_mutex_lock(&g_mutex); }
void unlock_global() { pthread_mutex_unlock(&g_mutex); }
#endif

struct MutexGuard {
    MutexGuard() { lock_global(); }
    ~MutexGuard() { unlock_global(); }
};

// ---------------------------------------------------------------------------
// One-time engine initialization (under MutexGuard).
// ---------------------------------------------------------------------------
bool g_engine_ready = false;

void ensure_ready() {
    if (!g_engine_ready) {
        nz_cls::init();
        g_engine_ready = true;
    }
}

inline void put_le32(u8* dst, u32 v) {
    dst[0] = static_cast<u8>(v);
    dst[1] = static_cast<u8>(v >> 8);
    dst[2] = static_cast<u8>(v >> 16);
    dst[3] = static_cast<u8>(v >> 24);
}
inline u32 get_le32(const u8* src) {
    return static_cast<u32>(src[0]) | (static_cast<u32>(src[1]) << 8) |
           (static_cast<u32>(src[2]) << 16) | (static_cast<u32>(src[3]) << 24);
}

// ---------------------------------------------------------------------------
// Parameters
// ---------------------------------------------------------------------------
struct Options {
    u8 mode = nz_cls::kModeO;
    u32 mem = kDefaultMemBytes;
    u32 chunk = kDefaultChunkBytes;
};

int mode_from_char(char c) {
    switch (c) {
        case 'f': return nz_cls::kModeF;
        case 'F': return nz_cls::kModeFBig;
        case 'd': return nz_cls::kModeD;
        case 'D': return nz_cls::kModeDBig;
        case 'o': return nz_cls::kModeO;
        case 'O': return nz_cls::kModeOBig;
        case 'c': return nz_cls::kModeC;
        default:  return -1;
    }
}

char mode_to_char(u8 mode) {
    static const char kChars[7] = {'f', 'F', 'd', 'D', 'o', 'O', 'c'};
    return mode < 7u ? kChars[mode] : 'o';
}

bool parse_size(const char* s, u32& out) {
    if (!s || *s < '0' || *s > '9') return false;
    u64 v = 0;
    const char* p = s;
    while (*p >= '0' && *p <= '9') {
        const u64 d = static_cast<u64>(*p - '0');
        if (v > (0xFFFFFFFFull - d) / 10u) return false;
        v = v * 10u + d;
        ++p;
    }
    u64 mul = 1u;
    if (*p != '\0') {
        char c = *p;
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c == 'k') mul = 1024ull;
        else if (c == 'm') mul = 1024ull * 1024u;
        else if (c == 'g') mul = 1024ull * 1024u * 1024u;
        else return false;
        ++p;
        if (*p == 'b' || *p == 'B') ++p;
        if (*p != '\0') return false;
    }
    if (v > 0xFFFFFFFFull / mul) return false;
    const u64 bytes = v * mul;
    if (bytes > 0xFFFFFFFFull) return false;
    out = static_cast<u32>(bytes);
    return true;
}

bool is_sep(char c) { return c == ':' || c == ','; }

bool parse_options(const char* params, Options& opt) {
    opt = Options();
    if (!params) return true;
    if (*params == '\0') return true;
    const char* p = params;
    while (*p != '\0') {
        const char* start = p;
        while (*p != '\0' && !is_sep(*p)) ++p;
        const std::size_t len = static_cast<std::size_t>(p - start);
        if (len == 0u) return false;
        if (*p != '\0') {
            ++p;
            if (*p == '\0') return false;  // reject trailing/empty separators
        }

        char tok[64];
        if (len >= sizeof(tok)) return false;
        std::memcpy(tok, start, len);
        tok[len] = '\0';

        if (tok[0] == 'm' && tok[1] == '=' && tok[2] != '\0') {
            const char* val = tok + 2;
            if (val[0] >= '0' && val[0] <= '9') {
                u32 v = 0;
                if (!parse_size(val, v) || v < nz_cls::kMinMemBytes || v > nz_cls::kMaxMemBytes)
                    return false;
                opt.mem = v;
            } else if (val[1] == '\0') {
                const int m = mode_from_char(val[0]);
                if (m < 0) return false;
                opt.mode = static_cast<u8>(m);
            } else {
                return false;
            }
        } else if (std::strncmp(tok, "mem=", 4) == 0) {
            u32 v = 0;
            if (!parse_size(tok + 4, v) || v < nz_cls::kMinMemBytes || v > nz_cls::kMaxMemBytes)
                return false;
            opt.mem = v;
        } else if (std::strncmp(tok, "b=", 2) == 0) {
            u32 v = 0;
            if (!parse_size(tok + 2, v) || v < nz_cls::kMinChunkBytes ||
                v > nz_cls::kMaxChunkBytes)
                return false;
            opt.chunk = v;
        } else if (std::strncmp(tok, "mode=", 5) == 0) {
            if (tok[5] == '\0' || tok[6] != '\0') return false;
            const int m = mode_from_char(tok[5]);
            if (m < 0) return false;
            opt.mode = static_cast<u8>(m);
        } else if (tok[0] == '-' && tok[1] == 'c' && tok[2] != '\0' && tok[3] == '\0') {
            const int m = mode_from_char(tok[2]);
            if (m < 0) return false;
            opt.mode = static_cast<u8>(m);
        } else if (tok[1] == '\0') {
            const int m = mode_from_char(tok[0]);
            if (m < 0) return false;
            opt.mode = static_cast<u8>(m);
        } else {
            return false;
        }
    }
    return true;
}

int get_params(CLS_CALLBACK callback, void* instance, char* buf, int bufsize) {
    buf[0] = '\0';
    const int rc = callback(instance, CLS_GET_PARAMSTR, buf, bufsize);
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
    buf[bufsize - 1] = '\0';
    return CLS_OK;
}

// ---------------------------------------------------------------------------
// CLS I/O helpers
// ---------------------------------------------------------------------------
int read_up_to(CLS_CALLBACK callback, void* instance, u8* dst, std::size_t need,
               std::size_t* got) {
    std::size_t total = 0;
    while (total < need) {
        const std::size_t left = need - total;
        const int want = left > (1u << 20) ? static_cast<int>(1u << 20) : static_cast<int>(left);
        const int r = callback(instance, CLS_PARTIAL_READ, dst + total, want);
        if (r < 0) {
            *got = total;
            return r;
        }
        if (r == 0) break;
        if (static_cast<std::size_t>(r) > static_cast<std::size_t>(want)) {
            *got = total;
            return CLS_ERROR_READ;
        }
        total += static_cast<std::size_t>(r);
    }
    *got = total;
    return CLS_OK;
}

// Returns CLS_OK with *ok=true if all `need` bytes were read; *ok=false on EOF
// before `need` bytes (truncation). Negative callback errors propagate.
int read_exact_incremental(CLS_CALLBACK callback, void* instance,
                           std::vector<u8>& dst, std::size_t need, bool* ok) {
    dst.clear();
    *ok = false;
    std::size_t cap = (need < 65536u) ? need : 65536u;
    if (cap == 0u) {
        *ok = true;
        return CLS_OK;
    }
    dst.reserve(cap);
    std::size_t got = 0u;
    while (got < need) {
        if (got == dst.capacity()) {
            std::size_t ncap = (dst.capacity() > need / 2u) ? need : dst.capacity() * 2u;
            dst.reserve(ncap);
        }
        std::size_t want = need - got;
        std::size_t space = dst.capacity() - got;
        if (want > space) want = space;
        if (want > 65536u) want = 65536u;
        dst.resize(got + want);
        const int r = callback(instance, CLS_PARTIAL_READ, dst.data() + got,
                               static_cast<int>(want));
        if (r < 0) {
            dst.resize(got);
            return r;
        }
        if (r == 0) {
            dst.resize(got);
            return CLS_OK;
        }
        got += static_cast<std::size_t>(r);
        dst.resize(got);
    }
    *ok = true;
    return CLS_OK;
}

int read_exact(CLS_CALLBACK callback, void* instance, u8* dst, std::size_t need, bool* ok) {
    std::size_t got = 0;
    const int rc = read_up_to(callback, instance, dst, need, &got);
    if (rc != CLS_OK) {
        *ok = false;
        return rc;
    }
    *ok = (got == need);
    return CLS_OK;
}

int write_all(CLS_CALLBACK callback, void* instance, const u8* src, std::size_t len) {
    std::size_t off = 0;
    while (off < len) {
        const std::size_t left = len - off;
        const int chunk = left > (1u << 20) ? static_cast<int>(1u << 20) : static_cast<int>(left);
        const int w = callback(instance, CLS_FULL_WRITE,
                               const_cast<u8*>(src + off), chunk);
        if (w != chunk) return w < 0 ? w : CLS_ERROR_WRITE;
        off += static_cast<std::size_t>(chunk);
    }
    return CLS_OK;
}

// Re-throw the active exception and map it to a CLS status code.
int translate_exception(int fallback) noexcept {
    try {
        throw;
    } catch (const std::bad_alloc&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
    } catch (const std::length_error&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
    } catch (...) {
        return fallback;
    }
}

// ---------------------------------------------------------------------------
// Compress / decompress
// ---------------------------------------------------------------------------
int do_compress(CLS_CALLBACK callback, void* instance) {
    char param_str[CLS_MAX_PARAMSTR_SIZE];
    int rc = get_params(callback, instance, param_str, static_cast<int>(sizeof(param_str)));
    if (rc != CLS_OK) return rc;
    Options opt;
    if (!parse_options(param_str, opt)) return CLS_ERROR_INVALID_COMPRESSOR;

    try {
        u8 hdr[kHeaderSize];
        std::memset(hdr, 0, sizeof(hdr));
        std::memcpy(hdr, "NZPK", 4);
        hdr[4] = 1u;
        hdr[5] = opt.mode;
        put_le32(hdr + 8, opt.chunk);
        rc = write_all(callback, instance, hdr, sizeof(hdr));
        if (rc != CLS_OK) return rc;

        std::vector<u8> inbuf;
        inbuf.resize(opt.chunk);
        std::vector<u8> payload;

        for (;;) {
            std::size_t got = 0;
            rc = read_up_to(callback, instance, inbuf.data(), opt.chunk, &got);
            if (rc != CLS_OK) return rc;
            if (got == 0u) break;
            const u32 n = static_cast<u32>(got);
            const u32 crc = nz_cls::crc32(inbuf.data(), got);

            bool stored = true;
            u32 comp_size = n;
            if (n >= 64u) {
                if (!nz_cls::compress_chunk(opt.mode, inbuf.data(), n, opt.mem, payload))
                    return CLS_ERROR_GENERAL;
                if (!payload.empty() && payload.size() + kStoreMargin < n) {
                    stored = false;
                    comp_size = static_cast<u32>(payload.size());
                }
            }

            u8 rec[kRecordHeaderSize];
            std::memset(rec, 0, sizeof(rec));
            rec[0] = 1u;
            rec[1] = stored ? 1u : 0u;
            put_le32(rec + 4, n);
            put_le32(rec + 8, comp_size);
            put_le32(rec + 12, crc);
            rc = write_all(callback, instance, rec, sizeof(rec));
            if (rc != CLS_OK) return rc;
            if (stored) {
                rc = write_all(callback, instance, inbuf.data(), n);
            } else {
                rc = write_all(callback, instance, payload.data(), comp_size);
            }
            if (rc != CLS_OK) return rc;
        }

        u8 eof[kRecordHeaderSize];
        std::memset(eof, 0, sizeof(eof));
        return write_all(callback, instance, eof, sizeof(eof));
    } catch (...) {
        return translate_exception(CLS_ERROR_GENERAL);
    }
}

int do_decompress(CLS_CALLBACK callback, void* instance) {
    try {
        u8 hdr[kHeaderSize];
        bool ok = false;
        int rc = read_exact(callback, instance, hdr, sizeof(hdr), &ok);
        if (rc != CLS_OK) return rc;
        if (!ok) return CLS_ERROR_BAD_COMPRESSED_DATA;
        if (std::memcmp(hdr, "NZPK", 4) != 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
        if (hdr[4] != 1u) return CLS_ERROR_BAD_COMPRESSED_DATA;
        const u8 mode = hdr[5];
        if (mode > nz_cls::kModeC) return CLS_ERROR_BAD_COMPRESSED_DATA;
        if (hdr[6] != 0u || hdr[7] != 0u) return CLS_ERROR_BAD_COMPRESSED_DATA;
        const u32 block_size = get_le32(hdr + 8);
        if (block_size < nz_cls::kMinChunkBytes || block_size > nz_cls::kMaxChunkBytes)
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        if (get_le32(hdr + 12) != 0u) return CLS_ERROR_BAD_COMPRESSED_DATA;

        std::vector<u8> payload, out;
        for (;;) {
            u8 rec[kRecordHeaderSize];
            rc = read_exact(callback, instance, rec, sizeof(rec), &ok);
            if (rc != CLS_OK) return rc;
            if (!ok) return CLS_ERROR_BAD_COMPRESSED_DATA;
            const u8 type = rec[0];
            const u8 flags = rec[1];
            const u16 reserved = static_cast<u16>(rec[2]) | (static_cast<u16>(rec[3]) << 8);
            const u32 raw_size = get_le32(rec + 4);
            const u32 comp_size = get_le32(rec + 8);
            const u32 crc = get_le32(rec + 12);

            if (type == 0u) {
                if (flags != 0u || reserved != 0u || raw_size != 0u || comp_size != 0u || crc != 0u)
                    return CLS_ERROR_BAD_COMPRESSED_DATA;
                u8 extra = 0;
                const int r = callback(instance, CLS_PARTIAL_READ, &extra, 1);
                if (r < 0) return r;
                if (r > 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
                return CLS_OK;
            }
            if (type != 1u) return CLS_ERROR_BAD_COMPRESSED_DATA;
            if ((flags & ~1u) != 0u) return CLS_ERROR_BAD_COMPRESSED_DATA;
            if (reserved != 0u) return CLS_ERROR_BAD_COMPRESSED_DATA;
            if (raw_size == 0u || raw_size > block_size || raw_size > nz_cls::kMaxChunkBytes)
                return CLS_ERROR_BAD_COMPRESSED_DATA;
            const bool stored = (flags & 1u) != 0u;
            if (stored) {
                if (comp_size != raw_size) return CLS_ERROR_BAD_COMPRESSED_DATA;
            } else {
                if (comp_size < nz_cls::kCodecHeaderSize || comp_size > raw_size ||
                    comp_size > nz_cls::kMaxChunkBytes)
                    return CLS_ERROR_BAD_COMPRESSED_DATA;
            }

            rc = read_exact_incremental(callback, instance, payload, comp_size, &ok);
            if (rc != CLS_OK) return rc;
            if (!ok) return CLS_ERROR_BAD_COMPRESSED_DATA;

            if (stored) {
                if (nz_cls::crc32(payload.data(), comp_size) != crc)
                    return CLS_ERROR_BAD_COMPRESSED_DATA;
                rc = write_all(callback, instance, payload.data(), comp_size);
                if (rc != CLS_OK) return rc;
            } else {
                if (!nz_cls::decompress_chunk(mode, payload.data(), comp_size, raw_size, out))
                    return CLS_ERROR_BAD_COMPRESSED_DATA;
                if (out.size() != raw_size) return CLS_ERROR_BAD_COMPRESSED_DATA;
                if (nz_cls::crc32(out.data(), out.size()) != crc)
                    return CLS_ERROR_BAD_COMPRESSED_DATA;
                rc = write_all(callback, instance, out.data(), out.size());
                if (rc != CLS_OK) return rc;
            }
        }
    } catch (...) {
        return translate_exception(CLS_ERROR_BAD_COMPRESSED_DATA);
    }
}

void append_u32_dec(char* buf, std::size_t& pos, u32 v) {
    char digits[16];
    int nd = 0;
    do { digits[nd++] = static_cast<char>('0' + (v % 10u)); v /= 10u; } while (v);
    while (nd--) buf[pos++] = digits[nd];
}

int do_prepare(CLS_CALLBACK callback, void* instance) {
    char param_str[CLS_MAX_PARAMSTR_SIZE];
    int rc = get_params(callback, instance, param_str, static_cast<int>(sizeof(param_str)));
    if (rc != CLS_OK) return rc;
    Options opt;
    if (!parse_options(param_str, opt)) return CLS_ERROR_INVALID_COMPRESSOR;

    const std::uint64_t cmem = nz_cls::estimate_compress_memory(opt.mode, opt.mem, opt.chunk);
    const std::uint64_t dmem = nz_cls::estimate_decompress_memory(opt.mode, opt.mem, opt.chunk);
    const int imax = 0x7FFFFFFF;
    const int cm = cmem > static_cast<std::uint64_t>(imax) ? imax : static_cast<int>(cmem);
    const int dm = dmem > static_cast<std::uint64_t>(imax) ? imax : static_cast<int>(dmem);
    callback(instance, CLS_MEMORY, NULL, cm);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, dm);

    // Store a normalized parameter string (host may ignore this callback).
    char norm[96];
    std::size_t np = 0;
    norm[np++] = mode_to_char(opt.mode);
    const char* kMem = ":mem=";
    for (const char* q = kMem; *q; ++q) norm[np++] = *q;
    append_u32_dec(norm, np, opt.mem);
    norm[np++] = ':';
    norm[np++] = 'b';
    norm[np++] = '=';
    append_u32_dec(norm, np, opt.chunk);
    norm[np] = '\0';
    callback(instance, CLS_SET_PARAMSTR, norm, static_cast<int>(np) + 1);
    return CLS_OK;
}

}  // namespace

extern "C" CLS_NZ_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void* instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
    try {
        switch (op) {
            case CLS_INIT: {
                MutexGuard lock;
                ensure_ready();
                callback(instance, CLS_ID, const_cast<char*>("cls.nanozip.10"), 0);
                callback(instance, CLS_VERSION, const_cast<char*>("1.0.0"), 0);
                (void)callback(instance, CLS_DESC, const_cast<char *>("NanoZip CM/BWT lossless compressor"), 0);
                (void)callback(instance, CLS_HELP, const_cast<char *>("Usage: -mnanozip[:mem=size][:b=size]  (default mem=128m, b=16m)"), 0);
                callback(instance, CLS_THREAD_SAFE, NULL, 0);
                return CLS_OK;
            }
            case CLS_DONE:
            case CLS_FLUSH:
                return CLS_OK;
            case CLS_PREPARE_METHOD: {
                MutexGuard lock;
                ensure_ready();
                return do_prepare(callback, instance);
            }
            case CLS_COMPRESS: {
                MutexGuard lock;
                ensure_ready();
                return do_compress(callback, instance);
            }
            case CLS_DECOMPRESS: {
                MutexGuard lock;
                ensure_ready();
                return do_decompress(callback, instance);
            }
            default:
                return CLS_ERROR_NOT_IMPLEMENTED;
        }
    } catch (...) {
        return translate_exception(
            op == CLS_DECOMPRESS ? CLS_ERROR_BAD_COMPRESSED_DATA : CLS_ERROR_GENERAL);
    }
}
