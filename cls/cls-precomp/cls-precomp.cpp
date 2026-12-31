// cls-precomp.cpp -- FreeArc CLS v0.10 plugin for an in-process, in-memory Precomp.
//
// Stream framing (PCPC v1):
//   Header (16 bytes):
//     "PCPC" | version=1 | flags=0 | reserved=0 |
//     chunk_size u32 LE | reserved2 u32 = 0
//   Records until a 16-byte zero EOF record (trailing bytes are rejected):
//     type u8 (1=chunk, 0=EOF) | flags u8 (bit0=STORED) | reserved u16 = 0 |
//     raw_size u32 | comp_size u32 | crc32 u32 (IEEE of the restored raw chunk) |
//     payload[comp_size]
//   STORED means Precomp expanded nothing in the chunk. A precompressed payload
//   may be larger than raw_size; that is the normal Precomp result.
//
// precomp-cpp keeps its state in globals, so every ClsMain entry takes one
// OS mutex and the plugin reports CLS_THREAD_SAFE = 0. The Win64 toolchain is
// the MinGW win32 thread model: this file does not use <mutex> or <thread>.
#include "cls.h"
#include "precomp_api.h"
#include "zlib.h"

#include <cstdint>
#include <cstring>
#include <new>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif

#ifdef _WIN32
#define CLS_PC_EXPORT __declspec(dllexport)
#else
#define CLS_PC_EXPORT __attribute__((visibility("default")))
#endif

