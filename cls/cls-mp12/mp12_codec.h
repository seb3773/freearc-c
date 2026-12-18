#ifndef MP12_CODEC_H
#define MP12_CODEC_H
#include <stddef.h>
#include <stdint.h>

#ifndef MP12_API
#if defined(MP12_AMALGAM)
#define MP12_API static
#else
#define MP12_API
#endif
#endif

/* 0: *pay is a malloc'd model payload shorter than n.
   1: store the block raw (no frames, no gain, or verify failed).
  -1: out of memory or hard failure. */
MP12_API int mp12_try_model(const uint8_t *in, size_t n, int minrun, int verify, uint8_t **pay,
                           size_t *pay_len);
/* 0 ok, -1 bad payload, -2 out of memory. raw[] is filled with raw_len bytes. */
MP12_API int mp12_decode_model(const uint8_t *pay, size_t pay_len, uint8_t *raw, size_t raw_len);
MP12_API size_t mp12_model_bytes(void);

#endif
