/*
 * cls_zxc.c — FreeArc-c CLS v0.11 plugin "zxc" wrapping zxc v1.1.0 "Helium".
 *
 * Pure C17 wrapper around the zxc library (BSD-3-Clause) and its vendored
 * rapidhash (MIT). No C++ runtime, no global mutable state, no internal threads.
 * Hardened ZXC1 v1 container (little-endian, IEEE CRC-32, double CRC per
 * record), streaming, thread-safe (CLS_THREAD_SAFE = 1).
 *
 * ZXC is a general-purpose asymmetric compressor (fast decompression), so
 * CLS_PROBE returns CLS_ERROR_NOT_IMPLEMENTED (-2). Implementation modules:
 * zxc1_opts.c (parser/PREPARE publishing), zxc1_container.c (ZXC1
 * encoder/decoder), using shared ../cls_crc32.h (slicing-by-8 CRC-32).
 *
 * cls.h defines const int CLS_* objects without extern, so the wrapper modules
 * are compiled as one translation unit aggregated here.
 */

#include "zxc1_format.h"
#include "zxc1_opts.c"
#include "zxc1_container.c"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

CLS_EXPORT int __cdecl ClsMain(int operation, CLS_CALLBACK callback, void *instance)
{
    ZxcOpts o;
    int rc;

    if (!callback)
        return CLS_ERROR_GENERAL;

    if (operation == CLS_INIT) {
        int r;
        r = callback(instance, CLS_ID, (void *)ZXC_CLS_ID, 0);
        if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
            return r;
        r = callback(instance, CLS_VERSION, (void *)ZXC_CLS_VERSION, 0);
        (void)callback(instance, CLS_DESC, (void *)"ZXC fast asymmetric lossless compressor", 0);
        (void)callback(instance, CLS_HELP, (void *)"Usage: -mzxc[:l=1..7][:b=64k..64m][:chk=0|1]  (default l=3, b=4m, chk=0)", 0);
        if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
            return r;
        r = callback(instance, CLS_THREAD_SAFE, NULL, 1);
        if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
            return r;
        r = callback(instance, CLS_STREAM_MODE, NULL, ZXC1_STREAM_MODE);
        if (r == CLS_ERROR_NOT_IMPLEMENTED)
            return CLS_OK;
        if (r < 0)
            return r;
        return CLS_OK;
    }
    if (operation == CLS_DONE || operation == CLS_FLUSH)
        return CLS_OK;
    if (operation == CLS_PROBE)
        return CLS_ERROR_NOT_IMPLEMENTED;
    if (operation == CLS_PREPARE_METHOD) {
        rc = zxc1_load_opts(callback, instance, &o);
        if (rc != CLS_OK)
            return rc;
        return zxc1_publish_method(callback, instance, &o);
    }
    if (operation == CLS_COMPRESS) {
        rc = zxc1_load_opts(callback, instance, &o);
        if (rc != CLS_OK)
            return rc;
        return zxc1_compress_stream(callback, instance, &o);
    }
    if (operation == CLS_DECOMPRESS)
        return zxc1_decompress_stream(callback, instance);
    return CLS_ERROR_NOT_IMPLEMENTED;
}
