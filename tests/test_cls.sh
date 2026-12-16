#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
ARC_LIN="$ROOT_DIR/build/linux/arc"
UNARC_LIN="$ROOT_DIR/build/linux/unarc"
SFX_LIN="$ROOT_DIR/build/linux/arc.sfx"
LIBUNARC_SO="$ROOT_DIR/build/linux/libunarc.so"

ARC_WIN="$ROOT_DIR/build/win64/arc.exe"
UNARC_WIN="$ROOT_DIR/build/win64/unarc.exe"
SFX_WIN="$ROOT_DIR/build/win64/arc.sfx.exe"
UNARC_DLL="$ROOT_DIR/build/win64/unarc.dll"

ARC_ARM64="$ROOT_DIR/build/linux-arm64/arc"
UNARC_ARM64="$ROOT_DIR/build/linux-arm64/unarc"

for b in "$ARC_LIN" "$UNARC_LIN" "$SFX_LIN" "$LIBUNARC_SO"; do
  if [ ! -e "$b" ]; then
    echo "ERROR: $b missing. Build targets first." >&2
    exit 1
  fi
done

TMP="$(mktemp -d /tmp/freearc_cls_test_XXXXXX)"
trap 'rm -rf "$TMP"' EXIT

PASS=0
pass_case() { echo "  [PASS] $1"; PASS=$((PASS + 1)); }

# Write unit-test CLS v0.10 plugin exercising all opcodes & callbacks
cat > "$TMP/cls_test_plugin.c" << 'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cls.h"

#ifdef _WIN32
#define CLS_DLL_EXPORT __declspec(dllexport)
#else
#define CLS_DLL_EXPORT __attribute__((visibility("default")))
#endif

static void record_event(const char *ev) {
    const char *p = getenv("CLS_TEST_EVENTS");
    if (!p || !*p) return;
    FILE *f = fopen(p, "a");
    if (f) {
        fputs(ev, f);
        fputc('\n', f);
        fclose(f);
    }
}

static unsigned char parse_key(const char *params) {
    if (!params) return 0x5A;
    const char *k = strstr(params, "k=");
    if (!k) return 0x5A;
    return (unsigned char)strtoul(k + 2, NULL, 0);
}

