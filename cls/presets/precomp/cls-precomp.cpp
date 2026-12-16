/*
 * cls-precomp.cpp - Reference ~30-line CLS v0.10 stdio bridge for external `precomp` CLI.
 * Delegates stdin -> stdout filtering to `precomp -cn -o- --` / `precomp -r -o- --` via cls_stdio_bridge.hpp.
 */

#include "cls.h"
#include "cls_stdio_bridge.hpp"

extern "C" CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback,
                                          void *instance) {
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"cls.precomp.stdio", 0);
    callback(instance, CLS_VERSION, (void *)"1.0.0", 0);
    callback(instance, CLS_THREAD_SAFE, NULL, 1);
    return CLS_OK;

  case CLS_DONE:
  case CLS_FLUSH:
    return CLS_OK;

  case CLS_PREPARE_METHOD:
    callback(instance, CLS_EXPAND_DATA, NULL, 1);
    return CLS_OK;

  case CLS_COMPRESS:
    return cls_bridge::run_stdio_filter(callback, instance, "precomp",
                                        {"-cn", "-o-", "--"});

  case CLS_DECOMPRESS:
    return cls_bridge::run_stdio_filter(callback, instance, "precomp",
                                        {"-r", "-o-", "--"});

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

