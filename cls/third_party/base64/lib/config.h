#pragma once

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#  define HAVE_SSSE3  1
#  define HAVE_SSE41  1
#  define HAVE_SSE42  1
#  define HAVE_AVX    1
#  define HAVE_AVX2   1
#  define HAVE_AVX512 1
#  define HAVE_NEON32 0
#  define HAVE_NEON64 0
#elif defined(__aarch64__) || defined(_M_ARM64)
#  define HAVE_SSSE3  0
#  define HAVE_SSE41  0
#  define HAVE_SSE42  0
#  define HAVE_AVX    0
#  define HAVE_AVX2   0
#  define HAVE_AVX512 0
#  define HAVE_NEON32 0
#  define HAVE_NEON64 1
#elif defined(__ARM_NEON__) || defined(__ARM_NEON)
#  define HAVE_SSSE3  0
#  define HAVE_SSE41  0
#  define HAVE_SSE42  0
#  define HAVE_AVX    0
#  define HAVE_AVX2   0
#  define HAVE_AVX512 0
#  define HAVE_NEON32 1
#  define HAVE_NEON64 0
#else
#  define HAVE_SSSE3  0
#  define HAVE_SSE41  0
#  define HAVE_SSE42  0
#  define HAVE_AVX    0
#  define HAVE_AVX2   0
#  define HAVE_AVX512 0
#  define HAVE_NEON32 0
#  define HAVE_NEON64 0
#endif