CLS_DLL_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
    switch (op) {
    case CLS_INIT: {
        const char *unsafe = getenv("CLS_TEST_UNSAFE");
        callback(instance, CLS_ID, (void *)"cls.test.v010", 0);
        callback(instance, CLS_VERSION, (void *)"1.0.0", 0);
        callback(instance, CLS_THREAD_SAFE, NULL, (unsafe && *unsafe) ? 0 : 1);
        record_event("INIT");
        return CLS_OK;
    }
    case CLS_DONE:
        record_event("DONE");
        return CLS_OK;
    case CLS_PREPARE_METHOD: {
        char params[CLS_MAX_PARAMSTR_SIZE];
        memset(params, 0, sizeof(params));
        if (callback(instance, CLS_GET_PARAMSTR, params, sizeof(params)) < 0)
            return CLS_ERROR_GENERAL;
        record_event("PREPARE");
        if (strcmp(params, "bad") == 0)
            return CLS_ERROR_INVALID_COMPRESSOR;
        if (strcmp(params, "oom") == 0)
            return CLS_ERROR_NOT_ENOUGH_MEMORY;
        if (strstr(params, "raw=1") != NULL) {
            unsigned char key = parse_key(params);
            char norm[64];
            snprintf(norm, sizeof(norm), "k=0x%02x:norm", (unsigned)key);
            if (callback(instance, CLS_SET_PARAMSTR, norm, (int)strlen(norm) + 1) < 0)
                return CLS_ERROR_GENERAL;
        }
        int th = callback(instance, CLS_THREADS, NULL, 0);
        if (th < 100)
            return CLS_ERROR_GENERAL;
        callback(instance, CLS_MEMORY, NULL, 2 * 1024 * 1024);
        callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, 1024 * 1024);
        callback(instance, CLS_DECOMPRESSOR_VERSION, NULL, 10);
        callback(instance, CLS_BLOCK, NULL, 65536);
        callback(instance, CLS_EXPAND_DATA, NULL, 1);
        return CLS_OK;
    }
    case CLS_COMPRESS: {
        char params[CLS_MAX_PARAMSTR_SIZE];
        memset(params, 0, sizeof(params));
        if (callback(instance, CLS_GET_PARAMSTR, params, sizeof(params)) < 0)
            return CLS_ERROR_GENERAL;
        unsigned char key = parse_key(params);
        const int BUFSZ = 4096;
        unsigned char *buf = NULL;
        if (callback(instance, CLS_MALLOC, &buf, BUFSZ) != CLS_OK || !buf)
            return CLS_ERROR_NOT_ENOUGH_MEMORY;

        unsigned char hdr[5] = { 'C', 'L', 'S', 'T', key };
        if (callback(instance, CLS_FULL_WRITE, hdr, 5) != 5) {
            callback(instance, CLS_FREE, buf, 0);
            return CLS_ERROR_WRITE;
        }
        for (;;) {
            int n = callback(instance, CLS_PARTIAL_READ, buf, BUFSZ);
            if (n < 0) {
                callback(instance, CLS_FREE, buf, 0);
                return n;
            }
            if (n == 0)
                break;
            for (int i = 0; i < n; i++)
                buf[i] ^= key;
            int w = callback(instance, CLS_FULL_WRITE, buf, n);
            if (w != n) {
                callback(instance, CLS_FREE, buf, 0);
                return w < 0 ? w : CLS_ERROR_WRITE;
            }
        }
        callback(instance, CLS_FREE, buf, 0);
        return CLS_OK;
    }
    case CLS_DECOMPRESS: {
        unsigned char hdr[5] = {0};
        int hr = callback(instance, CLS_FULL_READ, hdr, 5);
        if (hr < 0)
            return hr;
        if (hr != 5 || memcmp(hdr, "CLST", 4) != 0)
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        unsigned char key = hdr[4];

        const int BUFSZ = 4096;
        unsigned char *buf = NULL;
        if (callback(instance, CLS_MALLOC, &buf, BUFSZ) != CLS_OK || !buf)
            return CLS_ERROR_NOT_ENOUGH_MEMORY;

        for (;;) {
            int n = callback(instance, CLS_PARTIAL_READ, buf, BUFSZ);
            if (n < 0) {
                callback(instance, CLS_FREE, buf, 0);
                return n;
            }
            if (n == 0)
                break;
            for (int i = 0; i < n; i++)
                buf[i] ^= key;
            int w = callback(instance, CLS_FULL_WRITE, buf, n);
            if (w != n) {
                callback(instance, CLS_FREE, buf, 0);
                return w < 0 ? w : CLS_ERROR_WRITE;
            }
        }
        callback(instance, CLS_FREE, buf, 0);
        return CLS_OK;
    }
    default:
        return CLS_ERROR_NOT_IMPLEMENTED;
    }
}
EOF

echo "=================================================================="
echo " Starting FreeArc CLS Host (v0.10) Integration Test Suite"
echo " Workspace: $ROOT_DIR"
echo " Temp dir : $TMP"
echo "=================================================================="

# Create deterministic payload > 64 KiB
mkdir -p "$TMP/payload/sub"
python3 - <<PY
import os
open("$TMP/payload/hello.txt", "wb").write(b"Hello CLS v0.10 plugin ecosystem!\n" * 4000)
open("$TMP/payload/sub/bin.dat", "wb").write(bytes((i * 37) & 0xFF for i in range(98304)))
PY

# 1. Linux x86_64: exe dir, -cfg- (no arc.ini), SFX, libunarc.so, ini_dir
gcc -O2 -shared -fPIC -Wall -Wextra -I"$ROOT_DIR/src/Compression/_CLS" \
  "$TMP/cls_test_plugin.c" -o "$TMP/cls-test.so"

mkdir -p "$TMP/lin_bin" "$TMP/lin_out1" "$TMP/lin_out2" "$TMP/lin_out_sfx"
cp "$ARC_LIN" "$TMP/lin_bin/arc"
cp "$UNARC_LIN" "$TMP/lin_bin/unarc"
cp "$SFX_LIN" "$TMP/lin_bin/arc.sfx"
cp "$TMP/cls-test.so" "$TMP/lin_bin/cls-test.so"

