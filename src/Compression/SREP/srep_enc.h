/* Clean built-in SREP 3.93a encoder (formats v1..v4), compress-only.
   Emits standard 0x01 + SREP stream framing matching FreeArc's C_External,
   with strict RAM accounting and OS-cleaned temporary spill on overflow. */
#ifndef SREP_ENC_H
#define SREP_ENC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int SrepEncCallback(const char *what, void *data, int size, void *aux);

typedef struct SrepEncConfig {
  uint64_t limit_comp_mem;   /* 0 = auto budget; >0 = hard RAM ceiling (bytes) */
  const char *method;        /* NULL, "", or "srep:..." */
  const char *temp_dir;      /* NULL = OS default ($TMPDIR or /tmp, or GetTempPathW) */
  int threads;               /* 0 = auto */
  int no_prefix;             /* 0 = emit 0x01 framing byte; 1 = raw SREP stream */
} SrepEncConfig;

/* Compress input from cb("read") to cb("write").
   Returns 0 on success or negative FREEARC_ERRCODE_* (-2 method, -5 mem, -6 read, -11 write). */
int srep_compress(SrepEncCallback *cb, void *aux, const SrepEncConfig *cfg);

/* Validate an "srep..." method string and estimate compression memory & dictionary size.
   Returns 0 on valid method (even without size estimation), -2 on invalid syntax/token. */
int srep_parse_enc_method(const char *method, uint64_t *mem_hint_out, uint64_t *dict_out);

#ifdef __cplusplus
}
#endif

#endif /* SREP_ENC_H */