namespace {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

constexpr u32 kHeaderSize = 16;
constexpr u32 kRecordHeaderSize = 16;
constexpr u32 kMinChunk = 1u << 20;
constexpr u32 kMaxChunk = 256u << 20;
constexpr u32 kDefaultChunk = 16u << 20;
constexpr u32 kMaxPayload = 1u << 30;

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

u32 crc_bytes(const u8* p, std::size_t n) {
    const uLong c = crc32(0L, n ? p : reinterpret_cast<const Bytef*>(""), static_cast<uInt>(n > 0xFFFFFFFFu ? 0 : n));
    return static_cast<u32>(c);
}

struct Options {
    u32 chunk = kDefaultChunk;
    PrecompOptions pc = precomp_default_options();
};

enum OptBit {
    BIT_B = 0,
    BIT_FAST,
    BIT_INTENSE,
    BIT_BRUTE,
    BIT_DEPTH,
    BIT_MIN,
    BIT_PDF,
    BIT_ZIP,
    BIT_GZIP,
    BIT_PNG,
    BIT_GIF,
    BIT_JPG,
    BIT_MP3,
    BIT_SWF,
    BIT_BZIP2,
    BIT_BASE64,
    BIT_BRUNSLI,
    BIT_PACKJPG,
    BIT_MJPEG,
    BIT_BMP,
    BIT_PROG,
    BIT_BROTLI
};

bool take_bit(u32& seen, int bit) {
    const u32 mask = 1u << bit;
    if (seen & mask) return false;
    seen |= mask;
    return true;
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
    if (mul != 1u && v > 0xFFFFFFFFull / mul) return false;
    const u64 bytes = v * mul;
    if (bytes > 0xFFFFFFFFull) return false;
    out = static_cast<u32>(bytes);
    return true;
}

bool parse_uint(const char* s, u32& out, u32 max_v) {
    if (!s || *s < '0' || *s > '9') return false;
    u64 v = 0;
    for (const char* p = s; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10u + static_cast<u64>(*p - '0');
        if (v > max_v) return false;
    }
    out = static_cast<u32>(v);
    return true;
}

bool eq(const char* tok, const char* lit) {
    return std::strcmp(tok, lit) == 0;
}

bool parse_options(const char* params, Options& opt) {
    opt = Options();
    if (!params || *params == '\0') return true;
    u32 seen = 0;
    const char* p = params;
    while (*p != '\0') {
        const char* start = p;
        while (*p != '\0' && *p != ':' && *p != ',') ++p;
        const std::size_t len = static_cast<std::size_t>(p - start);
        if (len == 0u) return false;
        if (*p != '\0') {
            ++p;
            if (*p == '\0') return false;
        }
        char tok[64];
        if (len >= sizeof(tok)) return false;
        std::memcpy(tok, start, len);
        tok[len] = '\0';

        if (std::strncmp(tok, "b=", 2) == 0) {
            u32 v = 0;
            if (!take_bit(seen, BIT_B) || !parse_size(tok + 2, v) || v < kMinChunk || v > kMaxChunk)
                return false;
            opt.chunk = v;
        } else if (std::strncmp(tok, "d=", 2) == 0 || std::strncmp(tok, "depth=", 6) == 0) {
            const char* val = std::strncmp(tok, "depth=", 6) == 0 ? tok + 6 : tok + 2;
            u32 v = 0;
            if (!take_bit(seen, BIT_DEPTH) || !parse_uint(val, v, 10)) return false;
            opt.pc.depth = static_cast<int>(v);
        } else if (std::strncmp(tok, "min=", 4) == 0) {
            u32 v = 0;
            if (!take_bit(seen, BIT_MIN) || !parse_uint(tok + 4, v, 1u << 20) || v < 1u) return false;
            opt.pc.min_ident = v;
        } else if (eq(tok, "fast")) {
            if (!take_bit(seen, BIT_FAST)) return false;
            opt.pc.fast = true;
        } else if (eq(tok, "nofast")) {
            if (!take_bit(seen, BIT_FAST)) return false;
            opt.pc.fast = false;
        } else if (eq(tok, "intense")) {
            if (!take_bit(seen, BIT_INTENSE)) return false;
            opt.pc.intense = true;
        } else if (eq(tok, "nointense")) {
            if (!take_bit(seen, BIT_INTENSE)) return false;
            opt.pc.intense = false;
        } else if (eq(tok, "brute")) {
            if (!take_bit(seen, BIT_BRUTE)) return false;
            opt.pc.brute = true;
        } else if (eq(tok, "nobrute") || eq(tok, "nobrutemode")) {
            if (!take_bit(seen, BIT_BRUTE)) return false;
            opt.pc.brute = false;
        } else if (eq(tok, "pdf") || eq(tok, "nopdf")) {
            if (!take_bit(seen, BIT_PDF)) return false;
            opt.pc.pdf = tok[0] != 'n';
        } else if (eq(tok, "zip") || eq(tok, "nozip")) {
            if (!take_bit(seen, BIT_ZIP)) return false;
            opt.pc.zip = tok[0] != 'n';
        } else if (eq(tok, "gzip") || eq(tok, "nogzip")) {
            if (!take_bit(seen, BIT_GZIP)) return false;
            opt.pc.gzip = tok[0] != 'n';
        } else if (eq(tok, "png") || eq(tok, "nopng")) {
            if (!take_bit(seen, BIT_PNG)) return false;
            opt.pc.png = tok[0] != 'n';
        } else if (eq(tok, "gif") || eq(tok, "nogif")) {
            if (!take_bit(seen, BIT_GIF)) return false;
            opt.pc.gif = tok[0] != 'n';
        } else if (eq(tok, "jpg") || eq(tok, "nojpg")) {
            if (!take_bit(seen, BIT_JPG)) return false;
            opt.pc.jpg = tok[0] != 'n';
        } else if (eq(tok, "mp3") || eq(tok, "nomp3")) {
            if (!take_bit(seen, BIT_MP3)) return false;
            opt.pc.mp3 = tok[0] != 'n';
        } else if (eq(tok, "swf") || eq(tok, "noswf")) {
            if (!take_bit(seen, BIT_SWF)) return false;
            opt.pc.swf = tok[0] != 'n';
        } else if (eq(tok, "bzip2") || eq(tok, "nobzip2")) {
            if (!take_bit(seen, BIT_BZIP2)) return false;
            opt.pc.bzip2 = tok[0] != 'n';
        } else if (eq(tok, "base64") || eq(tok, "nobase64")) {
            if (!take_bit(seen, BIT_BASE64)) return false;
            opt.pc.base64 = tok[0] != 'n';
        } else if (eq(tok, "brunsli") || eq(tok, "nobrunsli")) {
            if (!take_bit(seen, BIT_BRUNSLI)) return false;
            opt.pc.brunsli = tok[0] != 'n';
        } else if (eq(tok, "packjpg") || eq(tok, "nopackjpg")) {
            if (!take_bit(seen, BIT_PACKJPG)) return false;
            opt.pc.packjpg = tok[0] != 'n';
        } else if (eq(tok, "mjpeg") || eq(tok, "nomjpeg")) {
            if (!take_bit(seen, BIT_MJPEG)) return false;
            opt.pc.mjpeg = tok[0] != 'n';
        } else if (eq(tok, "bmp") || eq(tok, "nobmp")) {
            if (!take_bit(seen, BIT_BMP)) return false;
            opt.pc.pdf_bmp = tok[0] != 'n';
        } else if (eq(tok, "progonly")) {
            if (!take_bit(seen, BIT_PROG)) return false;
            opt.pc.prog_only = true;
        } else if (eq(tok, "alljpg")) {
            if (!take_bit(seen, BIT_PROG)) return false;
            opt.pc.prog_only = false;
        } else if (eq(tok, "brotli") || eq(tok, "nobrotli")) {
            if (!take_bit(seen, BIT_BROTLI)) return false;
            opt.pc.brotli = tok[0] != 'n';
        } else {
            return false;
        }
    }
    if (opt.pc.fast && (opt.pc.intense || opt.pc.brute)) return false;
    return true;
}

int get_params(CLS_CALLBACK callback, void* instance, char* buf, int bufsize) {
    buf[0] = '\0';
    const int rc = callback(instance, CLS_GET_PARAMSTR, buf, bufsize);
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
    buf[bufsize - 1] = '\0';
    return CLS_OK;
}

int read_up_to(CLS_CALLBACK callback, void* instance, u8* dst, std::size_t need, std::size_t* got) {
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
        const int w = callback(instance, CLS_FULL_WRITE, const_cast<u8*>(src + off), chunk);
        if (w != chunk) return w < 0 ? w : CLS_ERROR_WRITE;
        off += static_cast<std::size_t>(chunk);
    }
    return CLS_OK;
}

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