CLS_TEST_EVENTS="$TMP/lin_events.log" \
  "$TMP/lin_bin/arc" a -cfg- -mtest:raw=1:k=0x5a "$TMP/lin_norm.arc" -dp"$TMP/payload" -r . >/dev/null
grep -q '^INIT$' "$TMP/lin_events.log"
grep -q '^PREPARE$' "$TMP/lin_events.log"
"$TMP/lin_bin/unarc" lt -cfg- "$TMP/lin_norm.arc" | grep -q 'test:k=0x5a:norm'
CLS_TEST_EVENTS="$TMP/lin_unarc_events.log" \
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_out1" "$TMP/lin_norm.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/lin_out1"
grep -q '^DONE$' "$TMP/lin_events.log"
grep -q '^DONE$' "$TMP/lin_unarc_events.log"
pass_case "Linux arc/unarc CLS v0.10 (-cfg-, CLS_INIT/PREPARE/SET_PARAMSTR/MALLOC/DONE)"

# Chained method: CLS + built-in LZMA
"$TMP/lin_bin/arc" a -cfg- -mtest:k=0x33+lzma "$TMP/lin_chain.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_out2" "$TMP/lin_chain.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/lin_out2"
pass_case "Linux CLS chained pipeline (-mtest:k=0x33+lzma) roundtrip"

# Invalid params rejected cleanly
if "$TMP/lin_bin/arc" a -cfg- -mtest:bad "$TMP/bad.arc" -dp"$TMP/payload" -r . >/dev/null 2>&1; then
  echo "ERROR: -mtest:bad should have failed" >&2
  exit 1
fi
pass_case "Linux CLS_PREPARE_METHOD rejects invalid parameters cleanly"

# Linux SFX with cls-test.so beside SFX executable
mkdir -p "$TMP/lin_sfx_dir"
cp "$TMP/cls-test.so" "$TMP/lin_sfx_dir/cls-test.so"
"$TMP/lin_bin/arc" a -cfg- -sfx -mtest:k=0x5a "$TMP/lin_sfx_dir/pkg.run" -dp"$TMP/payload" -r . >/dev/null
chmod +x "$TMP/lin_sfx_dir/pkg.run"
"$TMP/lin_sfx_dir/pkg.run" -y -d"$TMP/lin_out_sfx" >/dev/null
diff -qr "$TMP/payload" "$TMP/lin_out_sfx"
pass_case "Linux arc.sfx extracts CLS archive autonomously with cls-test.so beside SFX"

# Linux arc.ini directory discovery (cls-test.so ONLY inside ini_dir, not beside arc/unarc)
mkdir -p "$TMP/lin_no_cls_bin" "$TMP/lin_ini_only" "$TMP/lin_out_ini"
cp "$ARC_LIN" "$TMP/lin_no_cls_bin/arc"
cp "$UNARC_LIN" "$TMP/lin_no_cls_bin/unarc"
cp "$TMP/cls-test.so" "$TMP/lin_ini_only/cls-test.so"
cat > "$TMP/lin_ini_only/arc.ini" << 'EOF'
[Default options]
; Empty arc.ini in CLS dir
EOF
"$TMP/lin_no_cls_bin/arc" a -cfg="$TMP/lin_ini_only/arc.ini" -mtest:k=0x77 "$TMP/lin_ini.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_no_cls_bin/unarc" x -cfg="$TMP/lin_ini_only/arc.ini" -y -dp"$TMP/lin_out_ini" "$TMP/lin_ini.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/lin_out_ini"
pass_case "Linux discovers cls-test.so inside custom -cfg= arc.ini directory"

