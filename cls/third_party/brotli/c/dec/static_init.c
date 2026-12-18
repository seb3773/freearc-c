/* Copyright 2025 Google Inc. All Rights Reserved.

   Distributed under MIT license.
   See file LICENSE for detail or copy at https://opensource.org/licenses/MIT
*/

#include "static_init.h"

#include "../common/platform.h"
#include "../common/static_init.h"

#if (BROTLI_STATIC_INIT != BROTLI_STATIC_INIT_NONE)
#include "../common/dictionary.h"
#include "prefix.h"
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
static BROTLI_BOOL DoBrotliDecoderStaticInit(void) {
  BROTLI_BOOL ok = BrotliDecoderInitCmdLut(kCmdLut);
  if (!ok) return BROTLI_FALSE;
  return BROTLI_TRUE;
}
#endif  /* BROTLI_STATIC_INIT_NONE */

#if (BROTLI_STATIC_INIT == BROTLI_STATIC_INIT_EARLY)
static BROTLI_BOOL kEarlyInitOk;
static __attribute__((constructor)) void BrotliDecoderStaticInitEarly(void) {
  kEarlyInitOk = DoBrotliDecoderStaticInit();
}
#elif (BROTLI_STATIC_INIT == BROTLI_STATIC_INIT_LAZY)
static BROTLI_BOOL kLazyInitOk;
void BrotliDecoderLazyStaticInitInner(void) {
  kLazyInitOk = DoBrotliDecoderStaticInit();
}
#  if defined(BROTLI_C_LAZY_INIT)
#    if defined(_WIN32)
static INIT_ONCE g_dec_lazy_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK WinInitDecLazy(PINIT_ONCE once, PVOID param, PVOID* ctx) {
  (void)once; (void)param; (void)ctx;
  BrotliDecoderLazyStaticInitInner();
  return TRUE;
}
void BrotliDecoderLazyStaticInit(void) {
  InitOnceExecuteOnce(&g_dec_lazy_once, WinInitDecLazy, NULL, NULL);
}
#    else
static pthread_once_t g_dec_lazy_once = PTHREAD_ONCE_INIT;
void BrotliDecoderLazyStaticInit(void) {
  pthread_once(&g_dec_lazy_once, BrotliDecoderLazyStaticInitInner);
}
#    endif
#  endif
#endif  /* BROTLI_STATIC_INIT_EARLY */

BROTLI_BOOL BrotliDecoderEnsureStaticInit(void) {
#if (BROTLI_STATIC_INIT == BROTLI_STATIC_INIT_NONE)
  return BROTLI_TRUE;
#elif (BROTLI_STATIC_INIT == BROTLI_STATIC_INIT_EARLY)
  return kEarlyInitOk;
#else
#  if defined(BROTLI_C_LAZY_INIT)
  BrotliDecoderLazyStaticInit();
#  endif
  return kLazyInitOk;
#endif
}

#if defined(__cplusplus) || defined(c_plusplus)
}  /* extern "C" */
#endif
