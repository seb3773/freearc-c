/*
 * blr_inproc.h - In-process bridge and VFS/allocator interface for balrogg.
 */
#ifndef CLS_BALROGG_BLR_INPROC_H
#define CLS_BALROGG_BLR_INPROC_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BLR_FMT_VORBIS (1u << 0)
#define BLR_FMT_OPUS   (1u << 1)
#define BLR_FMT_MP3    (1u << 2)
#define BLR_FMT_MOD    (1u << 3)
#define BLR_FMT_IT     (1u << 4)
#define BLR_FMT_ALL    0x1Fu

#define BLR_ENC_OK       0
#define BLR_ENC_REFUSED  1
#define BLR_ENC_ERROR   -1

void balrogg_inproc_warmup(void);
int balrogg_encode_mem(const uint8_t* in_data, size_t in_len, int level,
                       unsigned fmt_mask, uint8_t** out_data, size_t* out_len);
int balrogg_decode_mem(const uint8_t* in_data, size_t in_len,
                       uint8_t** out_data, size_t* out_len);
int balrogg_decode_mem_capped(const uint8_t* in_data, size_t in_len,
                              size_t max_out, uint8_t** out_data,
                              size_t* out_len);

/* Tracked allocator & in-memory VFS hooks used by vendored balrogg C sources. */
void* blr_mem_alloc(size_t n);
void* blr_mem_calloc(size_t n, size_t size);
void* blr_mem_realloc(void* p, size_t n);
void blr_mem_free(void* p);

#if defined(__GNUC__)
__attribute__((__noreturn__))
#endif
void blr_inproc_abort(int code);

FILE* blr_vfs_fopen(const char* path, const char* mode);
int blr_vfs_fclose(FILE* f);
size_t blr_vfs_fread(void* ptr, size_t size, size_t nmemb, FILE* f);
size_t blr_vfs_fwrite(const void* ptr, size_t size, size_t nmemb, FILE* f);
int blr_vfs_fseek(FILE* f, long off, int whence);
int blr_vfs_fseeko(FILE* f, int64_t off, int whence);
long blr_vfs_ftell(FILE* f);
int64_t blr_vfs_ftello(FILE* f);
int blr_vfs_ferror(FILE* f);
int blr_vfs_fflush(FILE* f);
int blr_vfs_fputc(int c, FILE* f);
int blr_vfs_fputs(const char* s, FILE* f);
int blr_vfs_fprintf(FILE* f, const char* fmt, ...);
int blr_vfs_vfprintf(FILE* f, const char* fmt, va_list ap);
int blr_vfs_remove(const char* path);

int blr_vfs_exists(const char* path);
int blr_vfs_read_view(const char* path, const uint8_t** out_data, size_t* out_len);
int blr_vfs_alloc_writable(const char* path);
void blr_vfs_commit_heap(int slot, uint8_t* heap, size_t len, size_t cap);

#ifdef __cplusplus
}
#endif

#endif

