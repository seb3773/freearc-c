/*
 * blr_inproc_shims.h - Force-included into vendored balrogg C translation units
 * so all heap allocations and file I/O stay purely in-memory and leak-free.
 */
#ifndef CLS_BALROGG_SHIMS_H
#define CLS_BALROGG_SHIMS_H

#define BLR_INPROC 1
#define BLR_NO_MMAP 1
#define BLR_ALLOW_FREE 1
#define PACKAGE_VERSION "0.9"
#define BLR_HOST_TRIPLE "cls"

#if defined(__x86_64__) || defined(_M_X64)
#  define HAVE_SSE2 1
#  define HAVE_AVX2 1
#  define HAVE_SSE42 1
#  define HAVE_CLMUL 1
#elif defined(__aarch64__)
#  define HAVE_ARM_CRC32 1
#  define HAVE_GETAUXVAL 1
#  define HAVE_SYS_AUXV_H 1
#endif

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "blr_inproc.h"

#undef malloc
#undef calloc
#undef realloc
#undef free
#define malloc(n)      blr_mem_alloc((n))
#define calloc(n, s)   blr_mem_calloc((n), (s))
#define realloc(p, n)  blr_mem_realloc((p), (n))
#define free(p)        blr_mem_free((p))

#undef fopen
#undef fclose
#undef fread
#undef fwrite
#undef fseek
#undef fseeko
#undef ftell
#undef ftello
#undef ferror
#undef fflush
#undef fputc
#undef fputs
#undef fprintf
#undef vfprintf
#undef remove
#undef _fseeki64
#undef _ftelli64

#define fopen       blr_vfs_fopen
#define fclose      blr_vfs_fclose
#define fread       blr_vfs_fread
#define fwrite      blr_vfs_fwrite
#define fseek       blr_vfs_fseek
#define fseeko      blr_vfs_fseeko
#define ftell       blr_vfs_ftell
#define ftello      blr_vfs_ftello
#define ferror      blr_vfs_ferror
#define fflush      blr_vfs_fflush
#define fputc       blr_vfs_fputc
#define fputs       blr_vfs_fputs
#define fprintf     blr_vfs_fprintf
#define vfprintf    blr_vfs_vfprintf
#define remove      blr_vfs_remove
#define _fseeki64   blr_vfs_fseeko
#define _ftelli64   blr_vfs_ftello

#endif

