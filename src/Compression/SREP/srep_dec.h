/* Hardened SREP 3.93a decoder (formats v1..v4), decompress-only.
   Portable: Linux and Windows (including 32-bit PE, like unarc.exe).
   Archive bytes move only through CALLBACK_FUNC "read"/"write".
   A temp file is used only when the decoded window or a v4 index spool
   no longer fits in limit_decomp_mem. */
#ifndef SREP_DEC_H
#define SREP_DEC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int SrepCallback(const char *what, void *data, int size, void *aux);

typedef struct SrepDecConfig {
  uint64_t limit_decomp_mem; /* RAM cap in bytes. 0 = method "mem..." or 64 MiB. */
  uint64_t max_output;       /* Decompressed-size cap. 0 = unbounded (UINT64_MAX). */
  uint64_t max_input;        /* Compressed-size cap for the v4 spool. 0 = unbounded. */
  const char *method;        /* NULL, "", or any "srep:..." string. */
  const char *temp_dir;      /* NULL = TMPDIR, then /tmp. UTF-8 on Windows. */
  /* In-RAM ceiling for the v4 compressed spool. 0 = auto (limit_decomp_mem/4,
     still never above the RAM budget). A small positive value forces a disk spill in tests. */
  uint64_t spool_ram_cap;
  /* If non-NULL, incremented once per temporary file actually created. */
  uint32_t *temp_files_opened;
} SrepDecConfig;

/* FreeArc-style status: 0 or a negative FREEARC_ERRCODE_*. */
int srep_decompress(SrepCallback *cb, void *aux, const SrepDecConfig *cfg);

/* 0 if method is NULL, empty, or starts with "srep". -2 otherwise.
   When mem_out != NULL and a concrete mem<size> option is present, *mem_out
   is set to that size in bytes. Percent forms (mem75%) are accepted and ignored. */
int srep_parse_method(const char *method, uint64_t *mem_out);

#ifdef __cplusplus
}
#endif

#endif
