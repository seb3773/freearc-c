/* Copyright 2013 Google Inc. All Rights Reserved.

   Distributed under MIT license.
   See file LICENSE for detail or copy at https://opensource.org/licenses/MIT
*/

#include "dictionary.h"
#include "platform.h"

#if defined(BROTLI_LZ0_DICTIONARY_DATA)
#  if defined(_WIN32)
#    ifndef WIN32_LEAN_AND_MEAN
#      define WIN32_LEAN_AND_MEAN
#    endif
#    include <windows.h>
#  else
#    include <pthread.h>
#  endif
#  define LZ0DEC_STATIC
#  define LZ0DEC_IMPLEMENTATION
#  include "lz0dec_min.h"
#  include "dictionary_lz0.h"
#endif

#if defined(__cplusplus) || defined(c_plusplus)
extern "C" {
#endif

#if defined(BROTLI_LZ0_DICTIONARY_DATA)
static uint8_t g_brotli_dict_buf[BROTLI_DICT_UNCOMPRESSED_SIZE];
static BROTLI_MODEL("small") BrotliDictionary kBrotliDictionary = {
#elif !defined(BROTLI_EXTERNAL_DICTIONARY_DATA)
/* Embed kBrotliDictionaryData */
#include "dictionary_inc.h"
static const BROTLI_MODEL("small") BrotliDictionary kBrotliDictionary = {
#else
static BROTLI_MODEL("small") BrotliDictionary kBrotliDictionary = {
#endif
  /* size_bits_by_length */
  {
    0, 0, 0, 0, 10, 10, 11, 11,
    10, 10, 10, 10, 10, 9, 9, 8,
    7, 7, 8, 7, 7, 6, 6, 5,
    5, 0, 0, 0, 0, 0, 0, 0
  },

  /* offsets_by_length */
  {
    0, 0, 0, 0, 0, 4096, 9216, 21504,
    35840, 44032, 53248, 63488, 74752, 87040, 93696, 100864,
    104704, 106752, 108928, 113536, 115968, 118528, 119872, 121280,
    122016, 122784, 122784, 122784, 122784, 122784, 122784, 122784
  },

  /* data_size ==  sizeof(kBrotliDictionaryData) */
  122784,

  /* data */
#if defined(BROTLI_LZ0_DICTIONARY_DATA) || defined(BROTLI_EXTERNAL_DICTIONARY_DATA)
  NULL
#else
  kBrotliDictionaryData
#endif
};

#if defined(BROTLI_LZ0_DICTIONARY_DATA)
static void UnpackBrotliDictionaryOnce(void) {
  int64_t decoded = lz0dec_min_ex(
      kBrotliDictionaryLz0, BROTLI_DICT_COMPRESSED_SIZE,
      g_brotli_dict_buf, BROTLI_DICT_UNCOMPRESSED_SIZE);
  if (decoded == (int64_t)BROTLI_DICT_UNCOMPRESSED_SIZE) {
    kBrotliDictionary.data = g_brotli_dict_buf;
  }
}

#  if defined(_WIN32)
static INIT_ONCE g_brotli_dict_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK WinInitBrotliDict(PINIT_ONCE once, PVOID param, PVOID* ctx) {
  (void)once; (void)param; (void)ctx;
  UnpackBrotliDictionaryOnce();
  return TRUE;
}
static void EnsureBrotliDictionary(void) {
  InitOnceExecuteOnce(&g_brotli_dict_once, WinInitBrotliDict, NULL, NULL);
}
#  else
static pthread_once_t g_brotli_dict_once = PTHREAD_ONCE_INIT;
static void EnsureBrotliDictionary(void) {
  pthread_once(&g_brotli_dict_once, UnpackBrotliDictionaryOnce);
}
#  endif
#endif

const BrotliDictionary* BrotliGetDictionary(void) {
#if defined(BROTLI_LZ0_DICTIONARY_DATA)
  EnsureBrotliDictionary();
#endif
  return &kBrotliDictionary;
}

void BrotliSetDictionaryData(const uint8_t* data) {
#if defined(BROTLI_EXTERNAL_DICTIONARY_DATA) && !defined(BROTLI_LZ0_DICTIONARY_DATA)
  if (!!data && !kBrotliDictionary.data) {
    kBrotliDictionary.data = data;
  }
#else
  BROTLI_UNUSED(data);  // Appease -Werror=unused-parameter
#endif
}

#if defined(__cplusplus) || defined(c_plusplus)
}  /* extern "C" */
#endif
