/* Copyright 2025 Google Inc. All Rights Reserved.

   Distributed under MIT license.
   See file LICENSE for detail or copy at https://opensource.org/licenses/MIT
*/

#include "static_init.h"

#include "../common/platform.h"
#include "../common/static_init.h"

#if (BROTLI_STATIC_INIT != BROTLI_STATIC_INIT_NONE)
#include "../common/dictionary.h"
#include "dictionary_hash.h"
#include "static_dict_lut.h"
#endif

#if (BROTLI_STATIC_INIT == BROTLI_STATIC_INIT_LAZY) && defined(BROTLI_C_LAZY_INIT)
#  if defined(_WIN32)
#    ifndef WIN32_LEAN_AND_MEAN
#      define WIN32_LEAN_AND_MEAN
#    endif
#    include <windows.h>
#  else
#    include <pthread.h>
#  endif
#endif

#if defined(__cplusplus) || defined(c_plusplus)
extern "C" {
#endif

#if (BROTLI_STATIC_INIT != BROTLI_STATIC_INIT_NONE)
static BROTLI_BOOL DoBrotliEncoderStaticInit(void) {
  const BrotliDictionary* dict = BrotliGetDictionary();
  BROTLI_BOOL ok = BrotliEncoderInitStaticDictionaryLut(
      dict, kStaticDictionaryBuckets, kStaticDictionaryWords);
  if (!ok) return BROTLI_FALSE;
  ok = BrotliEncoderInitDictionaryHash(dict, kStaticDictionaryHashWords,
                                       kStaticDictionaryHashLengths);
  if (!ok) return BROTLI_FALSE;
  return BROTLI_TRUE;
}
#endif  /* BROTLI_STATIC_INIT_NONE */

#if (BROTLI_STATIC_INIT == BROTLI_STATIC_INIT_EARLY)
static BROTLI_BOOL kEarlyInitOk;
static __attribute__((constructor)) void BrotliEncoderStaticInitEarly(void) {
  kEarlyInitOk = DoBrotliEncoderStaticInit();
}
#elif (BROTLI_STATIC_INIT == BROTLI_STATIC_INIT_LAZY)
static BROTLI_BOOL kLazyInitOk;
void BrotliEncoderLazyStaticInitInner(void) {
  kLazyInitOk = DoBrotliEncoderStaticInit();
}
#  if defined(BROTLI_C_LAZY_INIT)
#    if defined(_WIN32)
static INIT_ONCE g_enc_lazy_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK WinInitEncLazy(PINIT_ONCE once, PVOID param, PVOID* ctx) {
  (void)once; (void)param; (void)ctx;
  BrotliEncoderLazyStaticInitInner();
  return TRUE;
}
void BrotliEncoderLazyStaticInit(void) {
  InitOnceExecuteOnce(&g_enc_lazy_once, WinInitEncLazy, NULL, NULL);
}
#    else
static pthread_once_t g_enc_lazy_once = PTHREAD_ONCE_INIT;
void BrotliEncoderLazyStaticInit(void) {
  pthread_once(&g_enc_lazy_once, BrotliEncoderLazyStaticInitInner);
}
#    endif
#  endif
#endif  /* BROTLI_STATIC_INIT_EARLY */

BROTLI_BOOL BrotliEncoderEnsureStaticInit(void) {
#if (BROTLI_STATIC_INIT == BROTLI_STATIC_INIT_NONE)
  return BROTLI_TRUE;
#elif (BROTLI_STATIC_INIT == BROTLI_STATIC_INIT_EARLY)
  return kEarlyInitOk;
#else
#  if defined(BROTLI_C_LAZY_INIT)
  BrotliEncoderLazyStaticInit();
#  endif
  return kLazyInitOk;
#endif
}

#if defined(__cplusplus) || defined(c_plusplus)
}  /* extern "C" */
#endif
