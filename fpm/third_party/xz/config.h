/* Minimal portable decoder-only config.h for vendored liblzma (xz 5.8.5).
 * Targets: Linux x86_64, Linux ARM64, Linux RISC-V 64, Windows x64 (MinGW-w64). */
#ifndef FPM_XZ_CONFIG_H
#define FPM_XZ_CONFIG_H

#define PACKAGE_NAME "XZ Utils"
#define PACKAGE_VERSION "5.8.5"
#define PACKAGE "xz"

#define HAVE_CHECK_CRC32 1
#define HAVE_CHECK_CRC64 1
#define HAVE_CHECK_SHA256 1

#define HAVE_DECODER_LZMA1 1
#define HAVE_DECODER_LZMA2 1
#define HAVE_DECODER_DELTA 1
#define HAVE_DECODER_X86 1
#define HAVE_DECODER_POWERPC 1
#define HAVE_DECODER_IA64 1
#define HAVE_DECODER_ARM 1
#define HAVE_DECODER_ARMTHUMB 1
#define HAVE_DECODER_ARM64 1
#define HAVE_DECODER_SPARC 1
#define HAVE_DECODER_RISCV 1

#define HAVE_STDINT_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_LIMITS_H 1
#define HAVE_STDBOOL_H 1
#define HAVE_SYS_TYPES_H 1

#ifdef _WIN32
#  define HAVE__MM_MOVEMASK_EPI8 0
#  define NDEBUG 1
#else
#  define HAVE_UNISTD_H 1
#  define HAVE_SYS_PARAM_H 1
#  define HAVE_SYS_TIME_H 1
#  define HAVE_CLOCK_GETTIME 1
#  define HAVE_DECL_CLOCK_MONOTONIC 1
#  define NDEBUG 1
#endif

#if defined(__GNUC__) || defined(__clang__)
#  define HAVE___BUILTIN_BSWAPXX 1
#  define HAVE___BUILTIN_ASSUME_ALIGNED 1
#  define HAVE_FUNC_ATTRIBUTE_CONSTRUCTOR 0
#endif

#define TUKLIB_FAST_UNALIGNED_ACCESS 0
#define TUKLIB_CPUCORES_NONE 1
#define TUKLIB_PHYSMEM_NONE 1
#define ASSUME_RAM 128

#define LZMA_API_STATIC 1
#define lzma_attribute(a) __attribute__(a)

#endif /* FPM_XZ_CONFIG_H */