int status_to_cls(PrecompStatus st, bool decompress) {
    if (st == PRECOMP_OK) return CLS_OK;
    if (st == PRECOMP_NOMEM) return CLS_ERROR_NOT_ENOUGH_MEMORY;
    if (decompress || st == PRECOMP_BAD_DATA) return CLS_ERROR_BAD_COMPRESSED_DATA;
    return CLS_ERROR_GENERAL;
}

void append_u32(char* dst, std::size_t& n, std::size_t cap, u32 v) {
    char tmp[16];
    int k = 0;
    if (v == 0u) {
        tmp[k++] = '0';
    } else {
        char rev[16];
        int r = 0;
        while (v) {
            rev[r++] = static_cast<char>('0' + (v % 10u));
            v /= 10u;
        }
        while (r) tmp[k++] = rev[--r];
    }
    if (n + static_cast<std::size_t>(k) >= cap) return;
    std::memcpy(dst + n, tmp, static_cast<std::size_t>(k));
    n += static_cast<std::size_t>(k);
}

void append_lit(char* dst, std::size_t& n, std::size_t cap, const char* s) {
    const std::size_t k = std::strlen(s);
    if (n + k >= cap) return;
    std::memcpy(dst + n, s, k);
    n += k;
}

int do_prepare(CLS_CALLBACK callback, void* instance) {
    char param_str[CLS_MAX_PARAMSTR_SIZE];
    int rc = get_params(callback, instance, param_str, static_cast<int>(sizeof(param_str)));
    if (rc != CLS_OK) return rc;
    Options opt;
    if (!parse_options(param_str, opt)) return CLS_ERROR_INVALID_COMPRESSOR;

    const u64 cmem = static_cast<u64>(opt.chunk) * 8ull + (128ull << 20);
    const u64 dmem = static_cast<u64>(opt.chunk) * 4ull + (64ull << 20);
    const int imax = 0x7FFFFFFF;
    callback(instance, CLS_MEMORY, NULL, cmem > static_cast<u64>(imax) ? imax : static_cast<int>(cmem));
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, dmem > static_cast<u64>(imax) ? imax : static_cast<int>(dmem));
    callback(instance, CLS_EXPAND_DATA, NULL, 1);

    char norm[CLS_MAX_PARAMSTR_SIZE];
    std::size_t n = 0;
    append_lit(norm, n, sizeof(norm), "b=");
    append_u32(norm, n, sizeof(norm), opt.chunk);
    append_lit(norm, n, sizeof(norm), ":d=");
    append_u32(norm, n, sizeof(norm), static_cast<u32>(opt.pc.depth));
    append_lit(norm, n, sizeof(norm), ":min=");
    append_u32(norm, n, sizeof(norm), opt.pc.min_ident);
    if (opt.pc.fast) append_lit(norm, n, sizeof(norm), ":fast");
    if (opt.pc.intense) append_lit(norm, n, sizeof(norm), ":intense");
    if (opt.pc.brute) append_lit(norm, n, sizeof(norm), ":brute");
    if (!opt.pc.pdf) append_lit(norm, n, sizeof(norm), ":nopdf");
    if (!opt.pc.zip) append_lit(norm, n, sizeof(norm), ":nozip");
    if (!opt.pc.gzip) append_lit(norm, n, sizeof(norm), ":nogzip");
    if (!opt.pc.png) append_lit(norm, n, sizeof(norm), ":nopng");
    if (!opt.pc.gif) append_lit(norm, n, sizeof(norm), ":nogif");
    if (!opt.pc.jpg) append_lit(norm, n, sizeof(norm), ":nojpg");
    if (!opt.pc.mp3) append_lit(norm, n, sizeof(norm), ":nomp3");
    if (!opt.pc.swf) append_lit(norm, n, sizeof(norm), ":noswf");
    if (!opt.pc.bzip2) append_lit(norm, n, sizeof(norm), ":nobzip2");
    if (!opt.pc.base64) append_lit(norm, n, sizeof(norm), ":nobase64");
    if (!opt.pc.brunsli) append_lit(norm, n, sizeof(norm), ":nobrunsli");
    if (!opt.pc.packjpg) append_lit(norm, n, sizeof(norm), ":nopackjpg");
    if (!opt.pc.mjpeg) append_lit(norm, n, sizeof(norm), ":nomjpeg");
    if (opt.pc.pdf_bmp) append_lit(norm, n, sizeof(norm), ":bmp");
    if (opt.pc.prog_only) append_lit(norm, n, sizeof(norm), ":progonly");
    if (opt.pc.brotli) append_lit(norm, n, sizeof(norm), ":brotli");
    if (n >= sizeof(norm)) n = sizeof(norm) - 1;
    norm[n] = '\0';
    callback(instance, CLS_SET_PARAMSTR, norm, static_cast<int>(n) + 1);
    return CLS_OK;
}