# Linux libunarc.so with cls-test.so ONLY beside libunarc.so (different dir from host executable)
mkdir -p "$TMP/lin_lib_dir" "$TMP/lin_host_dir" "$TMP/lin_out_lib"
cp "$LIBUNARC_SO" "$TMP/lin_lib_dir/libunarc.so"
cp "$TMP/cls-test.so" "$TMP/lin_lib_dir/cls-test.so"
cat > "$TMP/lin_lib_host.c" << 'EOF'
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include "unarc.h"
static int cb(const char *w, int64_t a, int64_t b, char *s, size_t c, void *u) {
    (void)w;(void)a;(void)b;(void)s;(void)c;(void)u; return 0;
}
int main(int argc, char **argv) {
    void *h = dlopen(argv[1], RTLD_NOW);
    if (!h) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 2; }
    typedef int (*run_fn)(int, const char * const *, unarc_callback, void *);
    typedef void (*clean_fn)(void);
    run_fn run = (run_fn)dlsym(h, "unarc_run");
    clean_fn clean = (clean_fn)dlsym(h, "unarc_cleanup");
    if (!run || !clean) return 3;
    const char *args[] = { "x", "-y", "-cfg-", argv[2], argv[3], NULL };
    int rc = run(5, args, cb, NULL);
    clean();
    dlclose(h);
    return rc == 0 ? 0 : 4;
}
EOF
gcc -O2 -I"$ROOT_DIR/src" "$TMP/lin_lib_host.c" -ldl -o "$TMP/lin_host_dir/host_lib"
"$TMP/lin_host_dir/host_lib" "$TMP/lin_lib_dir/libunarc.so" "-dp$TMP/lin_out_lib" "$TMP/lin_norm.arc"
diff -qr "$TMP/payload" "$TMP/lin_out_lib"
pass_case "Linux libunarc.so resolves cls-test.so alongside libunarc.so via dladdr"

