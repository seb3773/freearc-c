/* Minimal stubs for unused libarchive read-only features so fpm-convert
 * stays 100% self-contained with zero bcrypt/crypto/xml/acl/subprocess deps. */
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#ifndef LIBARCHIVE_STATIC
#define LIBARCHIVE_STATIC 1
#endif
#include "archive.h"

int archive_random(void *buf, size_t nbytes) {
  if (buf && nbytes > 0)
    memset(buf, 0, nbytes);
  return ARCHIVE_FAILED;
}

int __archive_create_child(const char *cmd, int *child_stdin, int *child_stdout,
                           int *out_child) {
  (void)cmd;
  (void)child_stdin;
  (void)child_stdout;
  (void)out_child;
  return ARCHIVE_FAILED;
}

void __archive_check_child(int in, int out) {
  (void)in;
  (void)out;
}

int archive_read_support_format_by_code(struct archive *a, int format_code) {
  (void)a;
  (void)format_code;
  return ARCHIVE_FAILED;
}

void bz_internal_error(int errcode) {
  (void)errcode;
}

void BZ2_compressBlock(void *s, int is_last_block) {
  (void)s;
  (void)is_last_block;
}

void *zcalloc(void *opaque, unsigned items, unsigned size) {
  (void)opaque;
  return calloc(items, size);
}

void zcfree(void *opaque, void *ptr) {
  (void)opaque;
  free(ptr);
}