int do_compress(CLS_CALLBACK callback, void* instance) {
    char param_str[CLS_MAX_PARAMSTR_SIZE];
    int rc = get_params(callback, instance, param_str, static_cast<int>(sizeof(param_str)));
    if (rc != CLS_OK) return rc;
    Options opt;
    if (!parse_options(param_str, opt)) return CLS_ERROR_INVALID_COMPRESSOR;

    try {
        u8 hdr[kHeaderSize];
        std::memset(hdr, 0, sizeof(hdr));
        std::memcpy(hdr, "PCPC", 4);
        hdr[4] = 1u;
        put_le32(hdr + 8, opt.chunk);
        rc = write_all(callback, instance, hdr, sizeof(hdr));
        if (rc != CLS_OK) return rc;

        std::vector<u8> inbuf(opt.chunk);
        std::vector<u8> payload;
        for (;;) {
            std::size_t got = 0;
            rc = read_up_to(callback, instance, inbuf.data(), opt.chunk, &got);
            if (rc != CLS_OK) return rc;
            if (got == 0u) break;
            const u32 n = static_cast<u32>(got);
            const u32 crc = crc_bytes(inbuf.data(), got);
            bool any = false;
            const PrecompStatus st = precompress_memory(inbuf.data(), got, payload, opt.pc, any);
            if (st != PRECOMP_OK) return status_to_cls(st, false);
            bool stored = !any || payload.empty() || payload.size() > kMaxPayload;
            u32 comp_size = n;
            if (!stored) comp_size = static_cast<u32>(payload.size());

            u8 rec[kRecordHeaderSize];
            std::memset(rec, 0, sizeof(rec));
            rec[0] = 1u;
            rec[1] = stored ? 1u : 0u;
            put_le32(rec + 4, n);
            put_le32(rec + 8, comp_size);
            put_le32(rec + 12, crc);
            rc = write_all(callback, instance, rec, sizeof(rec));
            if (rc != CLS_OK) return rc;
            rc = write_all(callback, instance, stored ? inbuf.data() : payload.data(), comp_size);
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
        if (std::memcmp(hdr, "PCPC", 4) != 0 || hdr[4] != 1u) return CLS_ERROR_BAD_COMPRESSED_DATA;
        if (hdr[5] != 0u || hdr[6] != 0u || hdr[7] != 0u) return CLS_ERROR_BAD_COMPRESSED_DATA;
        const u32 chunk = get_le32(hdr + 8);
        if (chunk < kMinChunk || chunk > kMaxChunk) return CLS_ERROR_BAD_COMPRESSED_DATA;
        if (get_le32(hdr + 12) != 0u) return CLS_ERROR_BAD_COMPRESSED_DATA;

        std::vector<u8> payload, raw;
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
            if (type != 1u || (flags & ~1u) != 0u || reserved != 0u) return CLS_ERROR_BAD_COMPRESSED_DATA;
            if (raw_size == 0u || raw_size > chunk) return CLS_ERROR_BAD_COMPRESSED_DATA;
            const bool stored = (flags & 1u) != 0u;
            if (comp_size == 0u || comp_size > kMaxPayload) return CLS_ERROR_BAD_COMPRESSED_DATA;
            if (stored && comp_size != raw_size) return CLS_ERROR_BAD_COMPRESSED_DATA;

            /* Grow incrementally so forged headers cannot trigger a 1 GiB zero-fill allocation. */
            payload.clear();
            u32 rem = comp_size;
            u8 slice[65536];
            while (rem > 0u) {
                const size_t want = (rem < sizeof(slice)) ? (size_t)rem : sizeof(slice);
                rc = read_exact(callback, instance, slice, want, &ok);
                if (rc != CLS_OK) return rc;
                if (!ok) return CLS_ERROR_BAD_COMPRESSED_DATA;
                payload.insert(payload.end(), slice, slice + want);
                rem -= (u32)want;
            }

            if (stored) {
                if (crc_bytes(payload.data(), payload.size()) != crc) return CLS_ERROR_BAD_COMPRESSED_DATA;
                rc = write_all(callback, instance, payload.data(), payload.size());
                if (rc != CLS_OK) return rc;
            } else {
                const PrecompStatus st = decompress_memory(payload.data(), payload.size(), raw, (size_t)raw_size);
                if (st != PRECOMP_OK) return status_to_cls(st, true);
                if (raw.size() != raw_size) return CLS_ERROR_BAD_COMPRESSED_DATA;
                if (crc_bytes(raw.data(), raw.size()) != crc) return CLS_ERROR_BAD_COMPRESSED_DATA;
                rc = write_all(callback, instance, raw.data(), raw.size());
                if (rc != CLS_OK) return rc;
            }
        }
    } catch (...) {
        return translate_exception(CLS_ERROR_BAD_COMPRESSED_DATA);
    }
}

}  // namespace