# 2. Win64 under Wine (cls-test.dll + unarc.dll + arc.sfx.exe + cross-compat Linux<->Win64)
if command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  x86_64-w64-mingw32-gcc -O2 -shared -s -I"$ROOT_DIR/src/Compression/_CLS" \
    "$TMP/cls_test_plugin.c" -o "$TMP/cls-test.dll"

  mkdir -p "$TMP/win_bin" "$TMP/win_out1" "$TMP/win_out_from_lin" "$TMP/win_from_win_on_lin"
  cp "$ARC_WIN" "$TMP/win_bin/arc.exe"
  cp "$UNARC_WIN" "$TMP/win_bin/unarc.exe"
  cp "$SFX_WIN" "$TMP/win_bin/arc.sfx.exe"
  cp "$TMP/cls-test.dll" "$TMP/win_bin/cls-test.dll"
  # Also drop a dummy DLL exporting no ClsMain and a corrupt bogus DLL to ensure safe skip
  echo 'int __stdcall DllMain(void*h,unsigned r,void*p){(void)h;(void)r;(void)p;return 1;}' | \
    x86_64-w64-mingw32-gcc -shared -x c - -o "$TMP/win_bin/cls-nocls.dll"
  printf "NOT_A_PE_DLL_32BIT_OR_BOGUS" > "$TMP/win_bin/cls-bogus.dll"

  (cd "$TMP/payload" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mtest:raw=1:k=0x5a "$TMP/win_norm.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_out1")" "$(winepath -w "$TMP/win_norm.arc")" >/dev/null
  diff -qr "$TMP/payload" "$TMP/win_out1"

  # Cross-compat: Linux arc archive -> Win64 unarc.exe, Win64 arc.exe archive -> Linux unarc
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_out_from_lin")" "$(winepath -w "$TMP/lin_norm.arc")" >/dev/null
  diff -qr "$TMP/payload" "$TMP/win_out_from_lin"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/win_from_win_on_lin" "$TMP/win_norm.arc" >/dev/null
  diff -qr "$TMP/payload" "$TMP/win_from_win_on_lin"
  pass_case "Win64 arc.exe/unarc.exe CLS v0.10 + Linux<->Win64 cross-compatibility + safe bogus DLL skip"

  # Win64 SFX with cls-test.dll beside SFX
  mkdir -p "$TMP/win_sfx_dir" "$TMP/win_out_sfx"
  cp "$TMP/cls-test.dll" "$TMP/win_sfx_dir/cls-test.dll"
  (cd "$TMP/payload" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -sfx -mtest:k=0x5a "$TMP/win_sfx_dir/setup.exe" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_sfx_dir/setup.exe" -y -d"$(winepath -w "$TMP/win_out_sfx")" >/dev/null
  diff -qr "$TMP/payload" "$TMP/win_out_sfx"
  pass_case "Win64 arc.sfx.exe extracts CLS archive autonomously with cls-test.dll beside SFX"

  # Win64 unarc.dll in separate directory from host exe + cls-test.dll in ini_dir too
  mkdir -p "$TMP/win_dll_only" "$TMP/win_host_only" "$TMP/win_out_dll" "$TMP/win_ini_only" "$TMP/win_out_dll_ini"
  cp "$UNARC_DLL" "$TMP/win_dll_only/unarc.dll"
  cp "$TMP/cls-test.dll" "$TMP/win_dll_only/cls-test.dll"
  cat > "$TMP/win_host.c" << 'EOF'
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#define UNARC_STATIC
#include "unarc.h"
static int cb(const char *w, int64_t a, int64_t b, char *s, size_t c, void *u) {
    (void)w;(void)a;(void)b;(void)s;(void)c;(void)u; return 0;
}
int main(int argc, char **argv) {
    HMODULE h = LoadLibraryA(argv[1]);
    if (!h) return 10;
    typedef int (UNARC_CALL *run_fn)(int, const char * const *, unarc_callback, void *);
    typedef void (UNARC_CALL *clean_fn)(void);
    run_fn run = (run_fn)GetProcAddress(h, "unarc_run");
    clean_fn clean = (clean_fn)GetProcAddress(h, "unarc_cleanup");
    if (!run || !clean) return 11;
    const char *args[] = { "x", "-y", argv[2], argv[3], argv[4], NULL };
    int rc = run(5, args, cb, NULL);
    clean();
    FreeLibrary(h);
    return rc == 0 ? 0 : 12;
}
EOF
  x86_64-w64-mingw32-gcc -O2 -I"$ROOT_DIR/src" "$TMP/win_host.c" -o "$TMP/win_host_only/host_dll.exe"
  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_out_dll")" "$(winepath -w "$TMP/win_norm.arc")"
  diff -qr "$TMP/payload" "$TMP/win_out_dll"
  pass_case "Win64 unarc.dll resolves cls-test.dll alongside unarc.dll via GetModuleHandleExW"

  # Win64 unarc.dll with cls-test.dll ONLY in -cfg= ini_dir
  mkdir -p "$TMP/win_dll_bare"
  cp "$UNARC_DLL" "$TMP/win_dll_bare/unarc.dll"
  cp "$TMP/cls-test.dll" "$TMP/win_ini_only/cls-test.dll"
  printf "[Default options]\n" > "$TMP/win_ini_only/arc.ini"
  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_bare/unarc.dll")" \
    "-cfg=$(winepath -w "$TMP/win_ini_only/arc.ini")" \
    "-dp$(winepath -w "$TMP/win_out_dll_ini")" "$(winepath -w "$TMP/win_norm.arc")"
  diff -qr "$TMP/payload" "$TMP/win_out_dll_ini"
  pass_case "Win64 unarc.dll resolves cls-test.dll inside custom -cfg= arc.ini directory"
fi

# 3. Linux ARM64 via QEMU
if command -v aarch64-linux-gnu-gcc >/dev/null 2>&1 && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  aarch64-linux-gnu-gcc -O2 -shared -fPIC -I"$ROOT_DIR/src/Compression/_CLS" \
    "$TMP/cls_test_plugin.c" -o "$TMP/cls-test-arm64.so"
  mkdir -p "$TMP/arm_bin" "$TMP/arm_out"
  cp "$ARC_ARM64" "$TMP/arm_bin/arc"
  cp "$UNARC_ARM64" "$TMP/arm_bin/unarc"
  cp "$TMP/cls-test-arm64.so" "$TMP/arm_bin/cls-test.so"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mtest:k=0x5a "$TMP/arm.arc" -dp"$TMP/payload" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_out" "$TMP/arm.arc" >/dev/null
  diff -qr "$TMP/payload" "$TMP/arm_out"
  pass_case "Linux ARM64 arc/unarc CLS v0.10 roundtrip via QEMU"
fi

# 4. Bundled real-world plugins: cls-zstd & cls-lz4 (Linux + Win64 cross-compat + ARM64)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-zstd.so" ] || [ ! -f "$ROOT_DIR/cls/build/linux/cls-lz4.so" ]; then
  make -C "$ROOT_DIR/cls" linux >/dev/null
fi

cp "$ROOT_DIR/cls/build/linux/cls-zstd.so" "$TMP/lin_bin/cls-zstd.so"
cp "$ROOT_DIR/cls/build/linux/cls-lz4.so"  "$TMP/lin_bin/cls-lz4.so"

mkdir -p "$TMP/zstd_out" "$TMP/zstd_4x4_out" "$TMP/lz4_out" "$TMP/lz4_hc_out"
"$TMP/lin_bin/arc" a -cfg- -mzstd:l=9:ldm "$TMP/zstd.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/zstd_out" "$TMP/zstd.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/zstd_out"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b64k:zstd:l=5 "$TMP/zstd_4x4.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/zstd_4x4_out" "$TMP/zstd_4x4.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/zstd_4x4_out"

"$TMP/lin_bin/arc" a -cfg- -mlz4 "$TMP/lz4.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lz4_out" "$TMP/lz4.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/lz4_out"

"$TMP/lin_bin/arc" a -cfg- -mrep:64m+lz4:hc:l=9:b=1m "$TMP/lz4_hc.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lz4_hc_out" "$TMP/lz4_hc.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/lz4_hc_out"

if "$TMP/lin_bin/arc" a -cfg- -mzstd:strategy=bogus "$TMP/bad_zstd.arc" -dp"$TMP/payload" -r . >/dev/null 2>&1; then
  echo "ERROR: -mzstd:strategy=bogus should have failed" >&2
  exit 1
fi
if "$TMP/lin_bin/arc" a -cfg- -mlz4:l=99 "$TMP/bad_lz4.arc" -dp"$TMP/payload" -r . >/dev/null 2>&1; then
  echo "ERROR: -mlz4:l=99 should have failed" >&2
  exit 1
fi
pass_case "Bundled cls-zstd.so & cls-lz4.so (l=9:ldm, 4x4:zstd, rep+lz4:hc, invalid param check)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-zstd.dll" ] && [ -f "$ROOT_DIR/cls/build/win64/cls-lz4.dll" ] && \
   command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-zstd.dll" "$TMP/win_bin/cls-zstd.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-lz4.dll"  "$TMP/win_bin/cls-lz4.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-zstd.dll" "$TMP/win_dll_only/cls-zstd.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-lz4.dll"  "$TMP/win_dll_only/cls-lz4.dll"

  mkdir -p "$TMP/win_zstd_out" "$TMP/win_lz4_out" "$TMP/win_dll_zstd_out" "$TMP/lin_from_win_zstd"
  (cd "$TMP/payload" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mzstd:l=11 "$TMP/win_zstd.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_zstd_out")" "$(winepath -w "$TMP/win_zstd.arc")" >/dev/null
  diff -qr "$TMP/payload" "$TMP/win_zstd_out"

  # Cross-compat: Win64 zstd -> Linux unarc, Linux zstd/lz4 -> Win64 unarc.exe & unarc.dll
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_zstd" "$TMP/win_zstd.arc" >/dev/null
  diff -qr "$TMP/payload" "$TMP/lin_from_win_zstd"

  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_lz4_out")" "$(winepath -w "$TMP/lz4_hc.arc")" >/dev/null
  diff -qr "$TMP/payload" "$TMP/win_lz4_out"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_zstd_out")" "$(winepath -w "$TMP/zstd.arc")"
  diff -qr "$TMP/payload" "$TMP/win_dll_zstd_out"
  pass_case "Bundled Win64 cls-zstd.dll & cls-lz4.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

echo "=================================================================="
echo " CLS Host Integration Tests Summary: $PASS passed, 0 failed"
echo "=================================================================="

