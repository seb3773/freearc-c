#include "C_SREP.h"
#include "srep_dec.h"
#ifndef FREEARC_DECOMPRESS_ONLY
#include "srep_enc.h"
#endif

static volatile int g_srep_external_mode = 0;
static volatile uint64 g_srep_runtime_decomp_limit = 0;

void SetSrepExternalMode(int enable) {
  __atomic_store_n(&g_srep_external_mode, enable ? 1 : 0, __ATOMIC_RELAXED);
}

int GetSrepExternalMode(void) {
  return __atomic_load_n(&g_srep_external_mode, __ATOMIC_RELAXED);
}

void SetSrepRuntimeDecompLimit(uint64 limit) {
  __atomic_store_n(&g_srep_runtime_decomp_limit, limit, __ATOMIC_RELAXED);
}

uint64 GetSrepRuntimeDecompLimit(void) {
  return __atomic_load_n(&g_srep_runtime_decomp_limit, __ATOMIC_RELAXED);
}

SREP_METHOD::SREP_METHOD() {
  strcpy(MethodStr, "srep");
  HintedMem = 0;
#ifndef FREEARC_DECOMPRESS_ONLY
  DictSize = 0;
  CompMemLimit = 0;
#endif
  DecompMemLimit = 0;
}

uint64 SREP_METHOD::GetDecompressionMem64(void) {
  uint64 base = HintedMem ? mymin(HintedMem, (uint64)(64ull * mb))
                          : (uint64)(64ull * mb);
  uint64 limit = DecompMemLimit;
  uint64 rlim = GetSrepRuntimeDecompLimit();
  if (rlim > 0 && (limit == 0 || rlim < limit))
    limit = rlim;
  if (limit > 0 && limit < base)
    return limit;
  return base;
}

int SREP_METHOD::decompress(CALLBACK_FUNC *callback, void *auxdata) {
  uint64 limit = DecompMemLimit;
  uint64 rlim = GetSrepRuntimeDecompLimit();
  if (rlim > 0 && (limit == 0 || rlim < limit))
    limit = rlim;

  SrepDecConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.limit_decomp_mem = limit ? limit : GetDecompressionMem64();
  cfg.max_output = 0; /* Unbounded: solid blocks can exceed 256 MiB */
  cfg.max_input = 0;
  cfg.method = MethodStr;
  cfg.temp_dir = GetExplicitTempDir();
  return srep_decompress((SrepCallback *)callback, auxdata, &cfg);
}

#ifndef FREEARC_DECOMPRESS_ONLY

static volatile uint64 g_srep_runtime_comp_limit = 0;

void SetSrepRuntimeCompLimit(uint64 limit) {
  __atomic_store_n(&g_srep_runtime_comp_limit, limit, __ATOMIC_RELAXED);
}

uint64 GetSrepRuntimeCompLimit(void) {
  return __atomic_load_n(&g_srep_runtime_comp_limit, __ATOMIC_RELAXED);
}

uint64 SREP_METHOD::GetCompressionMem64(void) {
  uint64 base = HintedMem ? HintedMem : (uint64)(64ull * mb);
  if (CompMemLimit > 0 && CompMemLimit < base)
    return CompMemLimit;
  return base;
}

void SREP_METHOD::SetCompressionMem(MemSize mem) {
  SetCompressionMem64((uint64)mem);
}

void SREP_METHOD::SetCompressionMem64(uint64 mem) {
  CompMemLimit = mem;
  if (DictSize > 0 && mem < DictSize) {
    DictSize = mem > (uint64)(2 * mb) ? (mem / 2) : mem;
  }
}

int SREP_METHOD::compress(CALLBACK_FUNC *callback, void *auxdata) {
  uint64 limit = CompMemLimit;
  uint64 rlim = GetSrepRuntimeCompLimit();
  if (rlim > 0 && (limit == 0 || rlim < limit))
    limit = rlim;

  SrepEncConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.limit_comp_mem = limit;
  cfg.method = MethodStr;
  cfg.temp_dir = GetExplicitTempDir();
  cfg.threads = GetCompressionThreads();
  cfg.no_prefix = 0;
  return srep_compress((SrepEncCallback *)callback, auxdata, &cfg);
}

void SREP_METHOD::ShowCompressionMethod(char *buf) {
  strncopy(buf, MethodStr, MAX_METHOD_STRLEN);
}

#endif // !defined(FREEARC_DECOMPRESS_ONLY)

extern "C" COMPRESSION_METHOD *parse_SREP(char **parameters) {
  if (!parameters || !parameters[0] || strcasecmp(parameters[0], "srep") != 0)
    return NULL;

  char rebuilt[MAX_METHOD_STRLEN];
  size_t pos = 0;
  rebuilt[0] = '\0';
  for (int i = 0; parameters[i]; i++) {
    const char *tok = (i == 0) ? "srep" : parameters[i];
    size_t tlen = strlen(tok);
    size_t sep = (i > 0) ? 1u : 0u;
    if (pos + sep + tlen >= sizeof(rebuilt))
      return NULL;
    if (sep)
      rebuilt[pos++] = COMPRESSION_METHOD_PARAMETERS_DELIMITER;
    memcpy(rebuilt + pos, tok, tlen);
    pos += tlen;
    rebuilt[pos] = '\0';
  }

  uint64 hinted = 0;
  if (srep_parse_method(rebuilt, &hinted) != 0)
    return NULL;

#ifndef FREEARC_DECOMPRESS_ONLY
  uint64 dict_sz = 0;
  uint64 enc_hint = 0;
  if (srep_parse_enc_method(rebuilt, &enc_hint, &dict_sz) == 0 && enc_hint > hinted)
    hinted = enc_hint;
#endif

  SREP_METHOD *p = new SREP_METHOD;
  strncopy(p->MethodStr, rebuilt, sizeof(p->MethodStr));
  p->HintedMem = hinted;
#ifndef FREEARC_DECOMPRESS_ONLY
  p->DictSize = dict_sz;
#endif
  return p;
}

static int SREP_x = AddCompressionMethod(parse_SREP);

