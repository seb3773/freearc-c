// In-memory virtual file layer for precomp. Explicit MemFile handles only.
// No macros over FILE, fopen, fread, or the C stdio namespace.
#ifndef PRECOMP_MEM_FILE_H
#define PRECOMP_MEM_FILE_H

#include <stddef.h>
#include <stdint.h>

struct MemFile;

MemFile* vf_open(const char* path, const char* mode);
size_t vf_read(void* ptr, size_t size, size_t count, MemFile* file);
size_t vf_write(const void* ptr, size_t size, size_t count, MemFile* file);
int vf_seek64(MemFile* file, unsigned long long pos);
unsigned long long vf_tell64(MemFile* file);
unsigned long long vf_length(MemFile* file);
int vf_getc(MemFile* file);
int vf_putc(int ch, MemFile* file);
int vf_close(MemFile* file);
int vf_remove(const char* path);
long long vf_filesize64(const char* path);
int vf_eof(MemFile* file);
int vf_error(MemFile* file);
int vf_flush(MemFile* file);
int vf_truncate(MemFile* file, unsigned long long size);
int vf_printf(MemFile* file, const char* fmt, ...);
int vf_exists(const char* path);

// Install or replace a named virtual file. The bytes are copied.
void vf_store(const char* path, const unsigned char* data, size_t size);
// Copy a virtual file out. Returns false when the name is absent.
bool vf_load(const char* path, unsigned char** data, size_t* size);
void vf_reset_storage();
void vf_set_max_write(unsigned long long max_bytes);

#endif