extern "C" CLS_PC_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void* instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
    try {
        switch (op) {
            case CLS_INIT: {
                MutexGuard lock;
                callback(instance, CLS_ID, const_cast<char*>("cls.precomp.10"), 0);
                callback(instance, CLS_VERSION, const_cast<char*>("1.0.0"), 0);
                (void)callback(instance, CLS_DESC, const_cast<char *>("Legacy deflate/stream precompressor (precomp)"), 0);
                (void)callback(instance, CLS_HELP, const_cast<char *>("Usage: -mprecomp[:b=size][:d=0..10][:min=bytes]"), 0);
                callback(instance, CLS_THREAD_SAFE, NULL, 0);
                return CLS_OK;
            }
            case CLS_DONE:
            case CLS_FLUSH:
                return CLS_OK;
            case CLS_PREPARE_METHOD: {
                MutexGuard lock;
                return do_prepare(callback, instance);
            }
            case CLS_COMPRESS: {
                MutexGuard lock;
                return do_compress(callback, instance);
            }
            case CLS_DECOMPRESS: {
                MutexGuard lock;
                return do_decompress(callback, instance);
            }
            default:
                return CLS_ERROR_NOT_IMPLEMENTED;
        }
    } catch (...) {
        return translate_exception(op == CLS_DECOMPRESS ? CLS_ERROR_BAD_COMPRESSED_DATA : CLS_ERROR_GENERAL);
    }
}
