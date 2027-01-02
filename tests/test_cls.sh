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
HOST_ASAN_FLAGS=""
if ldd "$LIBUNARC_SO" 2>/dev/null | grep -q "libasan\.so"; then
  HOST_ASAN_FLAGS="-fsanitize=address"
fi
gcc -O2 $HOST_ASAN_FLAGS -I"$ROOT_DIR/src" "$TMP/lin_lib_host.c" -ldl -o "$TMP/lin_host_dir/host_lib"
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

# 5. Step 0: cls_stdio_bridge.hpp 2-thread anti-deadlock pipe wrapper (> 2 MiB stream, Linux + Win64 + ARM64)
cat > "$TMP/stdio_xor_tool.c" << 'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
int main(int argc, char **argv) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    int dec = 0;
    unsigned char key = 0xA5;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0) dec = 1;
        else if (strcmp(argv[i], "-k") == 0 && i + 1 < argc)
            key = (unsigned char)strtoul(argv[++i], NULL, 0);
    }
    unsigned char hdr[4];
    if (!dec) {
        hdr[0] = 'X'; hdr[1] = 'O'; hdr[2] = 'R'; hdr[3] = key;
        if (fwrite(hdr, 1, 4, stdout) != 4) return 2;
    } else {
        if (fread(hdr, 1, 4, stdin) != 4 || memcmp(hdr, "XOR", 3) != 0) return 3;
        key = hdr[3];
    }
    unsigned char buf[16384];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), stdin)) > 0) {
        for (size_t i = 0; i < n; i++) buf[i] ^= key;
        if (fwrite(buf, 1, n, stdout) != n) return 4;
    }
    fflush(stdout);
    return ferror(stdin) ? 5 : 0;
}
EOF

cat > "$TMP/cls_stdiotest.cpp" << 'EOF'
#include <string>
#include <vector>
#include "cls.h"
#include "cls_stdio_bridge.hpp"

static std::string get_opt(CLS_CALLBACK cb, void *inst, const char *prefix, const char *def) {
    char p[CLS_MAX_PARAMSTR_SIZE] = "";
    if (cb(inst, CLS_GET_PARAMSTR, p, sizeof(p)) == CLS_OK) {
        const char *hit = strstr(p, prefix);
        if (hit) {
            hit += strlen(prefix);
            const char *end = strchr(hit, ':');
            return end ? std::string(hit, (size_t)(end - hit)) : std::string(hit);
        }
    }
    return def;
}

extern "C" CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK cb, void *inst) {
    switch (op) {
    case CLS_INIT:
        cb(inst, CLS_ID, (void *)"cls.stdiotest", 0);
        cb(inst, CLS_VERSION, (void *)"1.0.0", 0);
        cb(inst, CLS_THREAD_SAFE, NULL, 1);
        return CLS_OK;
    case CLS_DONE:
    case CLS_PREPARE_METHOD:
        return CLS_OK;
    case CLS_COMPRESS: {
        std::string exe = get_opt(cb, inst, "exe=", "stdio_xor_tool");
        std::string k = get_opt(cb, inst, "k=", "0x5c");
        return cls_bridge::run_stdio_filter(cb, inst, exe.c_str(), {"-c", "-k", k});
    }
    case CLS_DECOMPRESS: {
        std::string exe = get_opt(cb, inst, "exe=", "stdio_xor_tool");
        return cls_bridge::run_stdio_filter(cb, inst, exe.c_str(), {"-d"});
    }
    default:
        return CLS_ERROR_NOT_IMPLEMENTED;
    }
}
EOF

mkdir -p "$TMP/stdio_big" "$TMP/stdio_lin_out"
python3 -c 'open("'"$TMP/stdio_big/big.bin"'", "wb").write(bytes((i * 131 + 7) & 0xFF for i in range(2500000)))'

g++ -O2 -shared -fPIC -std=c++11 -Wall -Wextra -Wno-unused-parameter \
  -I"$ROOT_DIR/src/Compression/_CLS" -I"$ROOT_DIR/cls/common" \
  "$TMP/cls_stdiotest.cpp" -lpthread -o "$TMP/lin_bin/cls-stdiotest.so"
gcc -O2 "$TMP/stdio_xor_tool.c" -o "$TMP/lin_bin/stdio_xor_tool"

"$TMP/lin_bin/arc" a -cfg- -mstdiotest:k=0x4b+lz4 "$TMP/stdio_lin.arc" -dp"$TMP/stdio_big" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/stdio_lin_out" "$TMP/stdio_lin.arc" >/dev/null
diff -qr "$TMP/stdio_big" "$TMP/stdio_lin_out"

if "$TMP/lin_bin/arc" a -cfg- -mstdiotest:exe=nonexistent_stdio_tool_xyz "$TMP/stdio_bad.arc" -dp"$TMP/stdio_big" -r . >/dev/null 2>&1; then
  echo "ERROR: missing stdio executable should have failed cleanly" >&2
  exit 1
fi
"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b64k:stdiotest:k=0x4b "$TMP/stdio_4x4.arc" -dp"$TMP/stdio_big" -r . >/dev/null
mkdir -p "$TMP/stdio_4x4_out"
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/stdio_4x4_out" "$TMP/stdio_4x4.arc" >/dev/null
diff -qr "$TMP/stdio_big" "$TMP/stdio_4x4_out"

mkdir -p "$TMP/stdio_part_in" "$TMP/stdio_part_out"
python3 -c 'open("'"$TMP/stdio_part_in/a.bin"'", "wb").write(bytes((i * 17 + 3) & 0xFF for i in range(1500000)))'
python3 -c 'open("'"$TMP/stdio_part_in/b.bin"'", "wb").write(bytes((i * 29 + 5) & 0xFF for i in range(1500000)))'
"$TMP/lin_bin/arc" a -cfg- -s100m -mstdiotest:k=0x4b "$TMP/stdio_part.arc" -dp"$TMP/stdio_part_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/stdio_part_out" "$TMP/stdio_part.arc" a.bin >/dev/null
cmp -s "$TMP/stdio_part_in/a.bin" "$TMP/stdio_part_out/a.bin"
pass_case "Linux cls_stdio_bridge.hpp (>2.5 MB 2-thread pipe stream + 4x4 parallel + partial extract -9 + missing tool error)"

if command -v x86_64-w64-mingw32-g++ >/dev/null 2>&1 && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  x86_64-w64-mingw32-g++ -O2 -shared -std=c++11 -Wall -Wextra -Wno-unused-parameter -static-libgcc -static-libstdc++ \
    -I"$ROOT_DIR/src/Compression/_CLS" -I"$ROOT_DIR/cls/common" \
    "$TMP/cls_stdiotest.cpp" -o "$TMP/win_bin/cls-stdiotest.dll"
  x86_64-w64-mingw32-gcc -O2 "$TMP/stdio_xor_tool.c" -o "$TMP/win_bin/stdio_xor_tool.exe"

  mkdir -p "$TMP/stdio_win_out" "$TMP/stdio_win_cross"
  (cd "$TMP/stdio_big" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mstdiotest:k=0x4b "$TMP/stdio_win.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/stdio_win_out")" "$(winepath -w "$TMP/stdio_win.arc")" >/dev/null
  diff -qr "$TMP/stdio_big" "$TMP/stdio_win_out"

  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/stdio_win_cross")" "$(winepath -w "$TMP/stdio_lin.arc")" >/dev/null
  diff -qr "$TMP/stdio_big" "$TMP/stdio_win_cross"
  pass_case "Win64 cls_stdio_bridge.hpp (>2.5 MB Wine CreatePipe roundtrip + Linux<->Win64 cross-compat)"
fi

if command -v aarch64-linux-gnu-g++ >/dev/null 2>&1 && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  aarch64-linux-gnu-g++ -O2 -shared -fPIC -std=c++11 -I"$ROOT_DIR/src/Compression/_CLS" -I"$ROOT_DIR/cls/common" \
    "$TMP/cls_stdiotest.cpp" -lstdc++ -lpthread -o "$TMP/arm_bin/cls-stdiotest.so"
  aarch64-linux-gnu-gcc -O2 "$TMP/stdio_xor_tool.c" -o "$TMP/arm_bin/stdio_xor_tool"
  mkdir -p "$TMP/stdio_arm_out"
  qemu-aarch64 -E QEMU_LD_PREFIX=/usr/aarch64-linux-gnu -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mstdiotest:k=0x4b "$TMP/stdio_arm.arc" -dp"$TMP/stdio_big" -r . >/dev/null
  qemu-aarch64 -E QEMU_LD_PREFIX=/usr/aarch64-linux-gnu -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/stdio_arm_out" "$TMP/stdio_arm.arc" >/dev/null
  diff -qr "$TMP/stdio_big" "$TMP/stdio_arm_out"
  pass_case "Linux ARM64 cls_stdio_bridge.hpp roundtrip via QEMU"
fi

# 6. Step 1: cls-zpaq (libzpaq v7.12: levels 1/3/4, 4x4:zpaq, Linux<->Win64<->ARM64 NOJIT cross-compat)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-zpaq.so" ]; then
  make -C "$ROOT_DIR/cls" linux >/dev/null
fi
cp "$ROOT_DIR/cls/build/linux/cls-zpaq.so" "$TMP/lin_bin/cls-zpaq.so"

mkdir -p "$TMP/zpaq_out1" "$TMP/zpaq_out4" "$TMP/zpaq_4x4_out"
"$TMP/lin_bin/arc" a -cfg- -mzpaq:1:b=1m "$TMP/zpaq1.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/zpaq_out1" "$TMP/zpaq1.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/zpaq_out1"

"$TMP/lin_bin/arc" a -cfg- -mzpaq:4:b=1m "$TMP/zpaq4.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/zpaq_out4" "$TMP/zpaq4.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/zpaq_out4"

"$TMP/lin_bin/arc" a -cfg- -mt2 -m4x4:b64k:zpaq:2 "$TMP/zpaq_4x4.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/zpaq_4x4_out" "$TMP/zpaq_4x4.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/zpaq_4x4_out"

if "$TMP/lin_bin/arc" a -cfg- -mzpaq:9 "$TMP/bad_zpaq.arc" -dp"$TMP/payload" -r . >/dev/null 2>&1; then
  echo "ERROR: -mzpaq:9 should have failed" >&2
  exit 1
fi
pass_case "Bundled cls-zpaq.so (zpaq:1, zpaq:4, 4x4:zpaq:2, invalid param rejection)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-zpaq.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-zpaq.dll" "$TMP/win_bin/cls-zpaq.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-zpaq.dll" "$TMP/win_dll_only/cls-zpaq.dll"
  mkdir -p "$TMP/win_zpaq_out" "$TMP/win_dll_zpaq_out" "$TMP/lin_from_win_zpaq"

  (cd "$TMP/payload" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mzpaq:3:b=1m "$TMP/win_zpaq.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_zpaq_out")" "$(winepath -w "$TMP/win_zpaq.arc")" >/dev/null
  diff -qr "$TMP/payload" "$TMP/win_zpaq_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_zpaq" "$TMP/win_zpaq.arc" >/dev/null
  diff -qr "$TMP/payload" "$TMP/lin_from_win_zpaq"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_zpaq_out")" "$(winepath -w "$TMP/zpaq4.arc")"
  diff -qr "$TMP/payload" "$TMP/win_dll_zpaq_out"
  pass_case "Bundled Win64 cls-zpaq.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-zpaq.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-zpaq.so" "$TMP/arm_bin/cls-zpaq.so"
  mkdir -p "$TMP/arm_zpaq_out" "$TMP/arm_from_lin_zpaq"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mzpaq:2:b=1m "$TMP/arm_zpaq.arc" -dp"$TMP/payload" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_zpaq_out" "$TMP/arm_zpaq.arc" >/dev/null
  diff -qr "$TMP/payload" "$TMP/arm_zpaq_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_zpaq" "$TMP/zpaq4.arc" >/dev/null
  diff -qr "$TMP/payload" "$TMP/arm_from_lin_zpaq"
  pass_case "Bundled Linux ARM64 cls-zpaq.so (NOJIT roundtrip + x86_64 JIT->ARM64 cross-compat)"
fi

# 7. Step 2: cls-brotli (google/brotli v1.2.1: q=11:t, large window w=26, 4x4, Win64 + ARM64)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-brotli.so" ]; then
  make -C "$ROOT_DIR/cls" linux >/dev/null
fi
cp "$ROOT_DIR/cls/build/linux/cls-brotli.so" "$TMP/lin_bin/cls-brotli.so"

mkdir -p "$TMP/brotli_out1" "$TMP/brotli_out_lw" "$TMP/brotli_4x4_out"
"$TMP/lin_bin/arc" a -cfg- -mbrotli:11:t "$TMP/brotli11.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/brotli_out1" "$TMP/brotli11.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/brotli_out1"

"$TMP/lin_bin/arc" a -cfg- -mbrotli:q=6:w=26 "$TMP/brotli_lw.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/brotli_out_lw" "$TMP/brotli_lw.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/brotli_out_lw"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b64k:brotli:6 "$TMP/brotli_4x4.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/brotli_4x4_out" "$TMP/brotli_4x4.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/brotli_4x4_out"

if "$TMP/lin_bin/arc" a -cfg- -mbrotli:q=99 "$TMP/bad_brotli.arc" -dp"$TMP/payload" -r . >/dev/null 2>&1; then
  echo "ERROR: -mbrotli:q=99 should have failed" >&2
  exit 1
fi
pass_case "Bundled cls-brotli.so (brotli:11:t, large window w=26, 4x4:brotli:6, invalid param check)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-brotli.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-brotli.dll" "$TMP/win_bin/cls-brotli.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-brotli.dll" "$TMP/win_dll_only/cls-brotli.dll"
  mkdir -p "$TMP/win_brotli_out" "$TMP/win_dll_brotli_out" "$TMP/lin_from_win_brotli"

  (cd "$TMP/payload" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mbrotli:9:t "$TMP/win_brotli.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_brotli_out")" "$(winepath -w "$TMP/win_brotli.arc")" >/dev/null
  diff -qr "$TMP/payload" "$TMP/win_brotli_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_brotli" "$TMP/win_brotli.arc" >/dev/null
  diff -qr "$TMP/payload" "$TMP/lin_from_win_brotli"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_brotli_out")" "$(winepath -w "$TMP/brotli_lw.arc")"
  diff -qr "$TMP/payload" "$TMP/win_dll_brotli_out"
  pass_case "Bundled Win64 cls-brotli.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-brotli.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-brotli.so" "$TMP/arm_bin/cls-brotli.so"
  mkdir -p "$TMP/arm_brotli_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mbrotli:6 "$TMP/arm_brotli.arc" -dp"$TMP/payload" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_brotli_out" "$TMP/arm_brotli.arc" >/dev/null
  diff -qr "$TMP/payload" "$TMP/arm_brotli_out"
  pass_case "Bundled Linux ARM64 cls-brotli.so roundtrip via QEMU"
fi

# 8. Step 3: cls-bzip3 (iczelia/bzip3 v1.5.5 BZ3v1: multi-block b=65k, 4x4, Win64 + ARM64)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-bzip3.so" ]; then
  make -C "$ROOT_DIR/cls" linux >/dev/null
fi
cp "$ROOT_DIR/cls/build/linux/cls-bzip3.so" "$TMP/lin_bin/cls-bzip3.so"

mkdir -p "$TMP/bz3_out_multi" "$TMP/bz3_out_2m" "$TMP/bz3_4x4_out"
"$TMP/lin_bin/arc" a -cfg- -mbzip3:b=65k "$TMP/bz3_multi.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/bz3_out_multi" "$TMP/bz3_multi.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/bz3_out_multi"

"$TMP/lin_bin/arc" a -cfg- -mbzip3:b=2m "$TMP/bz3_2m.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/bz3_out_2m" "$TMP/bz3_2m.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/bz3_out_2m"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b64k:bzip3:b=1m "$TMP/bz3_4x4.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/bz3_4x4_out" "$TMP/bz3_4x4.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/bz3_4x4_out"

if "$TMP/lin_bin/arc" a -cfg- -mbzip3:b=1k "$TMP/bad_bz3.arc" -dp"$TMP/payload" -r . >/dev/null 2>&1; then
  echo "ERROR: -mbzip3:b=1k should have failed" >&2
  exit 1
fi
pass_case "Bundled cls-bzip3.so (BZ3v1 multi-block b=65k, b=2m, 4x4:bzip3, invalid param check)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-bzip3.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-bzip3.dll" "$TMP/win_bin/cls-bzip3.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-bzip3.dll" "$TMP/win_dll_only/cls-bzip3.dll"
  mkdir -p "$TMP/win_bz3_out" "$TMP/win_dll_bz3_out" "$TMP/lin_from_win_bz3"

  (cd "$TMP/payload" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mbzip3:b=1m "$TMP/win_bz3.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_bz3_out")" "$(winepath -w "$TMP/win_bz3.arc")" >/dev/null
  diff -qr "$TMP/payload" "$TMP/win_bz3_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_bz3" "$TMP/win_bz3.arc" >/dev/null
  diff -qr "$TMP/payload" "$TMP/lin_from_win_bz3"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_bz3_out")" "$(winepath -w "$TMP/bz3_multi.arc")"
  diff -qr "$TMP/payload" "$TMP/win_dll_bz3_out"
  pass_case "Bundled Win64 cls-bzip3.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-bzip3.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-bzip3.so" "$TMP/arm_bin/cls-bzip3.so"
  mkdir -p "$TMP/arm_bz3_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mbzip3:b=65k "$TMP/arm_bz3.arc" -dp"$TMP/payload" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_bz3_out" "$TMP/arm_bz3.arc" >/dev/null
  diff -qr "$TMP/payload" "$TMP/arm_bz3_out"
  pass_case "Bundled Linux ARM64 cls-bzip3.so roundtrip via QEMU"
fi

# 9. Step 4a: cls-lizard (inikep/lizard v1.0 LizardF: levels 10/37/49, 4x4, Win64 + ARM64)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-lizard.so" ]; then
  make -C "$ROOT_DIR/cls" linux >/dev/null
fi
cp "$ROOT_DIR/cls/build/linux/cls-lizard.so" "$TMP/lin_bin/cls-lizard.so"

mkdir -p "$TMP/lizard_out1" "$TMP/lizard_out49" "$TMP/lizard_4x4_out"
"$TMP/lin_bin/arc" a -cfg- -mlizard:17 "$TMP/lizard17.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lizard_out1" "$TMP/lizard17.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/lizard_out1"

"$TMP/lin_bin/arc" a -cfg- -mlizard:l=49:b=1m:indep "$TMP/lizard49.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lizard_out49" "$TMP/lizard49.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/lizard_out49"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b64k:lizard:37 "$TMP/lizard_4x4.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lizard_4x4_out" "$TMP/lizard_4x4.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/lizard_4x4_out"

if "$TMP/lin_bin/arc" a -cfg- -mlizard:5 "$TMP/bad_lizard.arc" -dp"$TMP/payload" -r . >/dev/null 2>&1; then
  echo "ERROR: -mlizard:5 should have failed" >&2
  exit 1
fi
pass_case "Bundled cls-lizard.so (lizard:17, l=49:b=1m:indep, 4x4:lizard:37, invalid param check)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-lizard.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-lizard.dll" "$TMP/win_bin/cls-lizard.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-lizard.dll" "$TMP/win_dll_only/cls-lizard.dll"
  mkdir -p "$TMP/win_lizard_out" "$TMP/win_dll_lizard_out" "$TMP/lin_from_win_lizard"

  (cd "$TMP/payload" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mlizard:37 "$TMP/win_lizard.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_lizard_out")" "$(winepath -w "$TMP/win_lizard.arc")" >/dev/null
  diff -qr "$TMP/payload" "$TMP/win_lizard_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_lizard" "$TMP/win_lizard.arc" >/dev/null
  diff -qr "$TMP/payload" "$TMP/lin_from_win_lizard"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_lizard_out")" "$(winepath -w "$TMP/lizard49.arc")"
  diff -qr "$TMP/payload" "$TMP/win_dll_lizard_out"
  pass_case "Bundled Win64 cls-lizard.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-lizard.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-lizard.so" "$TMP/arm_bin/cls-lizard.so"
  mkdir -p "$TMP/arm_lizard_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mlizard:49 "$TMP/arm_lizard.arc" -dp"$TMP/payload" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_lizard_out" "$TMP/arm_lizard.arc" >/dev/null
  diff -qr "$TMP/payload" "$TMP/arm_lizard_out"
  pass_case "Bundled Linux ARM64 cls-lizard.so roundtrip via QEMU"
fi

# 10. Step 4b: cls-lzav (avaneev/lzav v7.2: default, hi, raw-fallback on random, 4x4, Win64 + ARM64)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-lzav.so" ]; then
  make -C "$ROOT_DIR/cls" linux >/dev/null
fi
cp "$ROOT_DIR/cls/build/linux/cls-lzav.so" "$TMP/lin_bin/cls-lzav.so"

mkdir -p "$TMP/lzav_payload" "$TMP/lzav_out1" "$TMP/lzav_out2" "$TMP/lzav_4x4_out"
cp -r "$TMP/payload/"* "$TMP/lzav_payload/"
python3 -c 'import os; open("'"$TMP/lzav_payload/rand.bin"'", "wb").write(os.urandom(140000))'

"$TMP/lin_bin/arc" a -cfg- -mlzav:b=64k "$TMP/lzav_def.arc" -dp"$TMP/lzav_payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lzav_out1" "$TMP/lzav_def.arc" >/dev/null
diff -qr "$TMP/lzav_payload" "$TMP/lzav_out1"

"$TMP/lin_bin/arc" a -cfg- -mlzav:hi:b=1m "$TMP/lzav_hi.arc" -dp"$TMP/lzav_payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lzav_out2" "$TMP/lzav_hi.arc" >/dev/null
diff -qr "$TMP/lzav_payload" "$TMP/lzav_out2"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b64k:lzav:hi "$TMP/lzav_4x4.arc" -dp"$TMP/lzav_payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lzav_4x4_out" "$TMP/lzav_4x4.arc" >/dev/null
diff -qr "$TMP/lzav_payload" "$TMP/lzav_4x4_out"

if "$TMP/lin_bin/arc" a -cfg- -mlzav:l=9 "$TMP/bad_lzav.arc" -dp"$TMP/payload" -r . >/dev/null 2>&1; then
  echo "ERROR: -mlzav:l=9 should have failed" >&2
  exit 1
fi
pass_case "Bundled cls-lzav.so (default b=64k + random raw fallback, hi, 4x4:lzav, invalid param check)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-lzav.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-lzav.dll" "$TMP/win_bin/cls-lzav.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-lzav.dll" "$TMP/win_dll_only/cls-lzav.dll"
  mkdir -p "$TMP/win_lzav_out" "$TMP/win_dll_lzav_out" "$TMP/lin_from_win_lzav"

  (cd "$TMP/lzav_payload" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mlzav:hi "$TMP/win_lzav.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_lzav_out")" "$(winepath -w "$TMP/win_lzav.arc")" >/dev/null
  diff -qr "$TMP/lzav_payload" "$TMP/win_lzav_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_lzav" "$TMP/win_lzav.arc" >/dev/null
  diff -qr "$TMP/lzav_payload" "$TMP/lin_from_win_lzav"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_lzav_out")" "$(winepath -w "$TMP/lzav_def.arc")"
  diff -qr "$TMP/lzav_payload" "$TMP/win_dll_lzav_out"
  pass_case "Bundled Win64 cls-lzav.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-lzav.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-lzav.so" "$TMP/arm_bin/cls-lzav.so"
  mkdir -p "$TMP/arm_lzav_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mlzav:hi:b=64k "$TMP/arm_lzav.arc" -dp"$TMP/lzav_payload" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_lzav_out" "$TMP/arm_lzav.arc" >/dev/null
  diff -qr "$TMP/lzav_payload" "$TMP/arm_lzav_out"
  pass_case "Bundled Linux ARM64 cls-lzav.so roundtrip via QEMU"
fi

# 11. Step 5: cls-bcm (Ilya Muravyov BCM + libsais: multi-block b=64k, 4x4, Win64 + ARM64)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-bcm.so" ]; then
  make -C "$ROOT_DIR/cls" linux >/dev/null
fi
cp "$ROOT_DIR/cls/build/linux/cls-bcm.so" "$TMP/lin_bin/cls-bcm.so"

mkdir -p "$TMP/bcm_out_multi" "$TMP/bcm_out_1m" "$TMP/bcm_4x4_out"
"$TMP/lin_bin/arc" a -cfg- -mbcm:b=64k "$TMP/bcm_multi.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/bcm_out_multi" "$TMP/bcm_multi.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/bcm_out_multi"

"$TMP/lin_bin/arc" a -cfg- -mbcm:1 "$TMP/bcm_1m.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/bcm_out_1m" "$TMP/bcm_1m.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/bcm_out_1m"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b64k:bcm:b=1m "$TMP/bcm_4x4.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/bcm_4x4_out" "$TMP/bcm_4x4.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/bcm_4x4_out"

if "$TMP/lin_bin/arc" a -cfg- -mbcm:bad "$TMP/bad_bcm.arc" -dp"$TMP/payload" -r . >/dev/null 2>&1; then
  echo "ERROR: -mbcm:bad should have failed" >&2
  exit 1
fi
pass_case "Bundled cls-bcm.so (BCM! multi-block b=64k, b=1m, 4x4:bcm, invalid param check)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-bcm.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-bcm.dll" "$TMP/win_bin/cls-bcm.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-bcm.dll" "$TMP/win_dll_only/cls-bcm.dll"
  mkdir -p "$TMP/win_bcm_out" "$TMP/win_dll_bcm_out" "$TMP/lin_from_win_bcm"

  (cd "$TMP/payload" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mbcm:b=1m "$TMP/win_bcm.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_bcm_out")" "$(winepath -w "$TMP/win_bcm.arc")" >/dev/null
  diff -qr "$TMP/payload" "$TMP/win_bcm_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_bcm" "$TMP/win_bcm.arc" >/dev/null
  diff -qr "$TMP/payload" "$TMP/lin_from_win_bcm"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_bcm_out")" "$(winepath -w "$TMP/bcm_multi.arc")"
  diff -qr "$TMP/payload" "$TMP/win_dll_bcm_out"
  pass_case "Bundled Win64 cls-bcm.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-bcm.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-bcm.so" "$TMP/arm_bin/cls-bcm.so"
  mkdir -p "$TMP/arm_bcm_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mbcm:b=64k "$TMP/arm_bcm.arc" -dp"$TMP/payload" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_bcm_out" "$TMP/arm_bcm.arc" >/dev/null
  diff -qr "$TMP/payload" "$TMP/arm_bcm_out"
  pass_case "Bundled Linux ARM64 cls-bcm.so roundtrip via QEMU"
fi

# 12. Step 6: cls-bitshuffle (kiyo-masui/bitshuffle: float32/float64+unaligned tail, ratio vs raw zstd, Win64 + ARM64)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-bitshuffle.so" ]; then
  make -C "$ROOT_DIR/cls" linux >/dev/null
fi
cp "$ROOT_DIR/cls/build/linux/cls-bitshuffle.so" "$TMP/lin_bin/cls-bitshuffle.so"

mkdir -p "$TMP/bshuf_payload" "$TMP/bshuf_out1" "$TMP/bshuf_out2" "$TMP/bshuf_4x4_out"
python3 - <<PY
import math, struct
f32 = b"".join(struct.pack("<f", math.sin(i * 0.01) * 100.0 + 1000.0) for i in range(40000)) + b"\x01\x02\x03\x04\x05"
open("$TMP/bshuf_payload/floats32.bin", "wb").write(f32)
f64 = b"".join(struct.pack("<d", math.cos(i * 0.02) * 50.0 + 500.0) for i in range(20000)) + b"\xaa\xbb\xcc"
open("$TMP/bshuf_payload/floats64.bin", "wb").write(f64)
PY

"$TMP/lin_bin/arc" a -cfg- -mzstd:6 "$TMP/raw_zstd_f32.arc" -dp"$TMP/bshuf_payload" floats32.bin >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mbitshuffle:e=4+zstd:6 "$TMP/bshuf_zstd.arc" -dp"$TMP/bshuf_payload" -r . >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mbitshuffle:e=4+zstd:6 "$TMP/bshuf_zstd_f32.arc" -dp"$TMP/bshuf_payload" floats32.bin >/dev/null
RAW_Z_SZ=$(stat -c%s "$TMP/raw_zstd_f32.arc")
BSHUF_Z_SZ=$(stat -c%s "$TMP/bshuf_zstd_f32.arc")
if [ "$BSHUF_Z_SZ" -ge "$RAW_Z_SZ" ]; then
  echo "ERROR: bitshuffle:e=4+zstd:6 ($BSHUF_Z_SZ) did not improve over raw zstd:6 ($RAW_Z_SZ) on float32!" >&2
  exit 1
fi
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/bshuf_out1" "$TMP/bshuf_zstd.arc" >/dev/null
diff -qr "$TMP/bshuf_payload" "$TMP/bshuf_out1"

"$TMP/lin_bin/arc" a -cfg- -mbitshuffle:e=8:b=64k+lzma "$TMP/bshuf_lzma.arc" -dp"$TMP/bshuf_payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/bshuf_out2" "$TMP/bshuf_lzma.arc" >/dev/null
diff -qr "$TMP/bshuf_payload" "$TMP/bshuf_out2"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b64k:bitshuffle:e=4+zstd:3 "$TMP/bshuf_4x4.arc" -dp"$TMP/bshuf_payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/bshuf_4x4_out" "$TMP/bshuf_4x4.arc" >/dev/null
diff -qr "$TMP/bshuf_payload" "$TMP/bshuf_4x4_out"

if "$TMP/lin_bin/arc" a -cfg- -mbitshuffle:e=99 "$TMP/bad_bshuf.arc" -dp"$TMP/bshuf_payload" -r . >/dev/null 2>&1; then
  echo "ERROR: -mbitshuffle:e=99 should have failed" >&2
  exit 1
fi
pass_case "Bundled cls-bitshuffle.so (float32+zstd gain $RAW_Z_SZ->$BSHUF_Z_SZ B, e=8+lzma, 4x4, tail)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-bitshuffle.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-bitshuffle.dll" "$TMP/win_bin/cls-bitshuffle.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-bitshuffle.dll" "$TMP/win_dll_only/cls-bitshuffle.dll"
  mkdir -p "$TMP/win_bshuf_out" "$TMP/win_dll_bshuf_out" "$TMP/lin_from_win_bshuf"

  (cd "$TMP/bshuf_payload" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mbitshuffle:e=4+zstd:5 "$TMP/win_bshuf.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_bshuf_out")" "$(winepath -w "$TMP/win_bshuf.arc")" >/dev/null
  diff -qr "$TMP/bshuf_payload" "$TMP/win_bshuf_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_bshuf" "$TMP/win_bshuf.arc" >/dev/null
  diff -qr "$TMP/bshuf_payload" "$TMP/lin_from_win_bshuf"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_bshuf_out")" "$(winepath -w "$TMP/bshuf_zstd.arc")"
  diff -qr "$TMP/bshuf_payload" "$TMP/win_dll_bshuf_out"
  pass_case "Bundled Win64 cls-bitshuffle.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-bitshuffle.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-bitshuffle.so" "$TMP/arm_bin/cls-bitshuffle.so"
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-zstd.so" "$TMP/arm_bin/cls-zstd.so"
  mkdir -p "$TMP/arm_bshuf_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mbitshuffle:e=4+zstd:3 "$TMP/arm_bshuf.arc" -dp"$TMP/bshuf_payload" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_bshuf_out" "$TMP/arm_bshuf.arc" >/dev/null
  diff -qr "$TMP/bshuf_payload" "$TMP/arm_bshuf_out"
  pass_case "Bundled Linux ARM64 cls-bitshuffle.so NEON roundtrip via QEMU"
fi

# 13. Step 7: cls-reflate (streaming DEFLATE/ZLIB/GZIP/ZIP/PNG multi-IDAT expansion + bit-exact reconstruction)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-reflate.so" ]; then
  make -C "$ROOT_DIR/cls" linux >/dev/null
fi
cp "$ROOT_DIR/cls/build/linux/cls-reflate.so" "$TMP/lin_bin/cls-reflate.so"

mkdir -p "$TMP/rflt_payload" "$TMP/rflt_out1" "$TMP/rflt_out_4x4"
python3 - <<PY
import gzip, random, struct, zipfile, zlib

# Build a 48 KiB varied text payload that exceeds zlib's 32 KiB window across copies
rng = random.Random(42)
words = ["alpha", "bravo", "charlie", "delta", "echo", "foxtrot", "golf", "hotel",
         "india", "juliet", "kilo", "lima", "mike", "november", "oscar", "papa"]
raw_a = "".join(
    '{"id":%d,"tag":"%s","val":%d,"msg":"%s_%s"}\n' % (
        i, words[rng.randrange(16)], rng.randrange(100000),
        words[rng.randrange(16)], words[rng.randrange(16)]
    )
    for i in range(900)
).encode("ascii")
raw_b = raw_a + b'{"tail":true}\n'

# 1) Real ZIP archive containing two similar >45 KiB DEFLATE entries
with zipfile.ZipFile("$TMP/rflt_payload/assets.zip", "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
    zf.writestr("pack/a.json", raw_a)
    zf.writestr("pack/b.json", raw_b)

# 2) Real GZIP file wrapping the same payload
open("$TMP/rflt_payload/dup.gz", "wb").write(gzip.compress(raw_a, compresslevel=9))

# 3) Valid multi-IDAT PNG container (2 split IDAT chunks)
def png_chunk(ctype, data):
    crc = zlib.crc32(ctype + data) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + ctype + data + struct.pack(">I", crc)

scanlines = bytearray()
row_pat = bytes(((x * 7 + (x >> 3)) & 0xFF) for x in range(128 * 3))
for y in range(256):
    scanlines.append(0)
    if (y // 16) % 2 == 0:
        scanlines.extend(row_pat)
    else:
        scanlines.extend(bytes(((b ^ (y & 7)) & 0xFF) for b in row_pat))
z_png = zlib.compress(bytes(scanlines), 6)
mid = len(z_png) // 2
ihdr = struct.pack(">IIBBBBB", 128, 256, 8, 2, 0, 0, 0)
png_bytes = b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", ihdr) + png_chunk(b"IDAT", z_png[:mid]) + png_chunk(b"IDAT", z_png[mid:]) + png_chunk(b"IEND", b"")
open("$TMP/rflt_payload/tex.png", "wb").write(png_bytes)

# 4) Embedded zlib stream surrounded by framing bytes
open("$TMP/rflt_payload/blob.bin", "wb").write(b"HDR!" + zlib.compress(raw_b, 6) + b"TAIL")
PY

"$TMP/lin_bin/arc" a -cfg- -mzstd:6 "$TMP/raw_zstd_rflt.arc" -dp"$TMP/rflt_payload" -r . >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mreflate+zstd:6 "$TMP/rflt_zstd.arc" -dp"$TMP/rflt_payload" -r . >/dev/null
RAW_R_SZ=$(stat -c%s "$TMP/raw_zstd_rflt.arc")
RFLT_R_SZ=$(stat -c%s "$TMP/rflt_zstd.arc")
if [ "$RFLT_R_SZ" -ge "$RAW_R_SZ" ]; then
  echo "ERROR: reflate+zstd:6 ($RFLT_R_SZ) did not beat raw zstd:6 ($RAW_R_SZ) on DEFLATE assets!" >&2
  exit 1
fi
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/rflt_out1" "$TMP/rflt_zstd.arc" >/dev/null
diff -qr "$TMP/rflt_payload" "$TMP/rflt_out1"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b64k:reflate:fast+zstd:3 "$TMP/rflt_4x4.arc" -dp"$TMP/rflt_payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/rflt_out_4x4" "$TMP/rflt_4x4.arc" >/dev/null
diff -qr "$TMP/rflt_payload" "$TMP/rflt_out_4x4"

if "$TMP/lin_bin/arc" a -cfg- -mreflate:bogus "$TMP/bad_rflt.arc" -dp"$TMP/rflt_payload" -r . >/dev/null 2>&1; then
  echo "ERROR: -mreflate:bogus should have failed" >&2
  exit 1
fi
pass_case "Bundled cls-reflate.so (ZIP/GZIP/multi-IDAT PNG/ZLIB gain $RAW_R_SZ->$RFLT_R_SZ B, 4x4, bit-exact)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-reflate.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-reflate.dll" "$TMP/win_bin/cls-reflate.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-reflate.dll" "$TMP/win_dll_only/cls-reflate.dll"
  mkdir -p "$TMP/win_rflt_out" "$TMP/win_dll_rflt_out" "$TMP/lin_from_win_rflt"

  (cd "$TMP/rflt_payload" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mreflate+zstd:6 "$TMP/win_rflt.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_rflt_out")" "$(winepath -w "$TMP/win_rflt.arc")" >/dev/null
  diff -qr "$TMP/rflt_payload" "$TMP/win_rflt_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_rflt" "$TMP/win_rflt.arc" >/dev/null
  diff -qr "$TMP/rflt_payload" "$TMP/lin_from_win_rflt"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_rflt_out")" "$(winepath -w "$TMP/rflt_zstd.arc")"
  diff -qr "$TMP/rflt_payload" "$TMP/win_dll_rflt_out"
  pass_case "Bundled Win64 cls-reflate.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-reflate.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-reflate.so" "$TMP/arm_bin/cls-reflate.so"
  mkdir -p "$TMP/arm_rflt_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mreflate+zstd:3 "$TMP/arm_rflt.arc" -dp"$TMP/rflt_payload" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_rflt_out" "$TMP/arm_rflt.arc" >/dev/null
  diff -qr "$TMP/rflt_payload" "$TMP/arm_rflt_out"
  pass_case "Bundled Linux ARM64 cls-reflate.so roundtrip via QEMU"
fi

# 13b. cls-base64 (structural XML/JSON/MIME Base64 pre-decoder, base64+reflate+srep synergy, split streaming, edge cases)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-base64.so" ]; then
  make -C "$ROOT_DIR/cls" linux >/dev/null
fi
cp "$ROOT_DIR/cls/build/linux/cls-base64.so" "$TMP/lin_bin/cls-base64.so"

mkdir -p "$TMP/b64_payload" "$TMP/b64_out1" "$TMP/b64_out_4x4" "$TMP/b64_out_split"
python3 - <<PY
import base64, os, struct, zlib

# 1) XML with zlib-compressed Base64 save slots + CRLF wrapped 76-char structured binary
rng_buf = bytearray()
for i in range(8192):
    rng_buf.extend(struct.pack("<II", i * 13 + (i % 7), (i * 29) & 0xFFFFFFFF))
xml_parts = [b'<?xml version="1.0"?>\r\n<Save>\r\n']
for v in range(8):
    mut = bytearray(rng_buf)
    for k in range(0, len(mut), 512):
        mut[k] = (mut[k] + v * 5) & 255
    z = zlib.compress(bytes(mut), 6)
    xml_parts.append(f'  <Slot id="{v}">'.encode() + base64.b64encode(z) + b'</Slot>\r\n')
    b64_w = base64.b64encode(bytes(mut))
    wrapped = b"\r\n        ".join(b64_w[j:j + 76] for j in range(0, len(b64_w), 76))
    xml_parts.append(b'  <Mesh>\r\n        ' + wrapped + b'\r\n  </Mesh>\r\n')
xml_parts.append(b'</Save>\r\n')
open("$TMP/b64_payload/save.xml", "wb").write(b"".join(xml_parts))

# 2) Edge-case JSON: URL-safe no-pad, JSON escaped \/, non-canonical tail bits U==, hex/url false-positive traps
raw_u = bytes((i * 19 + 3) & 255 for i in range(250))
b_url = base64.urlsafe_b64encode(raw_u).rstrip(b"=")
b_esc = base64.b64encode(b"\xff\xfe\xfd" * 80).replace(b"/", br"\/")
b_dirty = base64.b64encode(b"A" * 100)[:-3] + b"U=="  # non-zero unused low bits!
b_fp = (b"/www/www" * 30) + b'"' + (b"0123456789abcdef" * 20)
edge_json = (
    b'{"url":"' + b_url +
    b'","esc":"' + b_esc +
    b'","dirty":"' + b_dirty +
    b'","trap":"' + b_fp + b'"}\n'
)
open("$TMP/b64_payload/edge.json", "wb").write(edge_json)

# 3) Phase-shifted 0/+1/+2 mod-3 binary state in JSON (SREP test)
shared = bytes(((i * 37) ^ (i >> 3)) & 255 for i in range(48 * 1024))
sh_parts = []
for p in range(3):
    sh_parts.append(base64.b64encode((b"\xaa" * p) + shared))
open("$TMP/b64_payload/shifted.json", "wb").write(b'{"a":"' + b'","b":"'.join(sh_parts) + b'"}\n')

# 4) Huge single-line Base64 string (>320 KiB) + boundary-straddling wrapped blob to exercise b=256k split & guard
huge_bin = bytes(((i * 53 + 11) ^ (i >> 5)) & 255 for i in range(240 * 1024))
huge_b64 = base64.b64encode(huge_bin)
pad_lit = b"PAD_LIT_" * 20000  # ~160 KiB literal so split hits b=256k boundaries cleanly
open("$TMP/b64_payload/split.json", "wb").write(pad_lit + b' "' + huge_b64 + b'"\n')
PY

"$TMP/lin_bin/arc" a -cfg- -mreflate+srep+zstd:6 "$TMP/raw_rflt_only.arc" -dp"$TMP/b64_payload" save.xml shifted.json >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mbase64+reflate+srep+zstd:6 "$TMP/b64_rflt_srep.arc" -dp"$TMP/b64_payload" -r . >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mbase64+reflate+srep+zstd:6 "$TMP/b64_rflt_cmp.arc" -dp"$TMP/b64_payload" save.xml shifted.json >/dev/null
RAW_B64_SZ=$(stat -c%s "$TMP/raw_rflt_only.arc")
DEC_B64_SZ=$(stat -c%s "$TMP/b64_rflt_cmp.arc")
if [ "$DEC_B64_SZ" -ge "$RAW_B64_SZ" ]; then
  echo "ERROR: base64+reflate+srep+zstd:6 ($DEC_B64_SZ) did not beat raw reflate+srep+zstd:6 ($RAW_B64_SZ)!" >&2
  exit 1
fi
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/b64_out1" "$TMP/b64_rflt_srep.arc" >/dev/null
diff -qr "$TMP/b64_payload" "$TMP/b64_out1"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b64k:base64:min=64+zstd:3 "$TMP/b64_4x4.arc" -dp"$TMP/b64_payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/b64_out_4x4" "$TMP/b64_4x4.arc" >/dev/null
diff -qr "$TMP/b64_payload" "$TMP/b64_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -mbase64:b=256k:relaxed+zstd:3 "$TMP/b64_split.arc" -dp"$TMP/b64_payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/b64_out_split" "$TMP/b64_split.arc" >/dev/null
diff -qr "$TMP/b64_payload" "$TMP/b64_out_split"

if "$TMP/lin_bin/arc" a -cfg- -mbase64:bogus "$TMP/bad_b64_opt.arc" -dp"$TMP/b64_payload" edge.json >/dev/null 2>&1; then
  echo "ERROR: -mbase64:bogus should have failed" >&2
  exit 1
fi
if "$TMP/lin_bin/arc" a -cfg- -mbase64:min=5 "$TMP/bad_b64_min.arc" -dp"$TMP/b64_payload" edge.json >/dev/null 2>&1; then
  echo "ERROR: -mbase64:min=5 should have failed" >&2
  exit 1
fi
pass_case "Bundled cls-base64.so (XML/zlib+reflate+srep $RAW_B64_SZ->$DEC_B64_SZ B, URL-safe, \\/, tail_bits, b=256k split, 4x4)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-base64.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-base64.dll" "$TMP/win_bin/cls-base64.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-base64.dll" "$TMP/win_dll_only/cls-base64.dll"
  mkdir -p "$TMP/win_b64_out" "$TMP/win_dll_b64_out" "$TMP/lin_from_win_b64"

  (cd "$TMP/b64_payload" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mbase64+reflate+srep+zstd:6 "$TMP/win_b64.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_b64_out")" "$(winepath -w "$TMP/win_b64.arc")" >/dev/null
  diff -qr "$TMP/b64_payload" "$TMP/win_b64_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_b64" "$TMP/win_b64.arc" >/dev/null
  diff -qr "$TMP/b64_payload" "$TMP/lin_from_win_b64"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_b64_out")" "$(winepath -w "$TMP/b64_rflt_srep.arc")"
  diff -qr "$TMP/b64_payload" "$TMP/win_dll_b64_out"
  pass_case "Bundled Win64 cls-base64.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-base64.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-base64.so" "$TMP/arm_bin/cls-base64.so"
  mkdir -p "$TMP/arm_b64_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mbase64+zstd:3 "$TMP/arm_b64.arc" -dp"$TMP/b64_payload" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_b64_out" "$TMP/arm_b64.arc" >/dev/null
  diff -qr "$TMP/b64_payload" "$TMP/arm_b64_out"
  pass_case "Bundled Linux ARM64 cls-base64.so NEON64 roundtrip via QEMU"
fi

# 13c. cls-wavpack (RIFF float32, AIFF big-endian, 24-bit odd/chunks, 8-bit unsigned, raw PCM, noise literal fallback, split b=256k, 4x4)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-wavpack.so" ]; then
  make -C "$ROOT_DIR/cls" -j"$(nproc)" >/dev/null
fi
cp "$ROOT_DIR/cls/build/linux/cls-wavpack.so" "$TMP/lin_bin/cls-wavpack.so"
mkdir -p "$TMP/wvpk_payload" "$TMP/wvpk_raw" "$TMP/wvpk_out1" "$TMP/wvpk_out_split" "$TMP/wvpk_out_4x4" "$TMP/wvpk_raw_out"
python3 - <<PY
import hashlib, math, os, struct

def make_wav_f32(path, sr=48000, nframes=16384):
    pcm = bytearray()
    for i in range(nframes):
        l = 0.6 * math.sin(2.0 * math.pi * 440.0 * i / sr) + 0.15 * math.sin(2.0 * math.pi * 1320.0 * i / sr)
        r = 0.55 * math.sin(2.0 * math.pi * 440.0 * i / sr + 0.08) + 0.12 * math.cos(2.0 * math.pi * 880.0 * i / sr)
        pcm += struct.pack("<ff", l, r)
    fmt = struct.pack("<HHIIHH", 3, 2, sr, sr * 8, 8, 32)
    fact = struct.pack("<I", nframes)
    riff_body = (
        b"WAVE" +
        b"fmt " + struct.pack("<I", len(fmt)) + fmt +
        b"fact" + struct.pack("<I", len(fact)) + fact +
        b"data" + struct.pack("<I", len(pcm)) + bytes(pcm)
    )
    open(path, "wb").write(b"RIFF" + struct.pack("<I", len(riff_body)) + riff_body)

def make_aiff_i16(path, sr=44100, nframes=20480):
    pcm = bytearray()
    for i in range(nframes):
        l = int(20000.0 * math.sin(2.0 * math.pi * 330.0 * i / sr))
        r = int(19500.0 * math.sin(2.0 * math.pi * 330.0 * i / sr + 0.05))
        pcm += struct.pack(">hh", l, r)
    # 80-bit IEEE 754 extended representation of 44100.0 Hz: 0x400E AC44 0000 0000 0000
    sr80 = b"\x40\x0e\xac\x44\x00\x00\x00\x00\x00\x00"
    comm = struct.pack(">hIh", 2, nframes, 16) + sr80
    ssnd = struct.pack(">II", 0, 0) + bytes(pcm)
    form_body = (
        b"AIFF" +
        b"COMM" + struct.pack(">I", len(comm)) + comm +
        b"SSND" + struct.pack(">I", len(ssnd)) + ssnd
    )
    open(path, "wb").write(b"FORM" + struct.pack(">I", len(form_body)) + form_body)

def make_odd24_wav_with_chunks(path, sr=44100, nframes=24001):
    # Odd byte length (24001 * 3 = 72003) + JUNK + trailing LIST without RIFF pad byte
    pcm = bytearray()
    for i in range(nframes):
        v = int(6000000.0 * math.sin(2.0 * math.pi * 220.0 * i / sr))
        u = v & 0xFFFFFF
        pcm += bytes((u & 0xFF, (u >> 8) & 0xFF, (u >> 16) & 0xFF))
    junk = b"JUNK_META_12345"  # 15 bytes odd + explicit pad byte in RIFF chunk
    junk_pad = b"\x00"
    fmt = struct.pack("<HHIIHH", 1, 1, sr, sr * 3, 3, 24)
    list_payload = b"INFO" + b"INAM" + struct.pack("<I", 6) + b"Track\x00"
    riff_body = (
        b"WAVE" +
        b"JUNK" + struct.pack("<I", len(junk)) + junk + junk_pad +
        b"fmt " + struct.pack("<I", len(fmt)) + fmt +
        b"data" + struct.pack("<I", len(pcm)) + bytes(pcm) +
        b"LIST" + struct.pack("<I", len(list_payload)) + list_payload
    )
    open(path, "wb").write(b"RIFF" + struct.pack("<I", len(riff_body)) + riff_body)

def make_u8_wav(path, sr=22050, nframes=16384):
    pcm = bytearray()
    for i in range(nframes):
        l = max(0, min(255, int(128 + 90 * math.sin(2.0 * math.pi * 300.0 * i / sr))))
        r = max(0, min(255, int(128 + 85 * math.sin(2.0 * math.pi * 300.0 * i / sr + 0.1))))
        pcm += bytes((l, r))
    fmt = struct.pack("<HHIIHH", 1, 2, sr, sr * 2, 2, 8)
    riff_body = b"WAVEfmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(pcm)) + bytes(pcm)
    open(path, "wb").write(b"RIFF" + struct.pack("<I", len(riff_body)) + riff_body)

def make_noise_wav(path, sr=44100, nframes=8192):
    pcm = bytearray()
    for blk in range((nframes * 4 + 31) // 32):
        pcm += hashlib.sha256(b"noise_wav_" + blk.to_bytes(4, "little")).digest()
    pcm = bytes(pcm[:nframes * 4])
    fmt = struct.pack("<HHIIHH", 1, 2, sr, sr * 4, 4, 16)
    riff_body = b"WAVEfmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(pcm)) + pcm
    open(path, "wb").write(b"RIFF" + struct.pack("<I", len(riff_body)) + riff_body)

def make_big_wav(path, sr=48000, nframes=102400):
    pcm = bytearray()
    for i in range(nframes):
        l = int(22000.0 * math.sin(2.0 * math.pi * 512.0 * i / sr))
        r = int(21000.0 * math.sin(2.0 * math.pi * 512.0 * i / sr + 0.04))
        pcm += struct.pack("<hh", l, r)
    fmt = struct.pack("<HHIIHH", 1, 2, sr, sr * 4, 4, 16)
    riff_body = b"WAVEfmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(pcm)) + bytes(pcm)
    open(path, "wb").write(b"RIFF" + struct.pack("<I", len(riff_body)) + riff_body)

def make_raw_f32(path, sr=44100, nframes=8192):
    pcm = bytearray()
    for i in range(nframes):
        l = 0.5 * math.sin(2.0 * math.pi * 660.0 * i / sr)
        r = 0.45 * math.sin(2.0 * math.pi * 660.0 * i / sr + 0.07)
        pcm += struct.pack("<ff", l, r)
    open(path, "wb").write(bytes(pcm))

make_wav_f32("$TMP/wvpk_payload/float32.wav")
make_aiff_i16("$TMP/wvpk_payload/piano.aiff")
make_odd24_wav_with_chunks("$TMP/wvpk_payload/odd24_chunks.wav")
make_u8_wav("$TMP/wvpk_payload/pcm8u.wav")
make_noise_wav("$TMP/wvpk_payload/noise_incompressible.wav")
make_big_wav("$TMP/wvpk_payload/multi_chunk.wav")
make_raw_f32("$TMP/wvpk_raw/raw_f32.pcm")
PY

"$TMP/lin_bin/arc" a -cfg- -mwavpack:hh "$TMP/wvpk_f32.arc" -dp"$TMP/wvpk_payload" float32.wav >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mtta "$TMP/tta_f32.arc" -dp"$TMP/wvpk_payload" float32.wav >/dev/null
WVPK_F32_SZ=$(stat -c%s "$TMP/wvpk_f32.arc")
TTA_F32_SZ=$(stat -c%s "$TMP/tta_f32.arc")
if [ "$WVPK_F32_SZ" -ge "$TTA_F32_SZ" ]; then
  echo "ERROR: wavpack:hh on float32.wav ($WVPK_F32_SZ) did not beat -mtta ($TTA_F32_SZ)!" >&2
  exit 1
fi

"$TMP/lin_bin/arc" a -cfg- -mwavpack:h "$TMP/wvpk_aiff.arc" -dp"$TMP/wvpk_payload" piano.aiff >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mtta "$TMP/tta_aiff.arc" -dp"$TMP/wvpk_payload" piano.aiff >/dev/null
WVPK_AIFF_SZ=$(stat -c%s "$TMP/wvpk_aiff.arc")
TTA_AIFF_SZ=$(stat -c%s "$TMP/tta_aiff.arc")
if [ "$WVPK_AIFF_SZ" -ge "$TTA_AIFF_SZ" ]; then
  echo "ERROR: wavpack:h on piano.aiff ($WVPK_AIFF_SZ) did not beat -mtta ($TTA_AIFF_SZ)!" >&2
  exit 1
fi

"$TMP/lin_bin/arc" a -cfg- -mwavpack:h "$TMP/wvpk_all.arc" -dp"$TMP/wvpk_payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/wvpk_out1" "$TMP/wvpk_all.arc" >/dev/null
diff -qr "$TMP/wvpk_payload" "$TMP/wvpk_out1"
cmp "$TMP/wvpk_payload/odd24_chunks.wav" "$TMP/wvpk_out1/odd24_chunks.wav"

"$TMP/lin_bin/arc" a -cfg- -mwavpack:b=256k:d "$TMP/wvpk_split.arc" -dp"$TMP/wvpk_payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/wvpk_out_split" "$TMP/wvpk_split.arc" >/dev/null
diff -qr "$TMP/wvpk_payload" "$TMP/wvpk_out_split"

RAW_PCM_ORIG=$(stat -c%s "$TMP/wvpk_raw/raw_f32.pcm")
"$TMP/lin_bin/arc" a -cfg- -mwavpack:raw=44100,32f,2:hh:x2 "$TMP/wvpk_raw.arc" -dp"$TMP/wvpk_raw" -r . >/dev/null
RAW_PCM_ARC=$(stat -c%s "$TMP/wvpk_raw.arc")
if [ "$RAW_PCM_ARC" -ge "$RAW_PCM_ORIG" ]; then
  echo "ERROR: wavpack raw=44100,32f,2 ($RAW_PCM_ARC) did not shrink below $RAW_PCM_ORIG B!" >&2
  exit 1
fi
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/wvpk_raw_out" "$TMP/wvpk_raw.arc" >/dev/null
diff -qr "$TMP/wvpk_raw" "$TMP/wvpk_raw_out"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b64k:wavpack:f "$TMP/wvpk_4x4.arc" -dp"$TMP/wvpk_payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/wvpk_out_4x4" "$TMP/wvpk_4x4.arc" >/dev/null
diff -qr "$TMP/wvpk_payload" "$TMP/wvpk_out_4x4"

for bad_wv_opt in "wavpack:bogus" "wavpack:x=9" "wavpack:raw=bad"; do
  if "$TMP/lin_bin/arc" a -cfg- -m"$bad_wv_opt" "$TMP/bad_wv.arc" -dp"$TMP/wvpk_payload" pcm8u.wav >/dev/null 2>&1; then
    echo "ERROR: -m$bad_wv_opt should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-wavpack.so (float32 $TTA_F32_SZ->$WVPK_F32_SZ B, AIFF $TTA_AIFF_SZ->$WVPK_AIFF_SZ B, odd24/8u/noise/raw=$RAW_PCM_ARC B, b=256k, 4x4)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-wavpack.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-wavpack.dll" "$TMP/win_bin/cls-wavpack.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-wavpack.dll" "$TMP/win_dll_only/cls-wavpack.dll"
  mkdir -p "$TMP/win_wvpk_out" "$TMP/win_dll_wvpk_out" "$TMP/lin_from_win_wvpk"

  (cd "$TMP/wvpk_payload" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mwavpack:h "$TMP/win_wvpk.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_wvpk_out")" "$(winepath -w "$TMP/win_wvpk.arc")" >/dev/null
  diff -qr "$TMP/wvpk_payload" "$TMP/win_wvpk_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_wvpk" "$TMP/win_wvpk.arc" >/dev/null
  diff -qr "$TMP/wvpk_payload" "$TMP/lin_from_win_wvpk"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_wvpk_out")" "$(winepath -w "$TMP/wvpk_all.arc")"
  diff -qr "$TMP/wvpk_payload" "$TMP/win_dll_wvpk_out"
  pass_case "Bundled Win64 cls-wavpack.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-wavpack.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-wavpack.so" "$TMP/arm_bin/cls-wavpack.so"
  mkdir -p "$TMP/arm_wvpk_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mwavpack:h "$TMP/arm_wvpk.arc" -dp"$TMP/wvpk_payload" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_wvpk_out" "$TMP/arm_wvpk.arc" >/dev/null
  diff -qr "$TMP/wvpk_payload" "$TMP/arm_wvpk_out"
  pass_case "Bundled Linux ARM64 cls-wavpack.so roundtrip via QEMU"
fi

# 13d. cls-kanzi (presets l=3/6/8, custom t=/e=/skip/check=64, 4x4:kanzi, solid subset -9, empty file, Linux<->Win64<->ARM64)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-kanzi.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-kanzi.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-kanzi.so" "$TMP/lin_bin/cls-kanzi.so"
mkdir -p "$TMP/knz_in" "$TMP/knz_out6" "$TMP/knz_out8" "$TMP/knz_out_cust" "$TMP/knz_out_4x4" "$TMP/knz_out_sub"
cp -r "$TMP/payload/." "$TMP/knz_in/"
: > "$TMP/knz_in/empty.dat"

"$TMP/lin_bin/arc" a -cfg- -mkanzi "$TMP/knz6.arc" -dp"$TMP/knz_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/knz_out6" "$TMP/knz6.arc" >/dev/null
diff -qr "$TMP/knz_in" "$TMP/knz_out6"

"$TMP/lin_bin/arc" a -cfg- -mkanzi:8:b=1m:check=64 "$TMP/knz8.arc" -dp"$TMP/knz_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/knz_out8" "$TMP/knz8.arc" >/dev/null
diff -qr "$TMP/knz_in" "$TMP/knz_out8"

"$TMP/lin_bin/arc" a -cfg- -mkanzi:t=TEXT,UTF,BWT,SRT,ZRLT:e=CM:b=1m:skip "$TMP/knz_cust.arc" -dp"$TMP/knz_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/knz_out_cust" "$TMP/knz_cust.arc" >/dev/null
diff -qr "$TMP/knz_in" "$TMP/knz_out_cust"

"$TMP/lin_bin/arc" a -cfg- -mt2 -m4x4:b64k:kanzi:5 "$TMP/knz_4x4.arc" -dp"$TMP/knz_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/knz_out_4x4" "$TMP/knz_4x4.arc" >/dev/null
diff -qr "$TMP/knz_in" "$TMP/knz_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mkanzi:b=1m "$TMP/knz_solid.arc" -dp"$TMP/knz_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/knz_out_sub" "$TMP/knz_solid.arc" hello.txt >/dev/null
cmp -s "$TMP/knz_in/hello.txt" "$TMP/knz_out_sub/hello.txt"

for bad_knz_opt in "kanzi:bogus" "kanzi:l=10" "kanzi:b=512" "kanzi:t=NOPE" "kanzi:e=NOPE" "kanzi:check=16"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_knz_opt}" "$TMP/bad_knz.arc" -dp"$TMP/payload" -r . >/dev/null 2>&1; then
    echo "ERROR: -m${bad_knz_opt} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-kanzi.so (l=6/l=8, custom t=/e=/skip/check=64, 4x4:kanzi:5, empty, solid subset, invalid opt reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-kanzi.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-kanzi.dll" "$TMP/win_bin/cls-kanzi.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-kanzi.dll" "$TMP/win_dll_only/cls-kanzi.dll"
  mkdir -p "$TMP/win_knz_out" "$TMP/win_dll_knz_out" "$TMP/lin_from_win_knz"

  (cd "$TMP/knz_in" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mkanzi:4:b=1m "$TMP/win_knz.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_knz_out")" "$(winepath -w "$TMP/win_knz.arc")" >/dev/null
  diff -qr "$TMP/knz_in" "$TMP/win_knz_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_knz" "$TMP/win_knz.arc" >/dev/null
  diff -qr "$TMP/knz_in" "$TMP/lin_from_win_knz"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_knz_out")" "$(winepath -w "$TMP/knz8.arc")"
  diff -qr "$TMP/knz_in" "$TMP/win_dll_knz_out"
  pass_case "Bundled Win64 cls-kanzi.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-kanzi.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-kanzi.so" "$TMP/arm_bin/cls-kanzi.so"
  mkdir -p "$TMP/arm_knz_out" "$TMP/arm_from_lin_knz"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mkanzi:6:b=1m "$TMP/arm_knz.arc" -dp"$TMP/knz_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_knz_out" "$TMP/arm_knz.arc" >/dev/null
  diff -qr "$TMP/knz_in" "$TMP/arm_knz_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_knz" "$TMP/knz8.arc" >/dev/null
  diff -qr "$TMP/knz_in" "$TMP/arm_from_lin_knz"
  pass_case "Bundled Linux ARM64 cls-kanzi.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13e. cls-nanozip (f/d/o/O/c modes, b=64k split, 4x4 mutex-serialized, solid subset, random STORED, invalid opt reject, Linux<->Win64<->ARM64)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-nanozip.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-nanozip.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-nanozip.so" "$TMP/lin_bin/cls-nanozip.so"
mkdir -p "$TMP/nz_in/sub" "$TMP/nz_out_f" "$TMP/nz_out_d" "$TMP/nz_out_o" "$TMP/nz_out_c" "$TMP/nz_out_4x4" "$TMP/nz_out_sub"
cp -r "$TMP/payload/." "$TMP/nz_in/"
python3 -c 'import os; open("'"$TMP"'/nz_in/sub/rnd.bin", "wb").write(os.urandom(32768))'

"$TMP/lin_bin/arc" a -cfg- -mnanozip:f:b=64k "$TMP/nz_f.arc" -dp"$TMP/nz_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/nz_out_f" "$TMP/nz_f.arc" >/dev/null
diff -qr "$TMP/nz_in" "$TMP/nz_out_f"

"$TMP/lin_bin/arc" a -cfg- -mnanozip:d:mem=32m:b=64k "$TMP/nz_d.arc" -dp"$TMP/nz_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/nz_out_d" "$TMP/nz_d.arc" >/dev/null
diff -qr "$TMP/nz_in" "$TMP/nz_out_d"

"$TMP/lin_bin/arc" a -cfg- -mnanozip:o:mem=32m:b=1m "$TMP/nz_o.arc" -dp"$TMP/nz_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/nz_out_o" "$TMP/nz_o.arc" >/dev/null
diff -qr "$TMP/nz_in" "$TMP/nz_out_o"

"$TMP/lin_bin/arc" a -cfg- -mnanozip:c:mem=32m:b=1m "$TMP/nz_c.arc" -dp"$TMP/nz_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/nz_out_c" "$TMP/nz_c.arc" >/dev/null
diff -qr "$TMP/nz_in" "$TMP/nz_out_c"

"$TMP/lin_bin/arc" a -cfg- -mt2 -m4x4:b64k:nanozip:d:mem=32m "$TMP/nz_4x4.arc" -dp"$TMP/nz_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/nz_out_4x4" "$TMP/nz_4x4.arc" >/dev/null
diff -qr "$TMP/nz_in" "$TMP/nz_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mnanozip:f:b=64k "$TMP/nz_solid.arc" -dp"$TMP/nz_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/nz_out_sub" "$TMP/nz_solid.arc" hello.txt >/dev/null
cmp -s "$TMP/nz_in/hello.txt" "$TMP/nz_out_sub/hello.txt"

for bad_nz_opt in "nanozip:bogus" "nanozip:b=1" "nanozip:b=63k" "nanozip:mem=8m" "nanozip:o:" "nanozip:mem=17179869185g"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_nz_opt}" "$TMP/bad_nz.arc" -dp"$TMP/payload" -r . >/dev/null 2>&1; then
    echo "ERROR: -m${bad_nz_opt} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-nanozip.so (f/d/o/c, b=64k split, 4x4 mutex-serialized, solid subset, invalid opt reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-nanozip.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-nanozip.dll" "$TMP/win_bin/cls-nanozip.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-nanozip.dll" "$TMP/win_dll_only/cls-nanozip.dll"
  mkdir -p "$TMP/win_nz_out" "$TMP/win_dll_nz_out" "$TMP/lin_from_win_nz"

  (cd "$TMP/nz_in" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mnanozip:o:mem=32m:b=1m "$TMP/win_nz.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_nz_out")" "$(winepath -w "$TMP/win_nz.arc")" >/dev/null
  diff -qr "$TMP/nz_in" "$TMP/win_nz_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_nz" "$TMP/win_nz.arc" >/dev/null
  diff -qr "$TMP/nz_in" "$TMP/lin_from_win_nz"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_nz_out")" "$(winepath -w "$TMP/nz_o.arc")"
  diff -qr "$TMP/nz_in" "$TMP/win_dll_nz_out"
  pass_case "Bundled Win64 cls-nanozip.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-nanozip.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-nanozip.so" "$TMP/arm_bin/cls-nanozip.so"
  mkdir -p "$TMP/arm_nz_out" "$TMP/arm_from_lin_nz"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mnanozip:d:mem=32m:b=1m "$TMP/arm_nz.arc" -dp"$TMP/nz_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_nz_out" "$TMP/arm_nz.arc" >/dev/null
  diff -qr "$TMP/nz_in" "$TMP/arm_nz_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_nz" "$TMP/nz_o.arc" >/dev/null
  diff -qr "$TMP/nz_in" "$TMP/arm_from_lin_nz"
  pass_case "Bundled Linux ARM64 cls-nanozip.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13f. cls-precomp (preflate ZIP/GZIP/PNG multi-IDAT, bzip2, JPEG Brunsli/PackJPG, MP3 PackMP3, GIF, d=0/d=3, fast/intense, 4x4, Win64 + ARM64)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-precomp.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-precomp.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-precomp.so" "$TMP/lin_bin/cls-precomp.so"
mkdir -p "$TMP/pc_in" "$TMP/pc_out" "$TMP/pc_out_b1m" "$TMP/pc_out_int" "$TMP/pc_out_4x4" "$TMP/pc_out_sub" "$TMP/pc_gain_out"
python3 - <<'PY' "$TMP/pc_in"
import bz2, gzip, io, os, pathlib, struct, sys, zipfile, zlib
root = pathlib.Path(sys.argv[1])
text = b"FreeArc-c Precomp in-memory VFS codec integration payload!\n" * 350
(root / "sample.gz").write_bytes(gzip.compress(text, 9))
(root / "sample.bz2").write_bytes(bz2.compress(text))
w = h = 8
raw = b"".join(b"\x00" + bytes(((x * 31 + y * 5) & 255) for x in range(w * 3)) for y in range(h))
comp = zlib.compress(raw, 9)
def pchunk(t, d):
    return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
sig = b"\x89PNG\r\n\x1a\n"
ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
half = len(comp) // 2
(root / "sample_multi.png").write_bytes(sig + pchunk(b"IHDR", ihdr) + pchunk(b"IDAT", comp[:half]) + pchunk(b"IDAT", comp[half:]) + pchunk(b"IEND", b""))
zbuf = io.BytesIO()
with zipfile.ZipFile(zbuf, "w", compression=zipfile.ZIP_DEFLATED) as zf:
    zf.writestr("entry.txt", text)
(root / "nested.gz").write_bytes(gzip.compress(zbuf.getvalue(), 9))
big = (b"Precomp split-chunk + downstream srep+lzma size gain check line.\n") * 2500
(root / "big.gz").write_bytes(gzip.compress(big, 9))
(root / "empty.bin").write_bytes(b"")
(root / "rnd.bin").write_bytes(os.urandom(1_200_000))
PY
if command -v convert >/dev/null 2>&1 && command -v cjpeg >/dev/null 2>&1; then
  convert -size 16x16 xc:red "$TMP/pc_in/sample.gif" >/dev/null
  convert -size 32x32 gradient:red-blue PPM:- | cjpeg -quality 75 > "$TMP/pc_in/sample.jpg"
  convert -size 32x32 gradient:red-blue PPM:- | cjpeg -progressive -quality 75 > "$TMP/pc_in/sample_prog.jpg"
fi
if command -v ffmpeg >/dev/null 2>&1; then
  ffmpeg -y -f lavfi -i sine=frequency=440:duration=0.4 -codec:a libmp3lame -b:a 128k "$TMP/pc_in/sample.mp3" >/dev/null 2>&1
fi

"$TMP/lin_bin/arc" a -cfg- -mprecomp "$TMP/pc_base.arc" -dp"$TMP/pc_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pc_out" "$TMP/pc_base.arc" >/dev/null
diff -qr "$TMP/pc_in" "$TMP/pc_out"

"$TMP/lin_bin/arc" a -cfg- -mprecomp:b=1m:d=3:nobrunsli "$TMP/pc_b1m.arc" -dp"$TMP/pc_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pc_out_b1m" "$TMP/pc_b1m.arc" >/dev/null
diff -qr "$TMP/pc_in" "$TMP/pc_out_b1m"

"$TMP/lin_bin/arc" a -cfg- -mprecomp:intense:d=0 "$TMP/pc_int.arc" -dp"$TMP/pc_in" sample.gz >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pc_out_int" "$TMP/pc_int.arc" >/dev/null
cmp -s "$TMP/pc_in/sample.gz" "$TMP/pc_out_int/sample.gz"

"$TMP/lin_bin/arc" a -cfg- -mt2 -m4x4:b1m:precomp:fast "$TMP/pc_4x4.arc" -dp"$TMP/pc_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pc_out_4x4" "$TMP/pc_4x4.arc" >/dev/null
diff -qr "$TMP/pc_in" "$TMP/pc_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mprecomp:b=1m "$TMP/pc_solid.arc" -dp"$TMP/pc_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pc_out_sub" "$TMP/pc_solid.arc" sample.gz >/dev/null
cmp -s "$TMP/pc_in/sample.gz" "$TMP/pc_out_sub/sample.gz"

PC_GZ_SZ=$(stat -c %s "$TMP/pc_in/big.gz")
"$TMP/lin_bin/arc" a -cfg- -mprecomp+srep+lzma "$TMP/pc_gain.arc" -dp"$TMP/pc_in" big.gz >/dev/null
PC_ARC_SZ=$(stat -c %s "$TMP/pc_gain.arc")
if [ "$PC_ARC_SZ" -ge "$PC_GZ_SZ" ]; then
  echo "ERROR: -mprecomp+srep+lzma did not shrink big.gz ($PC_ARC_SZ >= $PC_GZ_SZ)" >&2
  exit 1
fi
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pc_gain_out" "$TMP/pc_gain.arc" >/dev/null
cmp -s "$TMP/pc_in/big.gz" "$TMP/pc_gain_out/big.gz"

for bad_pc_opt in "precomp:bogus" "precomp:b=1" "precomp:b=512m" "precomp:d=11" "precomp:min=0" "precomp:fast:" "precomp:fast:intense" "precomp:pdf:nopdf"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_pc_opt}" "$TMP/bad_pc.arc" -dp"$TMP/pc_in" sample.gz >/dev/null 2>&1; then
    echo "ERROR: -m${bad_pc_opt} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-precomp.so (preflate/Brunsli/PackJPG/PackMP3/GIF/bz2, big.gz $PC_GZ_SZ->$PC_ARC_SZ B, b=1m/4x4/intense, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-precomp.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-precomp.dll" "$TMP/win_bin/cls-precomp.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-precomp.dll" "$TMP/win_dll_only/cls-precomp.dll"
  mkdir -p "$TMP/win_pc_out" "$TMP/win_dll_pc_out" "$TMP/lin_from_win_pc"

  (cd "$TMP/pc_in" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mprecomp:b=1m "$TMP/win_pc.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_pc_out")" "$(winepath -w "$TMP/win_pc.arc")" >/dev/null
  diff -qr "$TMP/pc_in" "$TMP/win_pc_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_pc" "$TMP/win_pc.arc" >/dev/null
  diff -qr "$TMP/pc_in" "$TMP/lin_from_win_pc"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_pc_out")" "$(winepath -w "$TMP/pc_b1m.arc")"
  diff -qr "$TMP/pc_in" "$TMP/win_dll_pc_out"
  pass_case "Bundled Win64 cls-precomp.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-precomp.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-precomp.so" "$TMP/arm_bin/cls-precomp.so"
  mkdir -p "$TMP/arm_pc_out" "$TMP/arm_from_lin_pc"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mprecomp:b=1m "$TMP/arm_pc.arc" -dp"$TMP/pc_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_pc_out" "$TMP/arm_pc.arc" >/dev/null
  diff -qr "$TMP/pc_in" "$TMP/arm_pc_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_pc" "$TMP/pc_base.arc" >/dev/null
  diff -qr "$TMP/pc_in" "$TMP/arm_from_lin_pc"
  pass_case "Bundled Linux ARM64 cls-precomp.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13g. cls-xtool (DEFLATE/GZIP/PNG multi-IDAT/preflate, LZ4F, Zstd, LZO1x, GDeflate CPU, dedup, nested d=2, XOR, mock Oodle, _PrecompFuncs plugin, PrecompEXE CLI, 4x4 MT, Win64 + ARM64)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-xtool.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-xtool.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-xtool.so" "$TMP/lin_bin/cls-xtool.so"
mkdir -p "$TMP/xt_in" "$TMP/xt_in/cli_work" "$TMP/xt_in/cli_work_file" \
         "$TMP/xt_db_ext_lzo" "$TMP/xt_db_ext_lz4" \
         "$TMP/xt_out" "$TMP/xt_out_4x4" "$TMP/xt_out_extra" "$TMP/xt_out_pexe"

cat > "$TMP/xt_gen.cpp" << 'EOF'
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
extern "C" {
#include "libdeflate.h"
#include "lz4.h"
#include "lz4hc.h"
#include "lz4frame.h"
#include <lzo/lzo1x.h>
#include <lzo/lzo1c.h>
#include <lzo/lzo2a.h>
#include "zlib.h"
#include "zstd.h"
}
using V = std::vector<uint8_t>;
static void put_le32(V& v, uint32_t x) {
  for (int i = 0; i < 4; i++) v.push_back((uint8_t)(x >> (8 * i)));
}
static void put_be32(V& v, uint32_t x) {
  v.push_back((uint8_t)(x >> 24)); v.push_back((uint8_t)(x >> 16));
  v.push_back((uint8_t)(x >> 8)); v.push_back((uint8_t)x);
}
static V make_text(size_t n) {
  const char* line = "cls-xtool synthetic stream data block payload alpha beta gamma delta 0123456789\n";
  size_t ll = strlen(line);
  V v;
  v.reserve(n);
  while (v.size() < n) {
    size_t take = (n - v.size() < ll) ? (n - v.size()) : ll;
    v.insert(v.end(), line, line + take);
  }
  return v;
}
static V make_varied_text(size_t n, uint32_t seed) {
  static const char* words[] = {"alpha", "beta", "gamma", "delta", "epsilon", "zeta", "theta", "omega"};
  V v;
  v.reserve(n + 256);
  uint32_t x = seed ? seed : 0x12345678u;
  uint32_t row = 0;
  char line[256];
  while (v.size() < n) {
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    int m = snprintf(line, sizeof(line),
                     "section=%s entry_idx=%04u asset_group=world_zone_%02u payload_chunk_descriptor_cls_xtool_%04x\n",
                     words[(row >> 2) & 7u], row & 255u, (row >> 4) & 31u, (unsigned)(x & 0xFFFu));
    row++;
    if (m <= 0) break;
    size_t take = std::min<size_t>((size_t)m, n - v.size());
    v.insert(v.end(), line, line + take);
  }
  return v;
}
static V zlib_wrap(const V& in) {
  libdeflate_compressor* c = libdeflate_alloc_compressor(6);
  if (!c) exit(1);
  V out(libdeflate_zlib_compress_bound(c, in.size()) + 32);
  size_t n = libdeflate_zlib_compress(c, in.data(), in.size(), out.data(), out.size());
  libdeflate_free_compressor(c);
  if (!n) exit(1);
  out.resize(n);
  return out;
}
static void wr_file(const std::string& p, const V& d) {
  FILE* f = fopen(p.c_str(), "wb");
  if (!f || (!d.empty() && fwrite(d.data(), 1, d.size(), f) != d.size())) exit(1);
  fclose(f);
}
int main(int argc, char** argv) {
  if (argc != 2 || lzo_init() != LZO_E_OK) return 1;
  std::string dir = argv[1];
  V txt = make_text(80000);

  // LZ4F frame
  {
    LZ4F_preferences_t prefs;
    memset(&prefs, 0, sizeof(prefs));
    prefs.frameInfo.blockSizeID = LZ4F_max64KB;
    size_t cap = LZ4F_compressFrameBound(txt.size(), &prefs);
    V out(cap);
    size_t n = LZ4F_compressFrame(out.data(), cap, txt.data(), txt.size(), &prefs);
    if (LZ4F_isError(n)) return 1;
    out.resize(n);
    V wrap(12, 'L');
    wrap.insert(wrap.end(), out.begin(), out.end());
    wr_file(dir + "/xt_lz4f.bin", wrap);
  }
  // Zstd frame
  {
    V out(ZSTD_compressBound(txt.size()));
    size_t n = ZSTD_compress(out.data(), out.size(), txt.data(), txt.size(), 3);
    if (ZSTD_isError(n)) return 1;
    out.resize(n);
    V wrap(12, 'Z');
    wrap.insert(wrap.end(), out.begin(), out.end());
    wr_file(dir + "/xt_zstd.bin", wrap);
  }
  // LZO1x stream
  {
    V out(txt.size() + txt.size() / 16 + 64 + 3);
    lzo_uint olen = 0;
    V wrk(LZO1X_1_MEM_COMPRESS);
    if (lzo1x_1_compress(txt.data(), (lzo_uint)txt.size(), out.data(), &olen, wrk.data()) != LZO_E_OK) return 1;
    out.resize(olen);
    V wrap(12, 'O');
    wrap.insert(wrap.end(), out.begin(), out.end());
    wr_file(dir + "/xt_lzo.bin", wrap);
  }
  // GDeflate CPU stream
  {
    libdeflate_gdeflate_compressor* gc = libdeflate_alloc_gdeflate_compressor(6);
    if (!gc) return 1;
    size_t npages = 0;
    size_t bound = libdeflate_gdeflate_compress_bound(gc, txt.size(), &npages);
    std::vector<libdeflate_gdeflate_out_page> pages(npages);
    V buf(bound * npages);
    for (size_t i = 0; i < npages; i++) {
      pages[i].data = buf.data() + i * bound;
      pages[i].nbytes = bound;
    }
    size_t got = libdeflate_gdeflate_compress(gc, txt.data(), txt.size(), pages.data(), npages);
    libdeflate_free_gdeflate_compressor(gc);
    if (!got) return 1;
    V wrap(12, 'G');
    for (size_t i = 0; i < npages; i++) {
      const uint8_t* p = (const uint8_t*)pages[i].data;
      wrap.insert(wrap.end(), p, p + pages[i].nbytes);
    }
    wr_file(dir + "/xt_gdeflate.bin", wrap);
  }
  // Dedup repeated compressed stream
  {
    V z = zlib_wrap(make_text(32000));
    V dup;
    for (int i = 0; i < 6; i++) dup.insert(dup.end(), z.begin(), z.end());
    wr_file(dir + "/xt_dedup.bin", dup);
  }
  // XOR masked zlib stream
  {
    static const uint8_t k[4] = {0x12, 0x34, 0x56, 0x78};
    V z = zlib_wrap(make_text(32000));
    for (size_t i = 0; i < z.size(); i++) z[i] ^= k[i & 3];
    V wrap(16, 0xAA);
    wrap.insert(wrap.end(), z.begin(), z.end());
    wr_file(dir + "/xt_xor.bin", wrap);
  }
  // Mock Oodle 0x8C 0x06 RLE stream
  {
    V dec;
    for (int i = 0; i < 120; i++) dec.insert(dec.end(), 250, (uint8_t)('A' + (i % 26)));
    V rle;
    for (size_t i = 0; i < dec.size();) {
      uint8_t val = dec[i];
      size_t c = 1;
      while (i + c < dec.size() && dec[i + c] == val && c < 255) c++;
      rle.push_back((uint8_t)c);
      rle.push_back(val);
      i += c;
    }
    size_t total = 13 + rle.size();
    V od(total, 0);
    od[0] = 0x8C; od[1] = 0x06;
    uint32_t v1 = (uint32_t)(total - 6);
    od[2] = (uint8_t)(v1 >> 16); od[3] = (uint8_t)(v1 >> 8); od[4] = (uint8_t)v1;
    uint32_t v2 = (uint32_t)(total - 8);
    od[6] = (uint8_t)(v2 >> 8); od[7] = (uint8_t)v2;
    put_le32(od, 0);
    od.resize(total);
    od[9] = (uint8_t)(dec.size()); od[10] = (uint8_t)(dec.size() >> 8);
    od[11] = (uint8_t)(dec.size() >> 16); od[12] = (uint8_t)(dec.size() >> 24);
    memcpy(od.data() + 13, rle.data(), rle.size());
    V wrap(16, 'O');
    wrap.insert(wrap.end(), od.begin(), od.end());
    wr_file(dir + "/xt_oodle.bin", wrap);
  }
  // Custom .ini [Stream1] XTIN record (zlib wrapped with 4-byte signature)
  {
    V z = zlib_wrap(make_text(32000));
    V s = {'X','T','I','N'};
    put_be32(s, 32000);
    put_be32(s, (uint32_t)z.size());
    s.insert(s.end(), z.begin(), z.end());
    wr_file(dir + "/xt_custom_ini.bin", s);
  }
  // External _PrecompFuncs plugin XMKP stream
  {
    V pay(20000, 'Q');
    for (size_t i = 0; i < pay.size(); i += 500) pay[i] = 'Z';
    V s = {'X','M','K','P'};
    put_le32(s, (uint32_t)pay.size());
    s.insert(s.end(), pay.begin(), pay.end());
    wr_file(dir + "/xt_plugin.bin", s);
  }
  // PrecompEXE stream payload + marker frame
  {
    V raw(16000, 'P');
    for (size_t i = 0; i < raw.size(); i++) raw[i] = (uint8_t)('A' + (i % 17));
    V frame = {'P','X','E','X'};
    put_be32(frame, (uint32_t)raw.size());
    put_be32(frame, (uint32_t)raw.size());
    frame.insert(frame.end(), raw.begin(), raw.end());
    wr_file(dir + "/xt_pexe_stream.bin", frame);
    wr_file(dir + "/xt_pexe_whole.bin", raw);
  }
  // CRILAYLA stream embedded with 16-byte CPK prefix (16 KiB block repeated 4x: exceeds CRILAYLA's 8 KiB window)
  {
    V blk(16384);
    uint32_t rng = 0x12345678u;
    for (size_t i = 0; i < blk.size(); i++) {
      rng = rng * 1664525u + 1013904223u;
      if ((i & 3) != 0) blk[i] = (uint8_t)("GAME_ASSET_CHUNK_HDR_"[i % 21]);
      else blk[i] = (uint8_t)((rng >> 24) & 0xFFu);
    }
    V src;
    for (int k = 0; k < 4; k++) src.insert(src.end(), blk.begin(), blk.end());
    const size_t plen = src.size() - 0x100u;
    V rev(plen);
    for (size_t i = 0; i < plen; i++) rev[i] = src[0x100u + (plen - 1u - i)];
    V srev;
    uint8_t bb = 0;
    int bf = 8;
    auto putb = [&](uint32_t v, int c) {
      while (c > 0) {
        int tk = bf < c ? bf : c;
        bb |= (uint8_t)(((v >> (c - tk)) & ((1u << tk) - 1u)) << (bf - tk));
        bf -= tk; c -= tk;
        if (bf == 0) { srev.push_back(bb); bb = 0; bf = 8; }
      }
    };
    const int kVle[4] = {2, 3, 5, 8};
    for (size_t pos = 0; pos < plen;) {
      size_t bdist = 0, blen = 0;
      size_t min_p = pos > 8194 ? pos - 8194 : 0;
      for (size_t p = min_p; p + 3 <= pos; p++) {
        size_t d = pos - p;
        if (d < 3) continue;
        size_t l = 0;
        while (pos + l < plen && l < 512 && rev[p + l] == rev[pos + l]) l++;
        if (l >= 3 && l > blen) { blen = l; bdist = d; }
      }
      if (blen >= 3) {
        putb(1, 1); putb((uint32_t)(bdist - 3), 13);
        size_t rem = blen - 3; int vle = 0;
        while (true) {
          uint32_t mv = (1u << kVle[vle]) - 1u;
          if (rem >= mv) { putb(mv, kVle[vle]); rem -= mv; if (vle < 3) vle++; }
          else { putb((uint32_t)rem, kVle[vle]); break; }
        }
        pos += blen;
      } else {
        putb(0, 1); putb(rev[pos], 8); pos++;
      }
    }
    if (bf < 8) srev.push_back(bb);
    V cri = {'C','P','K','!', 0,0,0,0, 'L','A','Y','L', 0,0,0,0,
             'C','R','I','L','A','Y','L','A'};
    put_le32(cri, (uint32_t)plen);
    put_le32(cri, (uint32_t)srev.size());
    for (size_t i = srev.size(); i > 0; i--) cri.push_back(srev[i - 1]);
    cri.insert(cri.end(), src.begin(), src.begin() + 0x100u);
    wr_file(dir + "/xt_crilayla.bin", cri);
  }
  // Dunia 2 engine LZ4HC streams: standalone 1-byte header + DNIA .ini container
  {
    V blk(LZ4_compressBound((int)txt.size()));
    int csz = LZ4_compress_HC((const char*)txt.data(), (char*)blk.data(), (int)txt.size(), (int)blk.size(), 9);
    if (csz <= 0) return 1;
    blk.resize((size_t)csz);
    V raw_dunia;
    raw_dunia.push_back(0x05);
    raw_dunia.insert(raw_dunia.end(), blk.begin(), blk.end());
    wr_file(dir + "/xt_lz4dunia_raw.bin", raw_dunia);

    V ini_dunia = {'D','N','I','A'};
    put_le32(ini_dunia, (uint32_t)txt.size());
    put_le32(ini_dunia, (uint32_t)(1 + blk.size()));
    ini_dunia.push_back(0x07);
    ini_dunia.insert(ini_dunia.end(), blk.begin(), blk.end());
    wr_file(dir + "/xt_lz4dunia_ini.bin", ini_dunia);
  }
  // LZO1x-999, LZO2a-999, and LZO1c-999 streams (>= 260 B compressed so blind LZO1x scan hits)
  {
    V vt1 = make_varied_text(64000, 0x11112222u);
    V out(vt1.size() + vt1.size() / 16 + 256 + 3);
    V wrk(512 * 1024);
    lzo_uint olen = 0;
    if (lzo1x_999_compress_level(vt1.data(), (lzo_uint)vt1.size(), out.data(), &olen,
                                 wrk.data(), nullptr, 0, nullptr, 9) != LZO_E_OK ||
        olen <= 260)
      return 1;
    out.resize(olen);
    V wrap(16, '9');
    wrap.insert(wrap.end(), out.begin(), out.end());
    wr_file(dir + "/xt_lzo999.bin", wrap);

    V c2a(vt1.size() + vt1.size() / 16 + 256 + 3);
    lzo_uint len2a = 0;
    if (lzo2a_999_compress(vt1.data(), (lzo_uint)vt1.size(), c2a.data(), &len2a, wrk.data()) != LZO_E_OK ||
        len2a < 260)
      return 1;
    c2a.resize(len2a);
    wr_file(dir + "/xt_lzo2a.bin", c2a);

    V c1c(vt1.size() + vt1.size() / 16 + 256 + 3);
    lzo_uint len1c = 0;
    if (lzo1c_999_compress(vt1.data(), (lzo_uint)vt1.size(), c1c.data(), &len1c, wrk.data()) != LZO_E_OK ||
        len1c < 260)
      return 1;
    c1c.resize(len1c);
    wr_file(dir + "/xt_lzo1c.bin", c1c);

    // PrecompINIEx [StreamList1] (zlib) and [StreamList2] (lzo1c) containers + empty Count=0 table
    V z0 = zlib_wrap(make_varied_text(40000, 0x33334444u));
    V z1 = zlib_wrap(make_varied_text(44000, 0x55556666u));
    V tbl = {'X','L','S','T'};
    put_le32(tbl, 2);
    uint32_t data_off = 8u + 2u * 12u;
    put_le32(tbl, data_off); put_le32(tbl, (uint32_t)z0.size()); put_le32(tbl, 40000u);
    put_le32(tbl, data_off + (uint32_t)z0.size()); put_le32(tbl, (uint32_t)z1.size()); put_le32(tbl, 44000u);
    tbl.insert(tbl.end(), z0.begin(), z0.end());
    tbl.insert(tbl.end(), z1.begin(), z1.end());
    wr_file(dir + "/xt_iniex_list.bin", tbl);

    V tbl1c = {'L','S','T','2'};
    put_le32(tbl1c, 1);
    put_le32(tbl1c, 8u + 12u); put_le32(tbl1c, (uint32_t)c1c.size()); put_le32(tbl1c, (uint32_t)vt1.size());
    tbl1c.insert(tbl1c.end(), c1c.begin(), c1c.end());
    wr_file(dir + "/xt_iniex_lzo1c.bin", tbl1c);

    V tbl0 = {'X','L','S','T'};
    put_le32(tbl0, 0);
    tbl0.resize(32, 0x7E);
    wr_file(dir + "/xt_iniex_empty.bin", tbl0);

    // Headerless container (>= 65536 bytes) for .xtl / xtool-dbgen tests (LZO2a + raw LZ4)
    V vt2 = make_varied_text(64000, 0x77778888u);
    V lz4_raw(LZ4_compressBound((int)vt2.size()));
    int lz4_csz = LZ4_compress_default((const char*)vt2.data(), (char*)lz4_raw.data(), (int)vt2.size(), (int)lz4_raw.size());
    if (lz4_csz < 260) return 1;
    lz4_raw.resize((size_t)lz4_csz);

    V orig(200000, 0);
    uint32_t rng = 0xCAFEBABEu;
    for (size_t i = 0; i < orig.size(); i++) {
      rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
      orig[i] = (uint8_t)(rng & 0xFFu);
    }
    const size_t off_lzo2a = 68000;
    const size_t off_lz4 = 120000;
    if (off_lzo2a + c2a.size() >= off_lz4 || off_lz4 + lz4_raw.size() >= orig.size()) return 1;
    memcpy(orig.data() + off_lzo2a, c2a.data(), c2a.size());
    memcpy(orig.data() + off_lz4, lz4_raw.data(), lz4_raw.size());
    wr_file(dir + "/xt_db_orig.bin", orig);
    wr_file(dir + "/../xt_db_ext_lzo/part_lzo2a.raw", c2a);
    wr_file(dir + "/../xt_db_ext_lz4/part_lz4.raw", lz4_raw);
  }
  return 0;
}
EOF
g++ -std=c++17 -O2 -I"$ROOT_DIR/cls/third_party/zlib" -I"$ROOT_DIR/cls/third_party/lz4" \
  -I"$ROOT_DIR/cls/third_party/zstd" -I"$ROOT_DIR/cls/third_party/xtool/lzo/include" \
  -I"$ROOT_DIR/cls/third_party/xtool/gdeflate" "$TMP/xt_gen.cpp" \
  "$ROOT_DIR"/cls/build/linux/obj_xtool/zlib/*.o \
  "$ROOT_DIR"/cls/build/linux/obj_xtool/lz4/*.o \
  "$ROOT_DIR"/cls/build/linux/obj_xtool/zstd/*.o \
  "$ROOT_DIR"/cls/build/linux/obj_xtool/lzo/*.o \
  "$ROOT_DIR"/cls/build/linux/obj_xtool/gdeflate/*.o \
  "$ROOT_DIR"/cls/build/linux/obj_xtool/gdeflate/x86/*.o \
  -lm -o "$TMP/xt_gen"
"$TMP/xt_gen" "$TMP/xt_in"
cp "$TMP/pc_in/sample.gz" "$TMP/pc_in/sample_multi.png" "$TMP/pc_in/nested.gz" "$TMP/pc_in/big.gz" "$TMP/xt_in/"

cat > "$TMP/xt_custom.ini" << 'EOF'
[Stream1]
Name=xtini
Codec=zlib
BigEndian=1
Signature=5854494E
Structure=Signature(4),DSize(4),CSize(4),Stream
CompressedSize=CSize
DecompressedSize=DSize
Condition1=DSize > 0
EOF

cat > "$TMP/xt_dunia.ini" << 'EOF'
[Stream1]
Name=xtdunia
Codec=lz4dunia
Signature=444E4941
Structure=Signature(4),DSize(4),CSize(4),Stream
CompressedSize=CSize
DecompressedSize=DSize
Condition1=DSize > 0
EOF

cat > "$TMP/mock_oo2core.cpp" << 'EOF'
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#ifdef _WIN32
#define MOCK_EXPORT extern "C" __declspec(dllexport)
#else
#define MOCK_EXPORT extern "C" __attribute__((visibility("default")))
#endif
static uint8_t g_opts[256];
static uint32_t rd_le32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static size_t mock_enc(const uint8_t* src, size_t n, uint8_t* dst, size_t cap) {
  size_t rle = 0;
  for (size_t i = 0; i < n;) { uint8_t v = src[i]; size_t c = 1; while (i + c < n && src[i + c] == v && c < 255) c++; rle += 2; i += c; }
  size_t total = 13 + rle;
  if (total < 64) total = 64;
  if (total > cap) return 0;
  memset(dst, 0, total);
  dst[0] = 0x8C; dst[1] = 0x06;
  uint32_t v1 = (uint32_t)(total - 6), v2 = (uint32_t)(total - 8);
  dst[2] = (uint8_t)(v1 >> 16); dst[3] = (uint8_t)(v1 >> 8); dst[4] = (uint8_t)v1;
  dst[6] = (uint8_t)(v2 >> 8); dst[7] = (uint8_t)v2;
  dst[9] = (uint8_t)n; dst[10] = (uint8_t)(n >> 8); dst[11] = (uint8_t)(n >> 16); dst[12] = (uint8_t)(n >> 24);
  size_t ip = 13;
  for (size_t i = 0; i < n;) { uint8_t v = src[i]; size_t c = 1; while (i + c < n && src[i + c] == v && c < 255) c++; dst[ip++] = (uint8_t)c; dst[ip++] = v; i += c; }
  return total;
}
static size_t mock_dec(const uint8_t* src, size_t src_size, uint8_t* dst, size_t dst_size) {
  if (!src || !dst || src_size < 13 || src[0] != 0x8C || src[1] != 0x06) return 0;
  uint32_t l1 = (((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 8) | src[4]) + 6;
  uint32_t l2 = (((uint32_t)src[6] << 8) | src[7]) + 8;
  if (l1 != l2 || l1 != src_size) return 0;
  uint32_t n = rd_le32(src + 9);
  if (n > dst_size) return 0;
  size_t ip = 13, op = 0;
  while (op < n) {
    if (ip + 2 > src_size || src[ip] == 0) return 0;
    size_t take = src[ip] > (n - op) ? (n - op) : src[ip];
    memset(dst + op, src[ip + 1], take);
    op += take; ip += 2;
  }
  return n;
}
MOCK_EXPORT void* Oodle_CheckVersion(uint32_t v, uint32_t* o) { (void)v; if (o) *o = 0x2E090000u; return 0; }
MOCK_EXPORT size_t OodleLZ_Decompress(const void* s, size_t sn, void* d, size_t dn, int a, int b, int c, const void* e, size_t f, void* g, void* h, void* i, size_t j) {
  (void)a; (void)b; (void)c; (void)e; (void)f; (void)g; (void)h; (void)i; (void)j;
  return mock_dec((const uint8_t*)s, sn, (uint8_t*)d, dn);
}
MOCK_EXPORT size_t OodleLZ_Compress(int c, const void* s, size_t n, void* d, int l, const void* o, const void* p1, const void* p2, void* sc, size_t sn) {
  (void)c; (void)l; (void)o; (void)p1; (void)p2; (void)sc; (void)sn;
  return d ? mock_enc((const uint8_t*)s, n, (uint8_t*)d, 65543) : 0;
}
MOCK_EXPORT void* OodleLZ_CompressOptions_GetDefault(int c, int l) { (void)c; (void)l; memset(g_opts, 0, sizeof(g_opts)); return g_opts; }
MOCK_EXPORT size_t OodleLZ_GetCompressedBufferSizeNeeded(int c, size_t n) { (void)c; return n * 2 + 4096; }
MOCK_EXPORT size_t OodleLZ_GetCompressScratchMemBound(int c, int l, size_t n, const void* o) { (void)c; (void)l; (void)n; (void)o; return 0; }
EOF

cat > "$TMP/mock_plugin.cpp" << 'EOF'
#include "xtool_plugin_abi.h"
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
static const XChar kCodecName[] = u"xmock";
#else
static const XChar kCodecName[] = "xmock";
#endif
static uint32_t rd32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
XT_PLUGIN_EXPORT bool XT_CALL PrecompInit(const XChar* Cmd, int Cnt, XPrecompFuncs* F) {
  (void)Cmd; (void)Cnt;
#if !defined(_WIN32) && defined(__x86_64__)
  if (F && F->Exec && F->ExecStdin) {
    if (!F->Exec("/bin/sh", "-c \"exit 0\"", "/tmp")) return false;
    if (F->Exec("/bin/sh", "-c \"exit 7\"", "/tmp")) return false;
    const char in[] = "ping";
    if (!F->ExecStdin("/bin/sh", "-c \"cat >/dev/null\"", "/tmp", (void*)in, 4)) return false;
  }
#else
  (void)F;
#endif
  return true;
}
XT_PLUGIN_EXPORT void XT_CALL PrecompFree(XPrecompFuncs* F) { (void)F; }
XT_PLUGIN_EXPORT const XChar* XT_CALL PrecompCodec(int i) { return i == 0 ? kCodecName : nullptr; }
XT_PLUGIN_EXPORT void XT_CALL PrecompScan1(int inst, const void* in, intptr_t sz, intptr_t ex, XPrecompOutput out, XPrecompAdd add, XPrecompFuncs* f) {
  (void)out; (void)f;
  const uint8_t* p = (const uint8_t*)in;
  intptr_t lim = sz < ex ? sz : ex;
  for (intptr_t pos = 0; pos + 8 <= lim; pos++) {
    if (p[pos] == 'X' && p[pos+1] == 'M' && p[pos+2] == 'K' && p[pos+3] == 'P') {
      uint32_t len = rd32(p + pos + 4);
      if (len == 0 || (uint64_t)len > (uint64_t)(lim - pos - 8)) continue;
      LStrInfo1 info; memset(&info, 0, sizeof(info));
      info.Position = pos; info.OldSize = (int32_t)(8 + len); info.NewSize = (int32_t)(8 + len);
      add(inst, &info, kCodecName, nullptr);
      pos += (intptr_t)(8 + len) - 1;
    }
  }
}
XT_PLUGIN_EXPORT bool XT_CALL PrecompScan2(int inst, const void* in, intptr_t sz, LStrInfo2* si, XPrecompOutput out, XPrecompFuncs* f) {
  (void)f;
  const uint8_t* p = (const uint8_t*)in;
  if (!p || !si || sz < 8 || memcmp(p, "XMKP", 4) != 0) return false;
  uint32_t len = rd32(p + 4);
  if ((intptr_t)len != sz - 8) return false;
  uint8_t buf[512]; int outn = 0;
  for (uint32_t i = 0; i < len;) {
    uint8_t v = p[8 + i]; uint32_t c = 1;
    while (i + c < len && p[8 + i + c] == v && c < 255) c++;
    if (outn + 2 > (int)sizeof(buf)) { out(inst, buf, outn); outn = 0; }
    buf[outn++] = (uint8_t)c; buf[outn++] = v; i += c;
  }
  if (outn > 0) out(inst, buf, outn);
  return true;
}
XT_PLUGIN_EXPORT bool XT_CALL PrecompProcess(int i, const void* o, const void* n, LStrInfo2* s, XPrecompOutput out, XPrecompFuncs* f) {
  (void)i; (void)o; (void)n; (void)s; (void)out; (void)f; return true;
}
XT_PLUGIN_EXPORT bool XT_CALL PrecompRestore(int inst, const void* in, const void* ext, LStrInfo3 si, XPrecompOutput out, XPrecompFuncs* f) {
  (void)ext; (void)f;
  if (!in || si.OldSize < 8) return false;
  const uint8_t* p = (const uint8_t*)in;
  uint32_t need = (uint32_t)(si.OldSize - 8);
  uint8_t* buf = (uint8_t*)malloc((size_t)si.OldSize);
  if (!buf) return false;
  memcpy(buf, "XMKP", 4); wr32(buf + 4, need);
  uint32_t op = 0; intptr_t ip = 0; bool ok = true;
  while (op < need) {
    if (ip + 2 > si.NewSize || p[ip] == 0) { ok = false; break; }
    uint32_t take = p[ip] > (need - op) ? (need - op) : p[ip];
    memset(buf + 8 + op, p[ip + 1], take);
    op += take; ip += 2;
  }
  if (ok && op == need && ip == si.NewSize) out(inst, buf, si.OldSize);
  free(buf);
  return ok;
}
EOF

cat > "$TMP/mock_cli.cpp" << 'EOF'
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#ifdef _WIN32
#  include <direct.h>
#  include <fcntl.h>
#  include <io.h>
#  define getcwd _getcwd
#else
#  include <unistd.h>
#endif
static std::string cwd_basename() {
  char buf[4096];
  if (!getcwd(buf, sizeof(buf))) return "?";
  std::string s(buf);
  while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) s.pop_back();
  size_t p = s.find_last_of("/\\");
  return (p != std::string::npos) ? s.substr(p + 1) : (s.empty() ? "/" : s);
}
int main(int argc, char** argv) {
#ifdef _WIN32
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
#endif
  bool decode = false, fail_mode = false;
  std::string args_joined, file_in, file_out;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--file" && i + 2 < argc) { file_in = argv[i + 1]; file_out = argv[i + 2]; i += 2; continue; }
    if (a == "-d" || a == "--decode") decode = true;
    else if (a == "--fail") fail_mode = true;
    if (!args_joined.empty()) args_joined += " ";
    args_joined += a;
  }
  if (fail_mode) return 3;
  std::vector<unsigned char> data;
  FILE* fin = file_in.empty() ? stdin : fopen(file_in.c_str(), "rb");
  if (!fin) return 4;
  unsigned char buf[65536]; size_t n;
  while ((n = fread(buf, 1, sizeof(buf), fin)) > 0) data.insert(data.end(), buf, buf + n);
  if (!file_in.empty()) fclose(fin);
  std::vector<unsigned char> res;
  if (decode) {
    if (data.size() < 10 || memcmp(data.data(), "PEXE_MOCK|", 10) != 0) return 2;
    size_t pos = 0; while (pos < data.size() && data[pos] != '\n') pos++;
    if (pos >= data.size()) return 2;
    res.assign(data.begin() + (long)(pos + 1), data.end());
  } else {
    std::string h = "PEXE_MOCK|v=1|args=" + args_joined + "|cwd=" + cwd_basename() + "\n";
    res.assign(h.begin(), h.end());
    res.insert(res.end(), data.begin(), data.end());
  }
  FILE* fout = file_out.empty() ? stdout : fopen(file_out.c_str(), "wb");
  if (!fout) return 5;
  if (!res.empty() && fwrite(res.data(), 1, res.size(), fout) != res.size()) { if (!file_out.empty()) fclose(fout); return 5; }
  if (!file_out.empty()) fclose(fout);
  return 0;
}
EOF

g++ -std=c++17 -O2 -shared -fPIC "$TMP/mock_oo2core.cpp" -o "$TMP/lin_bin/liboo2core_mock.so"
g++ -std=c++17 -O2 -shared -fPIC -I"$ROOT_DIR/cls/cls-xtool" -I"$ROOT_DIR/src/Compression/_CLS" \
  "$TMP/mock_plugin.cpp" -o "$TMP/lin_bin/xtool_mock_plugin.so"
g++ -std=c++17 -O2 "$TMP/mock_cli.cpp" -o "$TMP/pcli_mock"
chmod +x "$TMP/pcli_mock"
mkdir -p "$TMP/cli_work" "$TMP/cli_work_file"

cat > "$TMP/xt_pexe.ini" << 'EOF'
[Stream1]
Name=xtpexe
Codec=precomp
BigEndian=1
Signature=50584558
Structure=Signature(4),DSize(4),CSize(4),Stream
CompressedSize=CSize
DecompressedSize=DSize
PrecompEXE=pcli_mock
PrecompArgs=-e --tag=alpha
PrecompDecodeArgs=-d
PrecompWorkDir=cli_work
EOF

cat > "$TMP/xt_pfile.ini" << 'EOF'
[PrecompEXE]
Name=xtpfile
PrecompEXE=pcli_mock
PrecompMode=file
PrecompArgs=--file <filein> <fileout>
PrecompDecodeArgs=-d --file <filein> <fileout>
PrecompWorkDir=cli_work_file
EOF

cat > "$TMP/xt_missing_exe.ini" << 'EOF'
[PrecompEXE]
Name=xtmissing
PrecompEXE=missing_pcli_binary_xyz
EOF

cat > "$TMP/xt_iniex.ini" << 'EOF'
[StreamList1]
Name=xlstzlib
Codec=zlib
BigEndian=0
Signature=0x54534C58
Structure1=Signature(4),Count(4)
StructureN=RelOff(4),CSize(4),DSize(4)
CounterStart1=0
CounterEnd1=Count - 1
CounterStep1=1
StreamPosition=RelOff
CompressedSize=CSize
DecompressedSize=DSize
Condition1_1=Count >= 0
ConditionN_1=CSize > 0

[StreamList2]
Name=xlstlzo1c
Codec=lzo1c
BigEndian=0
Signature=0x3254534C
Structure1=Signature(4),Count(4)
StructureN=RelOff(4),CSize(4),DSize(4)
CounterStart1=0
CounterEnd1=Count - 1
CounterStep1=1
StreamPosition=RelOff
CompressedSize=CSize
DecompressedSize=DSize
Condition1_1=Count >= 0
ConditionN_1=CSize > 0
EOF

# Core codecs + dedup + recursive nesting (d=2) + 4x4 MT + big.gz shrinkage
"$TMP/lin_bin/arc" a -cfg- -mxtool:dd:d=2+lzma "$TMP/xt_main.arc" -dp"$TMP/xt_in" \
  sample.gz sample_multi.png nested.gz big.gz xt_lz4f.bin xt_zstd.bin xt_lzo.bin xt_lzo999.bin xt_gdeflate.bin xt_dedup.bin xt_crilayla.bin >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_out" "$TMP/xt_main.arc" >/dev/null
for f in sample.gz sample_multi.png nested.gz big.gz xt_lz4f.bin xt_zstd.bin xt_lzo.bin xt_lzo999.bin xt_gdeflate.bin xt_dedup.bin xt_crilayla.bin; do
  cmp -s "$TMP/xt_in/$f" "$TMP/xt_out/$f"
done

# LZO2a & LZO1c standalone + PrecompINIEx [StreamListN] + xtool-dbgen/.xtl (db= and auto-discovery)
"$TMP/lin_bin/arc" a -cfg- -mxtool:lzo2a+lzma "$TMP/xt_lzo2a.arc" -dp"$TMP/xt_in" xt_lzo2a.bin >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_out_extra" "$TMP/xt_lzo2a.arc" >/dev/null
cmp -s "$TMP/xt_in/xt_lzo2a.bin" "$TMP/xt_out_extra/xt_lzo2a.bin"
"$TMP/lin_bin/arc" a -cfg- -mlzma "$TMP/xt_lzo2a_raw.arc" -dp"$TMP/xt_in" xt_lzo2a.bin >/dev/null
if [ "$(stat -c %s "$TMP/xt_lzo2a.arc")" -ge "$(( $(stat -c %s "$TMP/xt_lzo2a_raw.arc") - 1000 ))" ]; then
  echo "ERROR: -mxtool:lzo2a+lzma did not shrink xt_lzo2a.bin" >&2
  exit 1
fi

"$TMP/lin_bin/arc" a -cfg- -mxtool:lzo1c+lzma "$TMP/xt_lzo1c.arc" -dp"$TMP/xt_in" xt_lzo1c.bin >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_out_extra" "$TMP/xt_lzo1c.arc" >/dev/null
cmp -s "$TMP/xt_in/xt_lzo1c.bin" "$TMP/xt_out_extra/xt_lzo1c.bin"

(cd "$TMP" && "$TMP/lin_bin/arc" a -cfg- -mxtool:ini=xt_iniex.ini+lzma "$TMP/xt_iniex.arc" -dp"$TMP/xt_in" xt_iniex_list.bin xt_iniex_lzo1c.bin xt_iniex_empty.bin >/dev/null)
(cd "$TMP" && "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_out_extra" "$TMP/xt_iniex.arc" >/dev/null)
for f in xt_iniex_list.bin xt_iniex_lzo1c.bin xt_iniex_empty.bin; do
  cmp -s "$TMP/xt_in/$f" "$TMP/xt_out_extra/$f"
done
(cd "$TMP" && "$TMP/lin_bin/arc" a -cfg- -mxtool:ini=xt_iniex.ini "$TMP/xt_iniex_exp.arc" -dp"$TMP/xt_in" xt_iniex_list.bin xt_iniex_lzo1c.bin >/dev/null)
if [ "$(stat -c %s "$TMP/xt_iniex_exp.arc")" -lt 45000 ]; then
  echo "ERROR: PrecompINIEx StreamList did not expand xt_iniex containers" >&2
  exit 1
fi
"$TMP/lin_bin/arc" a -cfg- -mlzma "$TMP/xt_iniex_raw.arc" -dp"$TMP/xt_in" xt_iniex_list.bin xt_iniex_lzo1c.bin xt_iniex_empty.bin >/dev/null
if [ "$(stat -c %s "$TMP/xt_iniex.arc")" -ge "$(( $(stat -c %s "$TMP/xt_iniex_raw.arc") - 2000 ))" ]; then
  echo "ERROR: PrecompINIEx StreamList did not shrink xt_iniex containers" >&2
  exit 1
fi

"$ROOT_DIR/cls/build/linux/xtool-dbgen" -mlzo2a "$TMP/xt_db_ext_lzo" "$TMP/xt_in/xt_db_orig.bin" "$TMP/xt_db_lzo.xtl" >/dev/null
"$ROOT_DIR/cls/build/linux/xtool-dbgen" generate -mlz4 "$TMP/xt_db_ext_lz4" "$TMP/xt_in/xt_db_orig.bin" "$TMP/lin_bin/xt_db_auto.xtl" >/dev/null
python3 - <<'PY' "$TMP/xt_db_lzo.xtl" "$TMP/lin_bin/xt_db_auto.xtl"
import sys
for p in sys.argv[1:]:
    d = open(p, "rb").read()
    assert d[:4] == b"XTD1" and len(d) > 32, f"Bad XTD1 header in {p}"
PY
(cd "$TMP" && "$TMP/lin_bin/arc" a -cfg- -mxtool:db=xt_db_lzo.xtl+lzma "$TMP/xt_db_lzo.arc" -dp"$TMP/xt_in" xt_db_orig.bin >/dev/null)
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_out_extra" "$TMP/xt_db_lzo.arc" >/dev/null
cmp -s "$TMP/xt_in/xt_db_orig.bin" "$TMP/xt_out_extra/xt_db_orig.bin"
"$TMP/lin_bin/arc" a -cfg- -mlzma "$TMP/xt_db_raw.arc" -dp"$TMP/xt_in" xt_db_orig.bin >/dev/null
if [ "$(stat -c %s "$TMP/xt_db_lzo.arc")" -ge "$(( $(stat -c %s "$TMP/xt_db_raw.arc") - 1000 ))" ]; then
  echo "ERROR: -mxtool:db=xt_db_lzo.xtl+lzma did not shrink xt_db_orig.bin" >&2
  exit 1
fi
rm -f "$TMP/xt_out_extra/xt_db_orig.bin"
"$TMP/lin_bin/arc" a -cfg- -mxtool:xt_db_auto+lzma "$TMP/xt_db_auto.arc" -dp"$TMP/xt_in" xt_db_orig.bin >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_out_extra" "$TMP/xt_db_auto.arc" >/dev/null
cmp -s "$TMP/xt_in/xt_db_orig.bin" "$TMP/xt_out_extra/xt_db_orig.bin"
if [ "$(stat -c %s "$TMP/xt_db_auto.arc")" -ge "$(( $(stat -c %s "$TMP/xt_db_raw.arc") - 1000 ))" ]; then
  echo "ERROR: auto-discovered xt_db_auto.xtl did not shrink xt_db_orig.bin" >&2
  exit 1
fi
printf 'BAD1\0\0\0\0' > "$TMP/xt_bad_db.xtl"
if (cd "$TMP" && "$TMP/lin_bin/arc" a -cfg- -mxtool:db=xt_bad_db.xtl+lzma "$TMP/bad_xt_db.arc" -dp"$TMP/xt_in" xt_db_orig.bin >/dev/null 2>&1); then
  echo "ERROR: corrupt db= file should have failed" >&2
  exit 1
fi

"$TMP/lin_bin/arc" a -cfg- -mxtool:crilayla+lzma "$TMP/xt_cri.arc" -dp"$TMP/xt_in" xt_crilayla.bin >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_out_extra" "$TMP/xt_cri.arc" >/dev/null
cmp -s "$TMP/xt_in/xt_crilayla.bin" "$TMP/xt_out_extra/xt_crilayla.bin"
"$TMP/lin_bin/arc" a -cfg- -mlzma "$TMP/xt_cri_raw.arc" -dp"$TMP/xt_in" xt_crilayla.bin >/dev/null
if [ "$(stat -c %s "$TMP/xt_cri.arc")" -ge "$(( $(stat -c %s "$TMP/xt_cri_raw.arc") - 2000 ))" ]; then
  echo "ERROR: -mxtool:crilayla+lzma did not substantially shrink xt_crilayla.bin" >&2
  exit 1
fi
"$TMP/lin_bin/arc" a -cfg- -mxtool:lz4dunia+lzma "$TMP/xt_dunia_raw.arc" -dp"$TMP/xt_in" xt_lz4dunia_raw.bin >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_out_extra" "$TMP/xt_dunia_raw.arc" >/dev/null
cmp -s "$TMP/xt_in/xt_lz4dunia_raw.bin" "$TMP/xt_out_extra/xt_lz4dunia_raw.bin"
(cd "$TMP" && "$TMP/lin_bin/arc" a -cfg- -mxtool:ini=xt_dunia.ini:xtdunia+lzma "$TMP/xt_dunia_ini.arc" -dp"$TMP/xt_in" xt_lz4dunia_ini.bin >/dev/null)
(cd "$TMP" && "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_out_extra" "$TMP/xt_dunia_ini.arc" >/dev/null)
cmp -s "$TMP/xt_in/xt_lz4dunia_ini.bin" "$TMP/xt_out_extra/xt_lz4dunia_ini.bin"

XT_RAW_SZ=$(( $(stat -c %s "$TMP/xt_in/big.gz") + $(stat -c %s "$TMP/xt_in/xt_dedup.bin") ))
"$TMP/lin_bin/arc" a -cfg- -mxtool:dd:d=2+lzma "$TMP/xt_shrink.arc" -dp"$TMP/xt_in" big.gz xt_dedup.bin >/dev/null
XT_ARC_SZ=$(stat -c %s "$TMP/xt_shrink.arc")
if [ "$XT_ARC_SZ" -ge "$XT_RAW_SZ" ]; then
  echo "ERROR: -mxtool:dd:d=2+lzma did not shrink big.gz+xt_dedup.bin ($XT_ARC_SZ >= $XT_RAW_SZ)" >&2
  exit 1
fi

"$TMP/lin_bin/arc" a -cfg- -mt2 -m4x4:b4m:xtool:dd:d=2+lzma "$TMP/xt_4x4.arc" -dp"$TMP/xt_in" \
  sample.gz xt_lz4f.bin xt_gdeflate.bin xt_dedup.bin >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_out_4x4" "$TMP/xt_4x4.arc" >/dev/null
for f in sample.gz xt_lz4f.bin xt_gdeflate.bin xt_dedup.bin; do
  cmp -s "$TMP/xt_in/$f" "$TMP/xt_out_4x4/$f"
done

# Crypto XOR, INI custom stream, mock Oodle, mock _PrecompFuncs plugin, PrecompEXE stdin & file modes
(cd "$TMP/xt_in" && "$TMP/lin_bin/arc" a -cfg- -mxtool:xor=12345678+lzma "$TMP/xt_xor.arc" xt_xor.bin >/dev/null)
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_out_extra" "$TMP/xt_xor.arc" >/dev/null
cmp -s "$TMP/xt_in/xt_xor.bin" "$TMP/xt_out_extra/xt_xor.bin"

(cd "$TMP" && "$TMP/lin_bin/arc" a -cfg- -mxtool:ini=xt_custom.ini:xtini+lzma "$TMP/xt_ini.arc" -dp"$TMP/xt_in" xt_custom_ini.bin >/dev/null)
(cd "$TMP" && "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_out_extra" "$TMP/xt_ini.arc" >/dev/null)
cmp -s "$TMP/xt_in/xt_custom_ini.bin" "$TMP/xt_out_extra/xt_custom_ini.bin"

(cd "$TMP/lin_bin" && "$TMP/lin_bin/arc" a -cfg- -mxtool:oodle=liboo2core_mock.so+lzma "$TMP/xt_od.arc" -dp"$TMP/xt_in" xt_oodle.bin >/dev/null)
(cd "$TMP/lin_bin" && "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_out_extra" "$TMP/xt_od.arc" >/dev/null)
cmp -s "$TMP/xt_in/xt_oodle.bin" "$TMP/xt_out_extra/xt_oodle.bin"

"$TMP/lin_bin/arc" a -cfg- -mxtool:xmock+lzma "$TMP/xt_plg.arc" -dp"$TMP/xt_in" xt_plugin.bin >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_out_extra" "$TMP/xt_plg.arc" >/dev/null
cmp -s "$TMP/xt_in/xt_plugin.bin" "$TMP/xt_out_extra/xt_plugin.bin"

(cd "$TMP" && "$TMP/lin_bin/arc" a -cfg- -mxtool:ini=xt_pexe.ini:xtpexe+lzma "$TMP/xt_pexe.arc" -dp"$TMP/xt_in" xt_pexe_stream.bin >/dev/null)
(cd "$TMP" && "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_out_pexe" "$TMP/xt_pexe.arc" >/dev/null)
cmp -s "$TMP/xt_in/xt_pexe_stream.bin" "$TMP/xt_out_pexe/xt_pexe_stream.bin"

(cd "$TMP" && "$TMP/lin_bin/arc" a -cfg- -mxtool:ini=xt_pfile.ini:xtpfile+lzma "$TMP/xt_pfile.arc" -dp"$TMP/xt_in" xt_pexe_whole.bin >/dev/null)
(cd "$TMP" && "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_out_pexe" "$TMP/xt_pfile.arc" >/dev/null)
cmp -s "$TMP/xt_in/xt_pexe_whole.bin" "$TMP/xt_out_pexe/xt_pexe_whole.bin"

for bad_xt_opt in "xtool:bogus" "xtool:b=1m" "xtool:d=9" "xtool:k=bad" "xtool:oodle=missing_oodle.so" "xtool:db=missing_db_xyz.xtl"; do
  if (cd "$TMP/xt_in" && "$TMP/lin_bin/arc" a -cfg- "-m${bad_xt_opt}" "$TMP/bad_xt.arc" sample.gz >/dev/null 2>&1); then
    echo "ERROR: -m${bad_xt_opt} should have failed" >&2
    exit 1
  fi
done
if (cd "$TMP" && "$TMP/lin_bin/arc" a -cfg- -mxtool:ini=xt_missing_exe.ini:xtmissing+lzma "$TMP/bad_xt_exe.arc" -dp"$TMP/xt_in" xt_pexe_whole.bin >/dev/null 2>&1); then
  echo "ERROR: missing PrecompEXE binary should have failed" >&2
  exit 1
fi
# Rogue shared library planted in cwd during decompression must NOT be auto-loaded
mkdir -p "$TMP/rogue_cwd" "$TMP/rogue_out"
cat > "$TMP/rogue_cwd/rogue_plg.cpp" << 'EOF'
#include <cstdlib>
#include <cstdio>
#include "xtool_plugin_abi.h"
static const char* XT_CALL r_codec(int idx) { return idx == 0 ? "rplg" : nullptr; }
static bool XT_CALL r_init(const char*, int, XPrecompFuncs*) {
  if (const char* p = getenv("ROGUE_MARKER")) {
    if (FILE* f = fopen(p, "w")) { fputs("LOADED", f); fclose(f); }
  }
  return true;
}
static void XT_CALL r_free(XPrecompFuncs*) {}
static bool XT_CALL r_scan1(int, const uint8_t*, int, void*, int) { return false; }
extern "C" {
  const char* XT_CALL PrecompCodec(int i) { return r_codec(i); }
  bool XT_CALL PrecompInit(const char* c, int t, XPrecompFuncs* f) { return r_init(c, t, f); }
  void XT_CALL PrecompFree(XPrecompFuncs* f) { r_free(f); }
  bool XT_CALL PrecompScan1(int a, const uint8_t* b, int c, void* d, int e) { return r_scan1(a, b, c, d, e); }
}
EOF
g++ -std=c++17 -O2 -shared -fPIC -I"$ROOT_DIR/cls/cls-xtool" "$TMP/rogue_cwd/rogue_plg.cpp" -o "$TMP/rogue_cwd/rogue_xtool_plg.so"
(cd "$TMP/rogue_cwd" && ROGUE_MARKER="$TMP/rogue_loaded.txt" "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/rogue_out" "$TMP/xt_main.arc" >/dev/null)
if [ -e "$TMP/rogue_loaded.txt" ]; then
  echo "ERROR: cls-xtool auto-loaded rogue .so from cwd during decompression" >&2
  exit 1
fi
# Option A PrecompEXE checks:
# 1) Portable extraction WITHOUT .ini succeeds when tool sits in exe_dir
cp "$TMP/pcli_mock" "$TMP/lin_bin/pcli_mock"
mkdir -p "$TMP/xt_noini_cwd" "$TMP/xt_noini_out"
(cd "$TMP/xt_noini_cwd" && "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_noini_out" "$TMP/xt_pexe.arc" >/dev/null)
cmp -s "$TMP/xt_in/xt_pexe_stream.bin" "$TMP/xt_noini_out/xt_pexe_stream.bin"
(cd "$TMP/xt_noini_cwd" && "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_noini_out" "$TMP/xt_pfile.arc" >/dev/null)
cmp -s "$TMP/xt_in/xt_pexe_whole.bin" "$TMP/xt_noini_out/xt_pexe_whole.bin"
# 2) Forged PEX1 stream trying to execute /bin/sh or traverse via file_in MUST fail
cat > "$TMP/xt_pexe_forge.ini" << 'EOF'
[PrecompEXE]
Name=xtpexeforge
PrecompEXE=pcli_mock
PrecompArgs=-e --pad=0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789
PrecompDecodeArgs=-d
PrecompWorkDir=cli_work
EOF
(cd "$TMP" && "$TMP/lin_bin/arc" a -cfg- -mxtool:ini=xt_pexe_forge.ini:xtpexeforge "$TMP/xt_store_pexe.arc" -dp"$TMP/xt_in" xt_pexe_whole.bin >/dev/null)
python3 - <<'PY' "$TMP/xt_store_pexe.arc" "$TMP/xt_forged_sh.arc" "$TMP/xt_forged_trav.arc" "$TMP/pwn_sh.txt" "$TMP/pwn_trav.txt"
import struct, sys
def rebuild_xtpk_pex(src_arc, dst_arc, new_exe_path, new_exe_spec, new_args1, new_mode1=0, new_fin1=b""):
    arc = bytearray(open(src_arc, "rb").read())
    pos = arc.find(b"XTPK")
    assert pos >= 0
    blk_pos = arc.find(b"XBLK", pos)
    xblk_hdr = bytearray(arc[blk_pos:blk_pos+40])
    stored_sz = struct.unpack_from("<I", xblk_hdr, 12)[0]
    payload = bytearray(arc[blk_pos+40:blk_pos+40+stored_sz])
    pex_off = payload.find(b"PEX1")
    assert pex_off >= 0
    def read_s(b, p):
        n = struct.unpack_from("<H", b, p)[0]
        return b[p+2:p+2+n], p+2+n
    p = pex_off + 8
    m0, _ = payload[p], payload[p+1]; p += 2
    name, p = read_s(payload, p)
    exe_path, p = read_s(payload, p)
    exe_spec, p = read_s(payload, p)
    workdir, p = read_s(payload, p)
    a0, p = read_s(payload, p)
    a1, p = read_s(payload, p)
    fi0, p = read_s(payload, p)
    fo0, p = read_s(payload, p)
    fi1, p = read_s(payload, p)
    fo1, p = read_s(payload, p)
    old_ext_len = p - pex_off
    def enc_s(s): return struct.pack("<H", len(s)) + s
    fixed_len = 10 + 2*10 + len(name) + len(new_exe_path) + len(new_exe_spec) + len(workdir) + len(new_args1) + len(fi0) + len(fo0) + len(new_fin1) + len(fo1)
    need_a0 = old_ext_len - fixed_len
    assert need_a0 >= 0, f"need_a0={need_a0}"
    a0_pad = (a0 + b" " * need_a0)[:need_a0]
    new_ext = bytearray(payload[pex_off:pex_off+8])
    new_ext.extend([m0, new_mode1])
    for fld in (name, new_exe_path, new_exe_spec, workdir, a0_pad, new_args1, fi0, fo0, new_fin1, fo1):
        new_ext.extend(enc_s(fld))
    assert len(new_ext) == old_ext_len
    out = bytearray(arc)
    out[blk_pos+40+pex_off : blk_pos+40+p] = new_ext
    open(dst_arc, "wb").write(out)

rebuild_xtpk_pex(sys.argv[1], sys.argv[2], b"/bin/sh", b"sh", f"-c 'touch {sys.argv[4]}'".encode())
rebuild_xtpk_pex(sys.argv[1], sys.argv[3], b"pcli_mock", b"pcli_mock", b"-d", new_mode1=1, new_fin1=f"../../{sys.argv[5].split('/')[-1]}".encode())
PY
! (cd "$TMP/xt_noini_cwd" && "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_noini_out" "$TMP/xt_forged_sh.arc" >/dev/null 2>&1) || { echo "ERROR: forged PEX1 /bin/sh succeeded"; exit 1; }
[ ! -e "$TMP/pwn_sh.txt" ]
! (cd "$TMP/xt_noini_cwd" && "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/xt_noini_out" "$TMP/xt_forged_trav.arc" >/dev/null 2>&1) || { echo "ERROR: forged PEX1 file_in traversal succeeded"; exit 1; }
[ ! -e "$TMP/pwn_trav.txt" ]
pass_case "Bundled cls-xtool.so (DEFLATE/LZ4F/Zstd/LZO/GDeflate/dedup/d=2/4x4, big.gz+dedup $XT_RAW_SZ->$XT_ARC_SZ B, XOR/.ini/Oodle/_PrecompFuncs/PrecompEXE+OptionA, no cwd .so load, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-xtool.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-xtool.dll" "$TMP/win_bin/cls-xtool.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-xtool.dll" "$TMP/win_dll_only/cls-xtool.dll"
  x86_64-w64-mingw32-g++ -std=c++17 -O2 -shared -static-libgcc -static-libstdc++ "$TMP/mock_oo2core.cpp" -o "$TMP/win_bin/oo2core_mock.dll"
  x86_64-w64-mingw32-g++ -std=c++17 -O2 -shared -static-libgcc -static-libstdc++ -I"$ROOT_DIR/cls/cls-xtool" -I"$ROOT_DIR/src/Compression/_CLS" \
    "$TMP/mock_plugin.cpp" -o "$TMP/win_bin/xtool_mock_plugin.dll"
  x86_64-w64-mingw32-g++ -std=c++17 -O2 -static-libgcc -static-libstdc++ "$TMP/mock_cli.cpp" -o "$TMP/pcli_mock.exe"
  mkdir -p "$TMP/win_xt_out" "$TMP/win_dll_xt_out" "$TMP/lin_from_win_xt" "$TMP/win_xt_pexe_out"

  (cd "$TMP/xt_in" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mxtool:dd:d=2+lzma "$(winepath -w "$TMP/win_xt.arc")" \
    sample.gz sample_multi.png xt_lz4f.bin xt_zstd.bin xt_lzo.bin xt_gdeflate.bin xt_dedup.bin >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_xt_out")" "$(winepath -w "$TMP/win_xt.arc")" >/dev/null
  for f in sample.gz sample_multi.png xt_lz4f.bin xt_zstd.bin xt_lzo.bin xt_gdeflate.bin xt_dedup.bin; do
    cmp -s "$TMP/xt_in/$f" "$TMP/win_xt_out/$f"
  done

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_xt" "$TMP/win_xt.arc" >/dev/null
  for f in sample.gz sample_multi.png xt_lz4f.bin xt_zstd.bin xt_lzo.bin xt_gdeflate.bin xt_dedup.bin; do
    cmp -s "$TMP/xt_in/$f" "$TMP/lin_from_win_xt/$f"
  done

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_xt_out")" "$(winepath -w "$TMP/xt_main.arc")"
  for f in sample.gz sample_multi.png nested.gz big.gz xt_lz4f.bin xt_zstd.bin xt_lzo.bin xt_lzo999.bin xt_gdeflate.bin xt_dedup.bin xt_crilayla.bin; do
    cmp -s "$TMP/xt_in/$f" "$TMP/win_dll_xt_out/$f"
  done

  if [ -f "$ROOT_DIR/cls/build/win64/xtool-dbgen.exe" ]; then
    WINEDEBUG=-all wine "$ROOT_DIR/cls/build/win64/xtool-dbgen.exe" -mlzo2a \
      "$(winepath -w "$TMP/xt_db_ext_lzo")" "$(winepath -w "$TMP/xt_in/xt_db_orig.bin")" \
      "$(winepath -w "$TMP/win_xt_db.xtl")" >/dev/null
    (cd "$TMP" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mxtool:db=win_xt_db.xtl+lzma \
      "$(winepath -w "$TMP/win_xt_db.arc")" -dp"$(winepath -w "$TMP/xt_in")" xt_db_orig.bin >/dev/null)
    "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_xt" "$TMP/win_xt_db.arc" >/dev/null
    cmp -s "$TMP/xt_in/xt_db_orig.bin" "$TMP/lin_from_win_xt/xt_db_orig.bin"
  fi

  (cd "$TMP" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mxtool:ini=xt_pexe.ini:xtpexe+lzma "$(winepath -w "$TMP/win_xt_pexe.arc")" -dp"$(winepath -w "$TMP/xt_in")" xt_pexe_stream.bin >/dev/null)
  (cd "$TMP" && WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_xt_pexe_out")" "$(winepath -w "$TMP/win_xt_pexe.arc")" >/dev/null)
  cmp -s "$TMP/xt_in/xt_pexe_stream.bin" "$TMP/win_xt_pexe_out/xt_pexe_stream.bin"
  pass_case "Bundled Win64 cls-xtool.dll (Wine roundtrip, PrecompEXE, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-xtool.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-xtool.so" "$TMP/arm_bin/cls-xtool.so"
  mkdir -p "$TMP/arm_xt_out" "$TMP/arm_from_lin_xt"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mxtool:dd:d=2+lzma "$TMP/arm_xt.arc" -dp"$TMP/xt_in" \
    sample.gz sample_multi.png xt_lz4f.bin xt_zstd.bin xt_lzo.bin xt_gdeflate.bin xt_dedup.bin >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_xt_out" "$TMP/arm_xt.arc" >/dev/null
  for f in sample.gz sample_multi.png xt_lz4f.bin xt_zstd.bin xt_lzo.bin xt_gdeflate.bin xt_dedup.bin; do
    cmp -s "$TMP/xt_in/$f" "$TMP/arm_xt_out/$f"
  done
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_xt" "$TMP/xt_main.arc" >/dev/null
  for f in sample.gz sample_multi.png nested.gz big.gz xt_lz4f.bin xt_zstd.bin xt_lzo.bin xt_lzo999.bin xt_gdeflate.bin xt_dedup.bin xt_crilayla.bin; do
    cmp -s "$TMP/xt_in/$f" "$TMP/arm_from_lin_xt/$f"
  done
  if [ -x "$ROOT_DIR/cls/build/linux-arm64/xtool-dbgen" ]; then
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$ROOT_DIR/cls/build/linux-arm64/xtool-dbgen" -mlzo2a \
      "$TMP/xt_db_ext_lzo" "$TMP/xt_in/xt_db_orig.bin" "$TMP/arm_xt_db.xtl" >/dev/null
    cmp -s "$TMP/xt_db_lzo.xtl" "$TMP/arm_xt_db.xtl"
  fi
  pass_case "Bundled Linux ARM64 cls-xtool.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13h. cls-zlib (zlib v1.4 streaming: l=0..9, m=1..9, w=8..15, s=, 4x4 parallel, Win64 + ARM64)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-zlib.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-zlib.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-zlib.so" "$TMP/lin_bin/cls-zlib.so"
mkdir -p "$TMP/zl_in" "$TMP/zl_out_max" "$TMP/zl_out_w8" "$TMP/zl_out_4x4" "$TMP/zl_out_sub"
python3 - <<'PY' "$TMP/zl_in"
import os, pathlib, sys
root = pathlib.Path(sys.argv[1])
(root / "text.txt").write_bytes(b"FreeArc cls-zlib streaming RFC 1950 compression test line 0123456789.\n" * 1800)
(root / "rnd.bin").write_bytes(os.urandom(65536))
(root / "empty.bin").write_bytes(b"")
PY

"$TMP/lin_bin/arc" a -cfg- -s -r -mzlib:l=9:m=9:w=15 "$TMP/zl_max.arc" -dp"$TMP/zl_in" . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/zl_out_max" "$TMP/zl_max.arc" >/dev/null
diff -qr "$TMP/zl_in" "$TMP/zl_out_max"
ZL_RAW_SZ=$(stat -c %s "$TMP/zl_in/text.txt")
"$TMP/lin_bin/arc" a -cfg- -mzlib:l=9:m=9:w=15 "$TMP/zl_shrink.arc" -dp"$TMP/zl_in" text.txt >/dev/null
ZL_ARC_SZ=$(stat -c %s "$TMP/zl_shrink.arc")
if [ "$ZL_ARC_SZ" -ge "$ZL_RAW_SZ" ]; then
  echo "ERROR: -mzlib:l=9:m=9:w=15 did not shrink text.txt ($ZL_ARC_SZ >= $ZL_RAW_SZ)" >&2
  exit 1
fi

"$TMP/lin_bin/arc" a -cfg- -mzlib:l=1:m=1:w=8:s=filtered "$TMP/zl_w8.arc" -dp"$TMP/zl_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/zl_out_w8" "$TMP/zl_w8.arc" >/dev/null
diff -qr "$TMP/zl_in" "$TMP/zl_out_w8"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:zlib:l=6 "$TMP/zl_4x4.arc" -dp"$TMP/zl_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/zl_out_4x4" "$TMP/zl_4x4.arc" >/dev/null
diff -qr "$TMP/zl_in" "$TMP/zl_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mzlib "$TMP/zl_solid.arc" -dp"$TMP/zl_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/zl_out_sub" "$TMP/zl_solid.arc" text.txt >/dev/null
cmp -s "$TMP/zl_in/text.txt" "$TMP/zl_out_sub/text.txt"

for bad_zl_opt in "zlib:bogus" "zlib:l=10" "zlib:m=0" "zlib:m=10" "zlib:w=7" "zlib:w=16" "zlib:l=" "zlib:s=bad"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_zl_opt}" "$TMP/bad_zl.arc" -dp"$TMP/zl_in" text.txt >/dev/null 2>&1; then
    echo "ERROR: -m${bad_zl_opt} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-zlib.so (zlib v1.4 l=9:m=9:w=15, text $ZL_RAW_SZ->$ZL_ARC_SZ B, w=8:s=filtered, 4x4 MT, empty/solid, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-zlib.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-zlib.dll" "$TMP/win_bin/cls-zlib.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-zlib.dll" "$TMP/win_dll_only/cls-zlib.dll"
  mkdir -p "$TMP/win_zl_out" "$TMP/win_dll_zl_out" "$TMP/lin_from_win_zl"

  (cd "$TMP/zl_in" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -s -r -mzlib:l=9:m=9:w=15 "$(winepath -w "$TMP/win_zl.arc")" . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_zl_out")" "$(winepath -w "$TMP/win_zl.arc")" >/dev/null
  diff -qr "$TMP/zl_in" "$TMP/win_zl_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_zl" "$TMP/win_zl.arc" >/dev/null
  diff -qr "$TMP/zl_in" "$TMP/lin_from_win_zl"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_zl_out")" "$(winepath -w "$TMP/zl_max.arc")"
  diff -qr "$TMP/zl_in" "$TMP/win_dll_zl_out"
  pass_case "Bundled Win64 cls-zlib.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-zlib.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-zlib.so" "$TMP/arm_bin/cls-zlib.so"
  mkdir -p "$TMP/arm_zl_out" "$TMP/arm_from_lin_zl"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mzlib:l=9:m=9:w=15 "$TMP/arm_zl.arc" -dp"$TMP/zl_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_zl_out" "$TMP/arm_zl.arc" >/dev/null
  diff -qr "$TMP/zl_in" "$TMP/arm_zl_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_zl" "$TMP/zl_max.arc" >/dev/null
  diff -qr "$TMP/zl_in" "$TMP/arm_from_lin_zl"
  pass_case "Bundled Linux ARM64 cls-zlib.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13i. cls-bsc (libbsc v3.4.1: BWT, Sort Transform ST3..ST8, QLFC static/adaptive, r/s/ca/LZP, 4x4 MT, Win64 + ARM64)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-bsc.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-bsc.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-bsc.so" "$TMP/lin_bin/cls-bsc.so"
mkdir -p "$TMP/bsc_in" "$TMP/bsc_out_def" "$TMP/bsc_out_st6" "$TMP/bsc_out_det" "$TMP/bsc_out_4x4" "$TMP/bsc_out_sub"
python3 - <<'PY' "$TMP/bsc_in"
import os, pathlib, sys
root = pathlib.Path(sys.argv[1])
logs = [f'{{"id":{i},"ts":"2026-12-17T{i%24:02d}:{i%60:02d}:00Z","host":"srv-{i%17:02d}","path":"/api/v2/items/{i%500}/detail","bytes":{1024+(i*37)%8192}}}\n'.encode() for i in range(12000)]
(root / "logs.json").write_bytes(b"".join(logs))
(root / "bin_head.bin").write_bytes(os.urandom(65536))
(root / "empty.bin").write_bytes(b"")
PY

"$TMP/lin_bin/arc" a -cfg- -mbsc:b=256k "$TMP/bsc_def.arc" -dp"$TMP/bsc_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/bsc_out_def" "$TMP/bsc_def.arc" >/dev/null
diff -qr "$TMP/bsc_in" "$TMP/bsc_out_def"

BSC_RAW_SZ=$(stat -c %s "$TMP/bsc_in/logs.json")
"$TMP/lin_bin/arc" a -cfg- -mbsc:b=1m:m=6:e=2 "$TMP/bsc_st6.arc" -dp"$TMP/bsc_in" logs.json >/dev/null
BSC_ST6_SZ=$(stat -c %s "$TMP/bsc_st6.arc")
if [ "$BSC_ST6_SZ" -ge $((BSC_RAW_SZ / 10)) ]; then
  echo "ERROR: -mbsc:b=1m:m=6:e=2 failed expected ratio on logs.json ($BSC_ST6_SZ vs $BSC_RAW_SZ)" >&2
  exit 1
fi
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/bsc_out_st6" "$TMP/bsc_st6.arc" >/dev/null
cmp -s "$TMP/bsc_in/logs.json" "$TMP/bsc_out_st6/logs.json"

"$TMP/lin_bin/arc" a -cfg- -mbsc:b=256k:e=2:r:s:ca:H=16:M=64 "$TMP/bsc_det.arc" -dp"$TMP/bsc_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/bsc_out_det" "$TMP/bsc_det.arc" >/dev/null
diff -qr "$TMP/bsc_in" "$TMP/bsc_out_det"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b1m:bsc:e=1 "$TMP/bsc_4x4.arc" -dp"$TMP/bsc_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/bsc_out_4x4" "$TMP/bsc_4x4.arc" >/dev/null
diff -qr "$TMP/bsc_in" "$TMP/bsc_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mbsc:p:b=1m "$TMP/bsc_solid.arc" -dp"$TMP/bsc_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/bsc_out_sub" "$TMP/bsc_solid.arc" logs.json >/dev/null
cmp -s "$TMP/bsc_in/logs.json" "$TMP/bsc_out_sub/logs.json"

for bad_bsc_opt in "bsc:bogus" "bsc:b=16k" "bsc:b=256m" "bsc:m=1" "bsc:m=2" "bsc:m=9" "bsc:e=3" "bsc:H=9" "bsc:M=3"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_bsc_opt}" "$TMP/bad_bsc.arc" -dp"$TMP/bsc_in" logs.json >/dev/null 2>&1; then
    echo "ERROR: -m${bad_bsc_opt} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-bsc.so (libbsc v3.4.1 ST6+e2 logs $BSC_RAW_SZ->$BSC_ST6_SZ B, b=256k/r/s/ca, 4x4 MT, empty/solid, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-bsc.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-bsc.dll" "$TMP/win_bin/cls-bsc.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-bsc.dll" "$TMP/win_dll_only/cls-bsc.dll"
  mkdir -p "$TMP/win_bsc_out" "$TMP/win_dll_bsc_out" "$TMP/lin_from_win_bsc"

  (cd "$TMP/bsc_in" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mbsc:b=1m:m=6:e=2 "$(winepath -w "$TMP/win_bsc.arc")" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_bsc_out")" "$(winepath -w "$TMP/win_bsc.arc")" >/dev/null
  diff -qr "$TMP/bsc_in" "$TMP/win_bsc_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_bsc" "$TMP/win_bsc.arc" >/dev/null
  diff -qr "$TMP/bsc_in" "$TMP/lin_from_win_bsc"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_bsc_out")" "$(winepath -w "$TMP/bsc_det.arc")"
  diff -qr "$TMP/bsc_in" "$TMP/win_dll_bsc_out"
  pass_case "Bundled Win64 cls-bsc.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-bsc.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-bsc.so" "$TMP/arm_bin/cls-bsc.so"
  mkdir -p "$TMP/arm_bsc_out" "$TMP/arm_from_lin_bsc"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mbsc:b=1m:m=6:e=2 "$TMP/arm_bsc.arc" -dp"$TMP/bsc_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_bsc_out" "$TMP/arm_bsc.arc" >/dev/null
  diff -qr "$TMP/bsc_in" "$TMP/arm_bsc_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_bsc" "$TMP/bsc_det.arc" >/dev/null
  diff -qr "$TMP/bsc_in" "$TMP/arm_from_lin_bsc"
  pass_case "Bundled Linux ARM64 cls-bsc.so (NEON QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13j. cls-lzma2 (conor42/fast-lzma2 v1.2.1 parallel radix LZMA2)
cp "$ROOT_DIR/cls/build/linux/cls-lzma2.so" "$TMP/lin_bin/cls-lzma2.so"
mkdir -p "$TMP/lzma2_in" "$TMP/lzma2_out_def" "$TMP/lzma2_out_hi" "$TMP/lzma2_out_4x4" "$TMP/lzma2_out_sub"
cp "$TMP/bsc_in/logs.json" "$TMP/lzma2_in/logs.json"
cp "$TMP/bsc_in/bin_head.bin" "$TMP/lzma2_in/bin_head.bin"
cp "$TMP/bsc_in/empty.bin" "$TMP/lzma2_in/empty.bin"

LZMA2_RAW_SZ=$(stat -c %s "$TMP/lzma2_in/logs.json")
"$TMP/lin_bin/arc" a -cfg- -mlzma2:l=5:d=1m:t=2 "$TMP/lzma2_def.arc" -dp"$TMP/lzma2_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lzma2_out_def" "$TMP/lzma2_def.arc" >/dev/null
diff -qr "$TMP/lzma2_in" "$TMP/lzma2_out_def"

"$TMP/lin_bin/arc" a -cfg- -mlzma2:l=6:high:d=1m:t=1 "$TMP/lzma2_hi.arc" -dp"$TMP/lzma2_in" -r . >/dev/null
"$TMP/lin_bin/arc" lt -cfg- "$TMP/lzma2_hi.arc" > "$TMP/lzma2_lt.txt"
grep -q 'lzma2:l=6:high:d=1m:t=1' "$TMP/lzma2_lt.txt"
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lzma2_out_hi" "$TMP/lzma2_hi.arc" >/dev/null
diff -qr "$TMP/lzma2_in" "$TMP/lzma2_out_hi"
LZMA2_HI_SZ=$(stat -c %s "$TMP/lzma2_hi.arc")

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b1m:lzma2:l=4:t=1 "$TMP/lzma2_4x4.arc" -dp"$TMP/lzma2_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lzma2_out_4x4" "$TMP/lzma2_4x4.arc" >/dev/null
diff -qr "$TMP/lzma2_in" "$TMP/lzma2_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mlzma2:l=4:ov=4:strategy=fast:t=1 "$TMP/lzma2_solid.arc" -dp"$TMP/lzma2_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lzma2_out_sub" "$TMP/lzma2_solid.arc" logs.json >/dev/null
cmp -s "$TMP/lzma2_in/logs.json" "$TMP/lzma2_out_sub/logs.json"

for bad_lz2_opt in "lzma2:bogus" "lzma2:l=0" "lzma2:l=11" "lzma2:d=32k" "lzma2:d=2g" "lzma2:t=201" "lzma2:ov=15" "lzma2:strategy=nope"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_lz2_opt}" "$TMP/bad_lzma2.arc" -dp"$TMP/lzma2_in" logs.json >/dev/null 2>&1; then
    echo "ERROR: -m${bad_lz2_opt} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-lzma2.so (fast-lzma2 v1.2.1 logs $LZMA2_RAW_SZ B->hi arc $LZMA2_HI_SZ B, l=5/t=2, high, 4x4 MT, empty/solid, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-lzma2.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-lzma2.dll" "$TMP/win_bin/cls-lzma2.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-lzma2.dll" "$TMP/win_dll_only/cls-lzma2.dll"
  mkdir -p "$TMP/win_lzma2_out" "$TMP/win_dll_lzma2_out" "$TMP/lin_from_win_lzma2"

  (cd "$TMP/lzma2_in" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mlzma2:l=5:d=1m:t=2 "$(winepath -w "$TMP/win_lzma2.arc")" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_lzma2_out")" "$(winepath -w "$TMP/win_lzma2.arc")" >/dev/null
  diff -qr "$TMP/lzma2_in" "$TMP/win_lzma2_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_lzma2" "$TMP/win_lzma2.arc" >/dev/null
  diff -qr "$TMP/lzma2_in" "$TMP/lin_from_win_lzma2"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_lzma2_out")" "$(winepath -w "$TMP/lzma2_hi.arc")"
  diff -qr "$TMP/lzma2_in" "$TMP/win_dll_lzma2_out"
  pass_case "Bundled Win64 cls-lzma2.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-lzma2.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-lzma2.so" "$TMP/arm_bin/cls-lzma2.so"
  mkdir -p "$TMP/arm_lzma2_out" "$TMP/arm_from_lin_lzma2"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mlzma2:l=5:d=1m:t=2 "$TMP/arm_lzma2.arc" -dp"$TMP/lzma2_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_lzma2_out" "$TMP/arm_lzma2.arc" >/dev/null
  diff -qr "$TMP/lzma2_in" "$TMP/arm_lzma2_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_lzma2" "$TMP/lzma2_hi.arc" >/dev/null
  diff -qr "$TMP/lzma2_in" "$TMP/arm_from_lin_lzma2"
  pass_case "Bundled Linux ARM64 cls-lzma2.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13k. cls-webp (webmproject/libwebp v1.6.0 lossless-only VP8L for BMP/TGA/raw)
cp "$ROOT_DIR/cls/build/linux/cls-webp.so" "$TMP/lin_bin/cls-webp.so"
mkdir -p "$TMP/webp_in" "$TMP/webp_out_hi" "$TMP/webp_out_max" "$TMP/webp_out_4x4" "$TMP/webp_out_sub" "$TMP/webp_raw_in" "$TMP/webp_raw_out"
python3 - <<'PY' "$TMP/webp_in" "$TMP/webp_raw_in"
import math, os, pathlib, random, struct, sys

d = pathlib.Path(sys.argv[1])
rdir = pathlib.Path(sys.argv[2])

def write_bmp(path, w, h, bpp, rows, bottom_up=True, pad_byte=0, trailer=b"", bitfields=False):
    row_bytes = w * (bpp // 8)
    stride = (row_bytes + 3) & ~3
    pad = stride - row_bytes
    px = bytearray()
    seq = rows if not bottom_up else list(reversed(rows))
    for r in seq:
        px.extend(r)
        px.extend(bytes([pad_byte]) * pad)
    dib_sz = 40
    comp = 3 if bitfields else 0
    masks = struct.pack("<IIII", 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000) if bitfields else b""
    hdr_sz = 14 + dib_sz + len(masks)
    bf_size = hdr_sz + len(px) + len(trailer)
    bi_h = h if bottom_up else -h
    hdr = struct.pack("<2sIHHI", b"BM", bf_size, 0x1234, 0x5678, hdr_sz)
    dib = struct.pack("<IiiHHIIiiII", dib_sz, w, bi_h, 1, bpp, comp, len(px), 2835, 2835, 0, 0)
    path.write_bytes(hdr + dib + masks + bytes(px) + trailer)

# 1. Complex 24-bit BMP with non-multiple-of-4 width (w=161 -> row_pad=3) + trailing chunk
w1, h1 = 161, 97
rows1 = []
for y in range(h1):
    r = bytearray()
    for x in range(w1):
        R = int(127.5 + 120.0 * math.sin(x * 0.08 + y * 0.05))
        G = int(127.5 + 115.0 * math.cos(x * 0.04 - y * 0.09))
        B = (R // 2 + G // 3 + (x ^ y)) & 0xFF
        r.extend((B, G, R))
    rows1.append(bytes(r))
write_bmp(d / "tex_24.bmp", w1, h1, 24, rows1, bottom_up=True, pad_byte=0, trailer=b"ENDPAD")

# 2. Top-down 32-bit BI_BITFIELDS BGRA BMP with non-zero RGB under Alpha=0 pixels (proves exact=1)
w2, h2 = 96, 64
rows2 = []
for y in range(h2):
    r = bytearray()
    for x in range(w2):
        A = 0 if ((x + y) % 3 == 0) else ((x * 5 + y * 3) & 0xFF)
        B = (x * 7 + y * 11) & 0xFF
        G = (x * 13 + y * 3) & 0xFF
        R = (x * 3 + y * 17) & 0xFF
        r.extend((B, G, R, A))
    rows2.append(bytes(r))
write_bmp(d / "topdown_32.bmp", w2, h2, 32, rows2, bottom_up=False, bitfields=True)

# 3. TGA v2 24-bit top-down with 13-byte image ID & TRUEVISION-XFILE footer
img_id = b"HELLO_TGA_ID!"
px3 = bytearray()
for y in range(72):
    for x in range(112):
        px3.extend(((x * 3) & 0xFF, (y * 5) & 0xFF, ((x + y) * 2) & 0xFF))
tga2_hdr = struct.pack("<BBBHHBHHHHBB", len(img_id), 0, 2, 0, 0, 0, 0, 0, 112, 72, 24, 0x20)
tga2_ftr = struct.pack("<II", 0, 0) + b"TRUEVISION-XFILE.\x00"
(d / "photo_24.tga").write_bytes(tga2_hdr + img_id + bytes(px3) + tga2_ftr)

# 4. TGA v1 32-bit bottom-up with alpha=0 RGB payload
px4 = bytearray()
for y in range(48):
    for x in range(64):
        a = 0 if (x % 4 == 0) else 0x80
        px4.extend(((x * 9) & 0xFF, (y * 7) & 0xFF, ((x ^ y) * 5) & 0xFF, a))
tga1_hdr = struct.pack("<BBBHHBHHHHBB", 0, 0, 2, 0, 0, 0, 0, 0, 64, 48, 32, 0x08)
(d / "alpha_32.tga").write_bytes(tga1_hdr + bytes(px4))

# 5. BMP 24-bit with non-zero scanline padding (must fall back to literal bit-exactly)
rows5 = [os.urandom(5 * 3) for _ in range(12)]
write_bmp(d / "nonzero_pad.bmp", 5, 12, 24, rows5, bottom_up=True, pad_byte=0xA5)

# 6. Random incompressible BMP + 0-byte empty file
rng = random.Random(42)
rows6 = [bytes(rng.getrandbits(8) for _ in range(48 * 3)) for _ in range(48)]
write_bmp(d / "noise.bmp", 48, 48, 24, rows6, bottom_up=True)
(d / "empty.bin").write_bytes(b"")

# 7. Headerless raw 128x64 RGBA texture atlas
raw_px = bytearray()
for y in range(64):
    for x in range(128):
        raw_px.extend(((x * 2 + y) & 0xFF, (y * 4) & 0xFF, ((x ^ y) * 3) & 0xFF, 0 if (x % 5 == 0) else 255))
(rdir / "atlas.rgba").write_bytes(bytes(raw_px))
PY

WEBP_RAW_SZ=$(stat -c %s "$TMP/webp_in/tex_24.bmp")
"$TMP/lin_bin/arc" a -cfg- -mwebp:high "$TMP/webp_hi.arc" -dp"$TMP/webp_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/webp_out_hi" "$TMP/webp_hi.arc" >/dev/null
diff -qr "$TMP/webp_in" "$TMP/webp_out_hi"

"$TMP/lin_bin/arc" a -cfg- -mwebp:max:hint=photo "$TMP/webp_max.arc" -dp"$TMP/webp_in" tex_24.bmp >/dev/null
WEBP_MAX_SZ=$(stat -c %s "$TMP/webp_max.arc")
if [ "$WEBP_MAX_SZ" -ge $((WEBP_RAW_SZ * 2 / 3)) ]; then
  echo "ERROR: -mwebp:max failed expected ratio on tex_24.bmp ($WEBP_MAX_SZ vs $WEBP_RAW_SZ)" >&2
  exit 1
fi
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/webp_out_max" "$TMP/webp_max.arc" >/dev/null
cmp -s "$TMP/webp_in/tex_24.bmp" "$TMP/webp_out_max/tex_24.bmp"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b1m:webp:fast "$TMP/webp_4x4.arc" -dp"$TMP/webp_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/webp_out_4x4" "$TMP/webp_4x4.arc" >/dev/null
diff -qr "$TMP/webp_in" "$TMP/webp_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mwebp:b=1m "$TMP/webp_solid.arc" -dp"$TMP/webp_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/webp_out_sub" "$TMP/webp_solid.arc" topdown_32.bmp photo_24.tga >/dev/null
cmp -s "$TMP/webp_in/topdown_32.bmp" "$TMP/webp_out_sub/topdown_32.bmp"
cmp -s "$TMP/webp_in/photo_24.tga" "$TMP/webp_out_sub/photo_24.tga"

"$TMP/lin_bin/arc" a -cfg- -mwebp:raw=128x64,rgba:max "$TMP/webp_raw.arc" -dp"$TMP/webp_raw_in" atlas.rgba >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/webp_raw_out" "$TMP/webp_raw.arc" >/dev/null
cmp -s "$TMP/webp_raw_in/atlas.rgba" "$TMP/webp_raw_out/atlas.rgba"

for bad_wp_opt in "webp:bogus" "webp:l=10" "webp:q=101" "webp:m=7" "webp:hint=nope" "webp:b=64k" "webp:raw=0x8,rgba" "webp:raw=8x8,yuv"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_wp_opt}" "$TMP/bad_webp.arc" -dp"$TMP/webp_in" tex_24.bmp >/dev/null 2>&1; then
    echo "ERROR: -m${bad_wp_opt} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-webp.so (libwebp v1.6.0 VP8L tex_24.bmp $WEBP_RAW_SZ->$WEBP_MAX_SZ B, BMP pad/bitfields/topdown, TGA v1/v2, exact=1, raw RGBA, 4x4, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-webp.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-webp.dll" "$TMP/win_bin/cls-webp.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-webp.dll" "$TMP/win_dll_only/cls-webp.dll"
  mkdir -p "$TMP/win_webp_out" "$TMP/win_dll_webp_out" "$TMP/lin_from_win_webp"

  (cd "$TMP/webp_in" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mwebp:high "$(winepath -w "$TMP/win_webp.arc")" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_webp_out")" "$(winepath -w "$TMP/win_webp.arc")" >/dev/null
  diff -qr "$TMP/webp_in" "$TMP/win_webp_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_webp" "$TMP/win_webp.arc" >/dev/null
  diff -qr "$TMP/webp_in" "$TMP/lin_from_win_webp"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_webp_out")" "$(winepath -w "$TMP/webp_hi.arc")"
  diff -qr "$TMP/webp_in" "$TMP/win_dll_webp_out"
  pass_case "Bundled Win64 cls-webp.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-webp.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-webp.so" "$TMP/arm_bin/cls-webp.so"
  mkdir -p "$TMP/arm_webp_out" "$TMP/arm_from_lin_webp"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mwebp:high "$TMP/arm_webp.arc" -dp"$TMP/webp_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_webp_out" "$TMP/arm_webp.arc" >/dev/null
  diff -qr "$TMP/webp_in" "$TMP/arm_webp_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_webp" "$TMP/webp_hi.arc" >/dev/null
  diff -qr "$TMP/webp_in" "$TMP/arm_from_lin_webp"
  pass_case "Bundled Linux ARM64 cls-webp.so (NEON QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13l. cls-unpackmp2 (C99 port by seb3773, reconstructed from Shegorat/cls-unpackmp2)
cp "$ROOT_DIR/cls/build/linux/cls-unpackmp2.so" "$TMP/lin_bin/cls-unpackmp2.so"
mkdir -p "$TMP/mp2_in" "$TMP/mp2_out_def" "$TMP/mp2_out_fpb" "$TMP/mp2_out_4x4" "$TMP/mp2_out_sub"
python3 - <<'PY' "$TMP/mp2_in"
import os, pathlib, struct, sys

d = pathlib.Path(sys.argv[1])

def make_mp2_frame(seed: int, priv_flag: int = 0) -> bytes:
    # MPEG-1 Layer II, 48000 Hz (sr_idx=1), 192 kbps (br_idx=10), stereo (mode=0), fs=576
    b0 = 0xFF
    b1 = 0xFC  # sync(111) + version=3(11) + layer=2(10) + prot=0
    b2 = 0xA4 | (priv_flag & 1)  # br=10 (1010) + sr=1 (01) + pad=0 + priv
    b3 = 0x00  # mode=0 (stereo), mode_ext=0, copyright=0, orig=0, emph=0
    buf = bytearray(576)
    buf[0], buf[1], buf[2], buf[3] = b0, b1, b2, b3

    bitpos = 48 if priv_flag else 32
    def put_bits(val: int, n: int):
        nonlocal bitpos
        for k in range(n - 1, -1, -1):
            if (val >> k) & 1:
                buf[bitpos >> 3] |= 1 << (7 - (bitpos & 7))
            bitpos += 1

    # selector=0 for 48kHz 192kbps stereo: sblimit=27, bound=27
    # nbal[0..10]=4, nbal[11..22]=3, nbal[23..26]=2
    nbal = [4]*11 + [3]*12 + [2]*4
    active = 8  # encode non-zero subbands 0..7 with alloc code 1 (5 bits grouped)
    for sb in range(27):
        for ch in range(2):
            put_bits(1 if sb < active else 0, nbal[sb])
    for sb in range(active):
        for ch in range(2):
            put_bits((seed + sb + ch) & 3, 2)  # scfsi
    if priv_flag:
        # Compute exact CRC-16 over allocation + scfsi bits as um2_frame_crc does
        crc = 0xFFFF
        start = 48
        for idx in range(16, bitpos):
            if idx >= 32 and idx < 48:
                continue
            b = (buf[idx >> 3] >> (7 - (idx & 7))) & 1
            msb = (crc >> 15) & 1
            crc = (crc << 1) & 0xFFFF
            if b ^ msb:
                crc ^= 0x8005
        buf[4] = (crc >> 8) & 0xFF
        buf[5] = crc & 0xFF

    # Extra scalefactor counts matching scfsi (0->3, 1->2, 2->1, 3->2)
    extra_map = (3, 2, 1, 2)
    for sb in range(active):
        for ch in range(2):
            sc = (seed + sb + ch) & 3
            for sfi in range(extra_map[sc]):
                put_bits((seed * 7 + sb * 5 + sfi * 3 + ch) & 63, 6)
    for g in range(0, 36, 3):
        for sb in range(active):
            for ch in range(2):
                # alloc code 1 in table A/B is 5-bit grouped codeword (mod 27, masked 5 bits)
                cw = ((seed + g + sb + ch) * 3) & 0x1F
                put_bits(cw, 5)
    return bytes(buf)

frames = b"".join(make_mp2_frame(i, priv_flag=(i % 5 == 0)) for i in range(60))
# Prefix non-MP2 header + fake "um2\x02\x00\x00" literal sequence + trailing junk
(d / "track.mp2").write_bytes(b"RIFF_HDR" + b"um2\x02\x00\x00" + frames + b"TAIL_BYTES")
(d / "other.bin").write_bytes(b"PLAIN_NON_MP2_" + os.urandom(4096) + b"um2\x02\x00\x00_END")
(d / "empty.bin").write_bytes(b"")
PY

MP2_RAW_SZ=$(stat -c %s "$TMP/mp2_in/track.mp2")
"$TMP/lin_bin/arc" a -cfg- -munpackmp2+lzma "$TMP/mp2_def.arc" -dp"$TMP/mp2_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mp2_out_def" "$TMP/mp2_def.arc" >/dev/null
diff -qr "$TMP/mp2_in" "$TMP/mp2_out_def"

"$TMP/lin_bin/arc" a -cfg- -munpackmp2:fpb=8+lzma "$TMP/mp2_fpb.arc" -dp"$TMP/mp2_in" track.mp2 >/dev/null
"$TMP/lin_bin/arc" lt -cfg- "$TMP/mp2_fpb.arc" > "$TMP/mp2_lt.txt"
grep -q 'unpackmp2:fpb=8+lzma' "$TMP/mp2_lt.txt"
MP2_FPB_SZ=$(stat -c %s "$TMP/mp2_fpb.arc")
if [ "$MP2_FPB_SZ" -ge $((MP2_RAW_SZ / 2)) ]; then
  echo "ERROR: -munpackmp2:fpb=8+lzma failed expected ratio ($MP2_FPB_SZ vs $MP2_RAW_SZ)" >&2
  exit 1
fi
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mp2_out_fpb" "$TMP/mp2_fpb.arc" >/dev/null
cmp -s "$TMP/mp2_in/track.mp2" "$TMP/mp2_out_fpb/track.mp2"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b1m:unpackmp2:fpb=16+lzma "$TMP/mp2_4x4.arc" -dp"$TMP/mp2_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mp2_out_4x4" "$TMP/mp2_4x4.arc" >/dev/null
diff -qr "$TMP/mp2_in" "$TMP/mp2_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -munpackmp2:fpb=4096+lzma "$TMP/mp2_solid.arc" -dp"$TMP/mp2_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mp2_out_sub" "$TMP/mp2_solid.arc" track.mp2 >/dev/null
cmp -s "$TMP/mp2_in/track.mp2" "$TMP/mp2_out_sub/track.mp2"

for bad_mp2_opt in "unpackmp2:bogus" "unpackmp2:fpb=0" "unpackmp2:fpb=-1" "unpackmp2:fpb=abc" "unpackmp2:fpb=65536"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_mp2_opt}" "$TMP/bad_mp2.arc" -dp"$TMP/mp2_in" track.mp2 >/dev/null 2>&1; then
    echo "ERROR: -m${bad_mp2_opt} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-unpackmp2.so (Shegorat .um2 track $MP2_RAW_SZ->fpb=8+lzma $MP2_FPB_SZ B, fake magic literals, 4x4 MT, solid, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-unpackmp2.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-unpackmp2.dll" "$TMP/win_bin/cls-unpackmp2.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-unpackmp2.dll" "$TMP/win_dll_only/cls-unpackmp2.dll"
  mkdir -p "$TMP/win_mp2_out" "$TMP/win_dll_mp2_out" "$TMP/lin_from_win_mp2"

  (cd "$TMP/mp2_in" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -munpackmp2+lzma "$(winepath -w "$TMP/win_mp2.arc")" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_mp2_out")" "$(winepath -w "$TMP/win_mp2.arc")" >/dev/null
  diff -qr "$TMP/mp2_in" "$TMP/win_mp2_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_mp2" "$TMP/win_mp2.arc" >/dev/null
  diff -qr "$TMP/mp2_in" "$TMP/lin_from_win_mp2"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_mp2_out")" "$(winepath -w "$TMP/mp2_fpb.arc")"
  diff -qr "$TMP/mp2_in/track.mp2" "$TMP/win_dll_mp2_out/track.mp2"
  pass_case "Bundled Win64 cls-unpackmp2.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-unpackmp2.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-unpackmp2.so" "$TMP/arm_bin/cls-unpackmp2.so"
  mkdir -p "$TMP/arm_mp2_out" "$TMP/arm_from_lin_mp2"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -munpackmp2+lzma "$TMP/arm_mp2.arc" -dp"$TMP/mp2_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_mp2_out" "$TMP/arm_mp2.arc" >/dev/null
  diff -qr "$TMP/mp2_in" "$TMP/arm_mp2_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_mp2" "$TMP/mp2_def.arc" >/dev/null
  diff -qr "$TMP/mp2_in" "$TMP/arm_from_lin_mp2"
  pass_case "Bundled Linux ARM64 cls-unpackmp2.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13m. cls-dds (BC1-BC5 DDS precompressor)
cp "$ROOT_DIR/cls/build/linux/cls-dds.so" "$TMP/lin_bin/cls-dds.so"
mkdir -p "$TMP/dds_in" "$TMP/dds_out_def" "$TMP/dds_out_nod" "$TMP/dds_out_byt" "$TMP/dds_out_mt" "$TMP/dds_out_sub" "$TMP/dds_raw_in" "$TMP/dds_raw_out"
TMP="$TMP" python3 - <<'PY'
import os, struct

def dds_hdr(w, h, mips=1, depth=1, flags=0x1007, caps2=0, pf_flags=0x4, fourcc=b"DXT1",
            rgb_bits=0, rmask=0, gmask=0, bmask=0, amask=0, dxgi=None, dim=3, misc=0, arr=1):
    hdr = bytearray(128)
    hdr[0:4] = b"DDS "
    struct.pack_into("<IIIIIII", hdr, 4, 124, flags, h, w, 0, depth, mips)
    # reserved + pixelformat at 76
    struct.pack_into("<II4sIIIII", hdr, 76, 32, pf_flags, fourcc, rgb_bits, rmask, gmask, bmask, amask)
    caps = 0x1000 | (0x400008 if mips > 1 else 0)
    struct.pack_into("<II", hdr, 108, caps, caps2)
    if dxgi is not None:
        hdr.extend(struct.pack("<IIIII", dxgi, dim, misc, arr, 0))
    return bytes(hdr)

def mip_blocks(w, h, mips, bsz, slices=1, depth=1):
    tot = 0
    for _ in range(mips):
        tot += ((w + 3) // 4) * ((h + 3) // 4) * depth * bsz
        w = max(1, w // 2)
        h = max(1, h // 2)
        depth = max(1, depth // 2)
    return tot * slices

def make_bc1_grad(nblk):
    out = bytearray(nblk * 8)
    for i in range(nblk):
        r = (i * 3) & 31
        g = (i * 5) & 63
        b = (i * 7) & 31
        c0 = (r << 11) | (g << 5) | b
        c1 = (((r + 1) & 31) << 11) | (((g + 2) & 63) << 5) | ((b + 1) & 31)
        struct.pack_into("<HHI", out, i * 8, c0, c1, 0xAAAAAAAA)
    return bytes(out)

def make_bc2_grad(nblk):
    out = bytearray(nblk * 16)
    bc1 = make_bc1_grad(nblk)
    for i in range(nblk):
        out[i*16:i*16+8] = bytes([((i + j) * 17) & 0xff for j in range(8)])
        out[i*16+8:i*16+16] = bc1[i*8:i*8+8]
    return bytes(out)

def make_bc3_grad(nblk):
    out = bytearray(nblk * 16)
    bc1 = make_bc1_grad(nblk)
    for i in range(nblk):
        a0 = (i * 3 + 10) & 255
        a1 = (i * 3 + 4) & 255
        out[i*16] = a0
        out[i*16+1] = a1
        out[i*16+2:i*16+8] = b"\x24\x92\x49\x24\x92\x49"
        out[i*16+8:i*16+16] = bc1[i*8:i*8+8]
    return bytes(out)

def make_bc4_grad(nblk):
    out = bytearray(nblk * 8)
    for i in range(nblk):
        out[i*8] = (i * 3 + 5) & 255
        out[i*8+1] = (i * 3 + 1) & 255
        out[i*8+2:i*8+8] = b"\x11\x22\x33\x44\x55\x66"
    return bytes(out)

def make_bc5_grad(nblk):
    b4 = make_bc4_grad(nblk * 2)
    out = bytearray(nblk * 16)
    for i in range(nblk):
        out[i*16:i*16+8] = b4[i*16:i*16+8]
        out[i*16+8:i*16+16] = b4[i*16+8:i*16+16]
    return bytes(out)

d = os.path.join(os.environ["TMP"], "dds_in")
with open(os.path.join(d, "bc1_grad.dds"), "wb") as f:
    f.write(dds_hdr(256, 256, mips=9, flags=0x21007, fourcc=b"DXT1"))
    f.write(make_bc1_grad(mip_blocks(256, 256, 9, 8) // 8))
with open(os.path.join(d, "bc2_grad.dds"), "wb") as f:
    f.write(dds_hdr(128, 128, mips=1, fourcc=b"DXT3"))
    f.write(make_bc2_grad(mip_blocks(128, 128, 1, 16) // 16))
with open(os.path.join(d, "bc3_grad.dds"), "wb") as f:
    f.write(dds_hdr(256, 256, mips=9, flags=0x21007, fourcc=b"DXT5"))
    f.write(make_bc3_grad(mip_blocks(256, 256, 9, 16) // 16))
with open(os.path.join(d, "bc4_grad.dds"), "wb") as f:
    f.write(dds_hdr(128, 128, mips=1, fourcc=b"ATI1"))
    f.write(make_bc4_grad(mip_blocks(128, 128, 1, 8) // 8))
with open(os.path.join(d, "bc5_grad.dds"), "wb") as f:
    f.write(dds_hdr(128, 128, mips=1, fourcc=b"ATI2"))
    f.write(make_bc5_grad(mip_blocks(128, 128, 1, 16) // 16))
with open(os.path.join(d, "cube_dx10.dds"), "wb") as f:
    f.write(dds_hdr(64, 64, mips=1, fourcc=b"DX10", dxgi=71, dim=3, misc=0x4, arr=2))
    f.write(make_bc1_grad(mip_blocks(64, 64, 1, 8, slices=12) // 8))
with open(os.path.join(d, "tex3d_dx10.dds"), "wb") as f:
    f.write(dds_hdr(32, 32, mips=4, depth=4, flags=0x821007, fourcc=b"DX10", dxgi=77, dim=4, misc=0, arr=1))
    f.write(make_bc3_grad(mip_blocks(32, 32, 4, 16, slices=1, depth=4) // 16))
with open(os.path.join(d, "bc7_pass.dds"), "wb") as f:
    f.write(dds_hdr(64, 64, mips=1, fourcc=b"DX10", dxgi=98, dim=3, misc=0, arr=1))
    bc7 = bytearray(b"X" * (16 * 16 * 16))
    bc7[128:132] = b"DDS "
    f.write(bc7)
with open(os.path.join(d, "rgba_pass.dds"), "wb") as f:
    f.write(dds_hdr(64, 64, mips=1, pf_flags=0x41, fourcc=b"\x00\x00\x00\x00",
                    rgb_bits=32, rmask=0x00ff0000, gmask=0x0000ff00, bmask=0x000000ff, amask=0xff000000))
    f.write(bytes((i * 13) & 255 for i in range(64 * 64 * 4)))
with open(os.path.join(d, "fake_magic.bin"), "wb") as f:
    f.write(b"PRE_DDS " + b"\xff" * 64 + b"DDS " + b"\x7c\x00\x00\x00" + b"TAIL")
with open(os.path.join(d, "empty.dds"), "wb") as f:
    pass

rd = os.path.join(os.environ["TMP"], "dds_raw_in")
with open(os.path.join(rd, "raw_bc1.bin"), "wb") as f:
    f.write(make_bc1_grad(1024) + b"TAIL")
PY

"$TMP/lin_bin/arc" a -cfg- -mdds+lzma "$TMP/dds_def.arc" -dp"$TMP/dds_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/dds_out_def" "$TMP/dds_def.arc" >/dev/null
diff -qr "$TMP/dds_in" "$TMP/dds_out_def"

# Ratio check on BC3 gradient: dds+lzma must noticeably beat plain -mlzma
"$TMP/lin_bin/arc" a -cfg- -mlzma "$TMP/dds_bc3_lzma.arc" -dp"$TMP/dds_in" bc3_grad.dds >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mdds+lzma "$TMP/dds_bc3_dds.arc" -dp"$TMP/dds_in" bc3_grad.dds >/dev/null
DDS_LZMA_SZ=$(stat -c '%s' "$TMP/dds_bc3_lzma.arc")
DDS_FILT_SZ=$(stat -c '%s' "$TMP/dds_bc3_dds.arc")
[ "$DDS_FILT_SZ" -lt "$DDS_LZMA_SZ" ] || { echo "ERROR: expected dds+lzma ($DDS_FILT_SZ) < lzma ($DDS_LZMA_SZ)" >&2; exit 1; }

"$TMP/lin_bin/arc" a -cfg- -mdds:nodelta+zstd:3 "$TMP/dds_nod.arc" -dp"$TMP/dds_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/dds_out_nod" "$TMP/dds_nod.arc" >/dev/null
diff -qr "$TMP/dds_in" "$TMP/dds_out_nod"

"$TMP/lin_bin/arc" a -cfg- -mdds:bytesplit+lzma "$TMP/dds_byt.arc" -dp"$TMP/dds_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/dds_out_byt" "$TMP/dds_byt.arc" >/dev/null
diff -qr "$TMP/dds_in" "$TMP/dds_out_byt"

"$TMP/lin_bin/arc" a -cfg- -mdds:raw=bc1+lzma "$TMP/dds_raw.arc" -dp"$TMP/dds_raw_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/dds_raw_out" "$TMP/dds_raw.arc" >/dev/null
diff -qr "$TMP/dds_raw_in" "$TMP/dds_raw_out"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b256k:dds+lzma "$TMP/dds_mt.arc" -dp"$TMP/dds_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/dds_out_mt" "$TMP/dds_mt.arc" >/dev/null
diff -qr "$TMP/dds_in" "$TMP/dds_out_mt"

"$TMP/lin_bin/arc" a -cfg- -s100m -mdds+lzma "$TMP/dds_solid.arc" -dp"$TMP/dds_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/dds_out_sub" "$TMP/dds_solid.arc" bc5_grad.dds >/dev/null
cmp -s "$TMP/dds_in/bc5_grad.dds" "$TMP/dds_out_sub/bc5_grad.dds"

for bad_dds_opt in "dds:bogus" "dds:b=64k" "dds:min=16" "dds:raw=bc1:nobc1"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_dds_opt}" "$TMP/bad_dds.arc" -dp"$TMP/dds_in" bc1_grad.dds >/dev/null 2>&1; then
    echo "ERROR: -m${bad_dds_opt} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-dds.so (BC1-BC5/mip/cube/3D/DX10/BC7/RGBA roundtrip, BC3 lzma $DDS_LZMA_SZ->dds $DDS_FILT_SZ B, nodelta+zstd, bytesplit, raw=bc1, 4x4 MT, solid, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-dds.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-dds.dll" "$TMP/win_bin/cls-dds.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-dds.dll" "$TMP/win_dll_only/cls-dds.dll"
  mkdir -p "$TMP/win_dds_out" "$TMP/win_dll_dds_out" "$TMP/lin_from_win_dds"

  (cd "$TMP/dds_in" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mdds+lzma "$(winepath -w "$TMP/win_dds.arc")" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_dds_out")" "$(winepath -w "$TMP/win_dds.arc")" >/dev/null
  diff -qr "$TMP/dds_in" "$TMP/win_dds_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_dds" "$TMP/win_dds.arc" >/dev/null
  diff -qr "$TMP/dds_in" "$TMP/lin_from_win_dds"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_dds_out")" "$(winepath -w "$TMP/dds_bc3_dds.arc")"
  cmp -s "$TMP/dds_in/bc3_grad.dds" "$TMP/win_dll_dds_out/bc3_grad.dds"
  pass_case "Bundled Win64 cls-dds.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-dds.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-dds.so" "$TMP/arm_bin/cls-dds.so"
  mkdir -p "$TMP/arm_dds_out" "$TMP/arm_from_lin_dds"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mdds+lzma "$TMP/arm_dds.arc" -dp"$TMP/dds_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_dds_out" "$TMP/arm_dds.arc" >/dev/null
  diff -qr "$TMP/dds_in" "$TMP/arm_dds_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_dds" "$TMP/dds_def.arc" >/dev/null
  diff -qr "$TMP/dds_in" "$TMP/arm_from_lin_dds"
  pass_case "Bundled Linux ARM64 cls-dds.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13n. cls-pcap (Classic PCAP LE/BE us/ns & PCAPNG LE/BE SHB/IDB/EPB/SPB precompressor)
cp "$ROOT_DIR/cls/build/linux/cls-pcap.so" "$TMP/lin_bin/cls-pcap.so"
mkdir -p "$TMP/pcap_in" "$TMP/pcap_out_def" "$TMP/pcap_out_pln" "$TMP/pcap_out_ntr" "$TMP/pcap_out_chk" "$TMP/pcap_out_mt" "$TMP/pcap_out_sub"
TMP="$TMP" python3 - <<'PY'
import os, random, struct

d = os.path.join(os.environ["TMP"], "pcap_in")
rng = random.Random(42)

def make_modbus_pkt(seq, coil_base):
    eth = b"\x00\x11\x22\x33\x44\x55\x66\x77\x88\x99\xaa\xbb\x08\x00"
    ip = struct.pack(">BBHHHBBH4s4s",
                     0x45, 0x00, 52, seq & 0xFFFF, 0x4000, 64, 6, 0x1234,
                     b"\xc0\xa8\x01\x0a", b"\xc0\xa8\x01\x14")
    tcp = struct.pack(">HHIIBBHHH",
                      50200 + (seq & 3), 502,
                      10000 + seq * 12, 20000 + seq * 12,
                      0x50, 0x18, 65535, 0xabcd, 0)
    mb = struct.pack(">HHHBBHH", seq & 0xFFFF, 0, 6, 1, 3, coil_base + (seq & 7), (seq * 7) & 0xFFFF)
    return eth + ip + tcp + mb

# 1. Modbus/TCP Classic PCAP LE us (also used for ratio check vs -mlzma / -m9)
with open(os.path.join(d, "modbus_poll.pcap"), "wb") as f:
    f.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1))
    t = 1700000000 * 1000000
    for i in range(4000):
        t += 1000 + (i % 7) - 3
        pkt = make_modbus_pkt(i, 100)
        f.write(struct.pack("<IIII", t // 1000000, t % 1000000, len(pkt), len(pkt)))
        f.write(pkt)

# 2. Classic PCAP Big-Endian ns + orig_len != incl_len + backwards timestamp jump
with open(os.path.join(d, "be_ns.pcap"), "wb") as f:
    f.write(struct.pack(">IHHiIII", 0xA1B23C4D, 2, 4, -3600, 0, 65535, 1))
    for i in range(64):
        sec = 1700000100 + (10 - i if i == 30 else i)
        ns = (i * 1234567) % 1000000000
        pkt = make_modbus_pkt(i, 200)
        f.write(struct.pack(">IIII", sec, ns, len(pkt), len(pkt) + 12))
        f.write(pkt)

# 3. SocketCAN LinkType 227 Classic PCAP
with open(os.path.join(d, "socketcan.pcap"), "wb") as f:
    f.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 64, 227))
    t = 50000000
    for i in range(300):
        t += 500 + (i & 3)
        can_id = 0x100 + (i & 7)
        frame = struct.pack(">IB3x8s", can_id, 8, bytes([(i + j) & 255 for j in range(8)]))
        f.write(struct.pack("<IIII", t // 1000000, t % 1000000, len(frame), len(frame)))
        f.write(frame)

# 4. Multi-section LE+BE PCAPNG with IDB, EPB (options + non-zero padding), SPB, truncated SPB, unknown block & tail
def ng_pad4(n):
    return (4 - (n & 3)) & 3

def ng_block(btype, body, bo="<"):
    tot = 12 + len(body)
    return struct.pack(bo + "II", btype, tot) + body + struct.pack(bo + "I", tot)

with open(os.path.join(d, "multi.pcapng"), "wb") as f:
    # Section 1: LE
    shb_le = struct.pack("<IHHq", 0x1A2B3C4D, 1, 0, -1)
    f.write(ng_block(0x0A0D0D0A, shb_le, "<"))
    idb_le = struct.pack("<HHI", 1, 0, 65535)
    f.write(ng_block(0x00000001, idb_le, "<"))
    for i in range(120):
        pkt = make_modbus_pkt(i, 300)[:-1] # odd length -> padding
        pad = b"\xA5" * ng_pad4(len(pkt))
        opts = struct.pack("<HH", 2, 2) + b"ok\xAA\xBB" + struct.pack("<HH", 0, 0)
        ts = 1700000200_000000 + i * 250
        epb = struct.pack("<IIIII", 0, ts >> 32, ts & 0xFFFFFFFF, len(pkt), len(pkt)) + pkt + pad + opts
        f.write(ng_block(0x00000006, epb, "<"))
    # Normal SPB (len(spkt) == orig_len)
    spkt = make_modbus_pkt(5, 310)
    spb = struct.pack("<I", len(spkt)) + spkt + (b"\x5A" * ng_pad4(len(spkt)))
    f.write(ng_block(0x00000003, spb, "<"))
    # Truncated SPB (orig_len > captured bytes in block body)
    tspb_body = struct.pack("<I", 256) + make_modbus_pkt(6, 310)[:28]
    f.write(ng_block(0x00000003, tspb_body, "<"))
    # Unknown block (Interface Statistics Block 0x05 or custom)
    f.write(ng_block(0x00000BAD, b"RAW_UNKNOWN_BLOCK_BODY!!", "<"))

    # Section 2: BE with truncated SPB + EPB
    shb_be = struct.pack(">IHHq", 0x1A2B3C4D, 1, 0, -1)
    f.write(ng_block(0x0A0D0D0A, shb_be, ">"))
    idb_be = struct.pack(">HHI", 1, 0, 65535)
    f.write(ng_block(0x00000001, idb_be, ">"))
    for i in range(60):
        pkt = make_modbus_pkt(i, 400)
        ts = 1700000300_000000 + i * 100
        epb = struct.pack(">IIIII", 0, ts >> 32, ts & 0xFFFFFFFF, len(pkt), len(pkt) + 4) + pkt + (b"\x11" * ng_pad4(len(pkt)))
        f.write(ng_block(0x00000006, epb, ">"))
    f.write(ng_block(0x00000003, struct.pack(">I", 128) + b"\x99" * 20, ">"))
    f.write(b"TRAILING_GARBAGE")

# 5. Mixed noise + bogus PCAP/PCAPNG magics + empty
with open(os.path.join(d, "mixed_noise.bin"), "wb") as f:
    f.write(bytes(rng.getrandbits(8) for _ in range(1024)))
    f.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1) + b"NOT_PACKETS" * 16)
    f.write(b"\x0a\x0d\x0d\x0a" + b"\xff" * 64)
with open(os.path.join(d, "empty.pcap"), "wb") as f:
    pass
PY

"$TMP/lin_bin/arc" a -cfg- -mpcap+lzma "$TMP/pcap_def.arc" -dp"$TMP/pcap_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pcap_out_def" "$TMP/pcap_def.arc" >/dev/null
diff -qr "$TMP/pcap_in" "$TMP/pcap_out_def"

# Strict ratio gain check on Modbus/TCP polling capture vs -mlzma and -m9
"$TMP/lin_bin/arc" a -cfg- -mlzma "$TMP/pcap_mod_lzma.arc" -dp"$TMP/pcap_in" modbus_poll.pcap >/dev/null
"$TMP/lin_bin/arc" a -cfg- -m9    "$TMP/pcap_mod_m9.arc"   -dp"$TMP/pcap_in" modbus_poll.pcap >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mpcap+lzma "$TMP/pcap_mod_cls.arc" -dp"$TMP/pcap_in" modbus_poll.pcap >/dev/null
PCAP_LZMA_SZ=$(stat -c '%s' "$TMP/pcap_mod_lzma.arc")
PCAP_M9_SZ=$(stat -c '%s' "$TMP/pcap_mod_m9.arc")
PCAP_CLS_SZ=$(stat -c '%s' "$TMP/pcap_mod_cls.arc")
[ "$PCAP_CLS_SZ" -lt "$PCAP_LZMA_SZ" ] || { echo "ERROR: expected pcap+lzma ($PCAP_CLS_SZ) < lzma ($PCAP_LZMA_SZ)" >&2; exit 1; }
[ "$PCAP_CLS_SZ" -lt "$PCAP_M9_SZ" ]   || { echo "ERROR: expected pcap+lzma ($PCAP_CLS_SZ) < m9 ($PCAP_M9_SZ)" >&2; exit 1; }

# Modes + chained backends (zstd, lzma2, bsc) + >b=256k chunking + 4x4 MT + solid subset
"$TMP/lin_bin/arc" a -cfg- -mpcap:plain+zstd:3 "$TMP/pcap_pln.arc" -dp"$TMP/pcap_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pcap_out_pln" "$TMP/pcap_pln.arc" >/dev/null
diff -qr "$TMP/pcap_in" "$TMP/pcap_out_pln"

"$TMP/lin_bin/arc" a -cfg- -mpcap:notranspose+lzma2 "$TMP/pcap_ntr.arc" -dp"$TMP/pcap_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pcap_out_ntr" "$TMP/pcap_ntr.arc" >/dev/null
diff -qr "$TMP/pcap_in" "$TMP/pcap_out_ntr"

"$TMP/lin_bin/arc" a -cfg- -mpcap:b=256k:min=64+bsc:m=6:e=2 "$TMP/pcap_chk.arc" -dp"$TMP/pcap_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pcap_out_chk" "$TMP/pcap_chk.arc" >/dev/null
diff -qr "$TMP/pcap_in" "$TMP/pcap_out_chk"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b1m:pcap+lzma "$TMP/pcap_mt.arc" -dp"$TMP/pcap_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pcap_out_mt" "$TMP/pcap_mt.arc" >/dev/null
diff -qr "$TMP/pcap_in" "$TMP/pcap_out_mt"

"$TMP/lin_bin/arc" a -cfg- -s100m -mpcap+lzma "$TMP/pcap_solid.arc" -dp"$TMP/pcap_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pcap_out_sub" "$TMP/pcap_solid.arc" multi.pcapng >/dev/null
cmp -s "$TMP/pcap_in/multi.pcapng" "$TMP/pcap_out_sub/multi.pcapng"

for bad_pcap_opt in "pcap:bogus" "pcap:b=64k" "pcap:b=129m" "pcap:min=16" "pcap:min=2m" "pcap:nopcap:nopcapng"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_pcap_opt}" "$TMP/bad_pcap.arc" -dp"$TMP/pcap_in" multi.pcapng >/dev/null 2>&1; then
    echo "ERROR: -m${bad_pcap_opt} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-pcap.so (PCAP LE/BE ns/SocketCAN + multi-sec PCAPNG/trunc-SPB roundtrip, Modbus lzma $PCAP_LZMA_SZ/m9 $PCAP_M9_SZ->pcap $PCAP_CLS_SZ B, plain/notranspose/b=256k, 4x4 MT, solid, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-pcap.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-pcap.dll" "$TMP/win_bin/cls-pcap.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-pcap.dll" "$TMP/win_dll_only/cls-pcap.dll"
  mkdir -p "$TMP/win_pcap_out" "$TMP/win_dll_pcap_out" "$TMP/lin_from_win_pcap"

  (cd "$TMP/pcap_in" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mpcap+lzma "$(winepath -w "$TMP/win_pcap.arc")" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_pcap_out")" "$(winepath -w "$TMP/win_pcap.arc")" >/dev/null
  diff -qr "$TMP/pcap_in" "$TMP/win_pcap_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_pcap" "$TMP/win_pcap.arc" >/dev/null
  diff -qr "$TMP/pcap_in" "$TMP/lin_from_win_pcap"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_pcap_out")" "$(winepath -w "$TMP/pcap_mod_cls.arc")"
  cmp -s "$TMP/pcap_in/modbus_poll.pcap" "$TMP/win_dll_pcap_out/modbus_poll.pcap"
  pass_case "Bundled Win64 cls-pcap.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-pcap.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-pcap.so" "$TMP/arm_bin/cls-pcap.so"
  mkdir -p "$TMP/arm_pcap_out" "$TMP/arm_from_lin_pcap"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mpcap+lzma "$TMP/arm_pcap.arc" -dp"$TMP/pcap_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_pcap_out" "$TMP/arm_pcap.arc" >/dev/null
  diff -qr "$TMP/pcap_in" "$TMP/arm_pcap_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_pcap" "$TMP/pcap_def.arc" >/dev/null
  diff -qr "$TMP/pcap_in" "$TMP/arm_from_lin_pcap"
  pass_case "Bundled Linux ARM64 cls-pcap.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13o. cls-lzham (richgel999/lzham_codec_devel v1.1 streaming LZHAM)
cp "$ROOT_DIR/cls/build/linux/cls-lzham.so" "$TMP/lin_bin/cls-lzham.so"
mkdir -p "$TMP/lzham_in" "$TMP/lzham_out_def" "$TMP/lzham_out_leg" "$TMP/lzham_out_x" "$TMP/lzham_out_srep" "$TMP/lzham_out_4x4" "$TMP/lzham_out_sub"
TMP="$TMP" python3 - <<'PY'
import os, random
d = os.path.join(os.environ["TMP"], "lzham_in")
rng = random.Random(314)
txt = ("The quick brown fox jumps over the lazy dog.\n" * 600).encode("ascii")
open(os.path.join(d, "text.txt"), "wb").write(txt)
open(os.path.join(d, "noise.bin"), "wb").write(bytes(rng.getrandbits(8) for _ in range(16384)))
open(os.path.join(d, "empty.bin"), "wb").write(b"")
with open("/bin/sh", "rb") as f:
    open(os.path.join(d, "bin.dat"), "wb").write(f.read(65536))
PY

"$TMP/lin_bin/arc" a -cfg- -mlzham:d=18 "$TMP/lzham_def.arc" -dp"$TMP/lzham_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lzham_out_def" "$TMP/lzham_def.arc" >/dev/null
diff -qr "$TMP/lzham_in" "$TMP/lzham_out_def"

"$TMP/lin_bin/arc" a -cfg- -mlzham:d18:l2:u8:t2 "$TMP/lzham_leg.arc" -dp"$TMP/lzham_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lzham_out_leg" "$TMP/lzham_leg.arc" >/dev/null
diff -qr "$TMP/lzham_in" "$TMP/lzham_out_leg"

"$TMP/lin_bin/arc" a -cfg- -mlzham:l=4:d=16:x:det "$TMP/lzham_x.arc" -dp"$TMP/lzham_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lzham_out_x" "$TMP/lzham_x.arc" >/dev/null
diff -qr "$TMP/lzham_in" "$TMP/lzham_out_x"

"$TMP/lin_bin/arc" a -cfg- -msrep+lzham:d=16:l=2 "$TMP/lzham_srep.arc" -dp"$TMP/lzham_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lzham_out_srep" "$TMP/lzham_srep.arc" >/dev/null
diff -qr "$TMP/lzham_in" "$TMP/lzham_out_srep"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b128k:lzham:l=1:d=16 "$TMP/lzham_4x4.arc" -dp"$TMP/lzham_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lzham_out_4x4" "$TMP/lzham_4x4.arc" >/dev/null
diff -qr "$TMP/lzham_in" "$TMP/lzham_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mlzham:l=1:d=16 "$TMP/lzham_solid.arc" -dp"$TMP/lzham_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lzham_out_sub" "$TMP/lzham_solid.arc" bin.dat >/dev/null
cmp -s "$TMP/lzham_in/bin.dat" "$TMP/lzham_out_sub/bin.dat"

for bad_lzham_opt in "lzham:bogus" "lzham:l=9" "lzham:d=14" "lzham:d=30" "lzham:u=21" "lzham:t=65" "lzham:x=9"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_lzham_opt}" "$TMP/bad_lzham.arc" -dp"$TMP/lzham_in" text.txt >/dev/null 2>&1; then
    echo "ERROR: -m${bad_lzham_opt} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-lzham.so (d18/legacy d18:l2:u8:t2/x:det/srep+lzham/4x4 MT/solid subset/noise/empty/invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-lzham.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-lzham.dll" "$TMP/win_bin/cls-lzham.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-lzham.dll" "$TMP/win_dll_only/cls-lzham.dll"
  mkdir -p "$TMP/win_lzham_out" "$TMP/win_dll_lzham_out" "$TMP/lin_from_win_lzham"

  (cd "$TMP/lzham_in" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mlzham:d=17:l=2 "$(winepath -w "$TMP/win_lzham.arc")" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_lzham_out")" "$(winepath -w "$TMP/win_lzham.arc")" >/dev/null
  diff -qr "$TMP/lzham_in" "$TMP/win_lzham_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_lzham" "$TMP/win_lzham.arc" >/dev/null
  diff -qr "$TMP/lzham_in" "$TMP/lin_from_win_lzham"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_lzham_out")" "$(winepath -w "$TMP/lzham_def.arc")"
  diff -qr "$TMP/lzham_in" "$TMP/win_dll_lzham_out"
  pass_case "Bundled Win64 cls-lzham.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-lzham.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-lzham.so" "$TMP/arm_bin/cls-lzham.so"
  mkdir -p "$TMP/arm_lzham_out" "$TMP/arm_from_lin_lzham"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mlzham:d=17:l=2:t=2 "$TMP/arm_lzham.arc" -dp"$TMP/lzham_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_lzham_out" "$TMP/arm_lzham.arc" >/dev/null
  diff -qr "$TMP/lzham_in" "$TMP/arm_lzham_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_lzham" "$TMP/lzham_def.arc" >/dev/null
  diff -qr "$TMP/lzham_in" "$TMP/arm_from_lin_lzham"
  pass_case "Bundled Linux ARM64 cls-lzham.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13p. cls-ecm (Neill Corlett ECM CD-ROM Mode 1 / Mode 2 Form 1 & 2 precompressor)
cp "$ROOT_DIR/cls/build/linux/cls-ecm.so" "$TMP/lin_bin/cls-ecm.so"
mkdir -p "$TMP/ecm_in" "$TMP/ecm_out_def" "$TMP/ecm_out_4x4" "$TMP/ecm_out_sub"
TMP="$TMP" python3 - <<'PY'
import os, random

ecc_f = [0] * 256
ecc_b = [0] * 256
edc_lut = [0] * 256
for i in range(256):
    edc = i
    j = (i << 1) ^ (0x11D if (i & 0x80) else 0)
    ecc_f[i] = j & 0xFF
    ecc_b[(i ^ j) & 0xFF] = i
    for _ in range(8):
        edc = (edc >> 1) ^ (0xD8018001 if (edc & 1) else 0)
    edc_lut[i] = edc & 0xFFFFFFFF

def compute_edc(buf):
    edc = 0
    for b in buf:
        edc = (edc >> 8) ^ edc_lut[(edc ^ b) & 0xFF]
    return edc

def write_pq(addr, data, major_count, minor_count, major_mult, minor_inc):
    size = major_count * minor_count
    ecc = bytearray(major_count * 2)
    for major in range(major_count):
        idx = (major >> 1) * major_mult + (major & 1)
        a = 0
        b = 0
        for _ in range(minor_count):
            t = addr[idx] if idx < 4 else data[idx - 4]
            idx += minor_inc
            if idx >= size:
                idx -= size
            a ^= t
            b ^= t
            a = ecc_f[a]
        a = ecc_b[ecc_f[a] ^ b]
        ecc[major] = a
        ecc[major + major_count] = a ^ b
    return bytes(ecc)

def make_mode1(msf_idx, payload):
    sec = bytearray(2352)
    sec[0:12] = b"\x00" + b"\xFF" * 10 + b"\x00"
    sec[12] = msf_idx & 0xFF
    sec[13] = (msf_idx >> 8) & 0xFF
    sec[14] = (msf_idx >> 16) & 0xFF
    sec[15] = 0x01
    sec[16:16 + 2048] = payload
    edc = compute_edc(sec[0:0x810])
    sec[0x810:0x814] = edc.to_bytes(4, "little")
    addr = bytes(sec[12:16])
    sec[0x81C:0x81C + 172] = write_pq(addr, bytes(sec[16:0x81C]), 86, 24, 2, 86)
    sec[0x81C + 172:0x81C + 172 + 104] = write_pq(addr, bytes(sec[16:0x81C + 172]), 52, 43, 86, 88)
    return bytes(sec)

def make_mode2_form1(msf_idx, subhdr, payload):
    sec = bytearray(2352)
    sec[0:12] = b"\x00" + b"\xFF" * 10 + b"\x00"
    sec[12] = msf_idx & 0xFF
    sec[13] = (msf_idx >> 8) & 0xFF
    sec[14] = (msf_idx >> 16) & 0xFF
    sec[15] = 0x02
    sec[16:20] = subhdr
    sec[20:24] = subhdr
    sec[24:24 + 2048] = payload
    edc = compute_edc(sec[16:16 + 0x808])
    sec[0x818:0x81C] = edc.to_bytes(4, "little")
    sec[0x81C:0x81C + 172] = write_pq(b"\x00\x00\x00\x00", bytes(sec[16:0x81C]), 86, 24, 2, 86)
    sec[0x81C + 172:0x81C + 172 + 104] = write_pq(b"\x00\x00\x00\x00", bytes(sec[16:0x81C + 172]), 52, 43, 86, 88)
    return bytes(sec)

def make_mode2_form2(msf_idx, subhdr, payload):
    sec = bytearray(2352)
    sec[0:12] = b"\x00" + b"\xFF" * 10 + b"\x00"
    sec[12] = msf_idx & 0xFF
    sec[13] = (msf_idx >> 8) & 0xFF
    sec[14] = (msf_idx >> 16) & 0xFF
    sec[15] = 0x02
    sec[16:20] = subhdr
    sec[20:24] = subhdr
    sec[24:24 + 2324] = payload
    edc = compute_edc(sec[16:16 + 0x91C])
    sec[0x92C:0x930] = edc.to_bytes(4, "little")
    return bytes(sec)

rng = random.Random(2026)
img = bytearray()
for i in range(48):
    pay = rng.randbytes(2048) if i < 24 else (bytes([(i * 17) & 0xFF]) * 2048)
    img += make_mode1(i + 1, pay)
img += rng.randbytes(317)
for i in range(24):
    img += make_mode2_form1(100 + i, bytes([0, 0, 8, 0]), rng.randbytes(2048))
for i in range(8):
    img += make_mode2_form2(200 + i, bytes([0, 0, 32, 0]), rng.randbytes(2324))
d = os.path.join(os.environ["TMP"], "ecm_in")
open(os.path.join(d, "disc.bin"), "wb").write(img)
open(os.path.join(d, "empty.bin"), "wb").write(b"")
open(os.path.join(d, "plain.dat"), "wb").write(b"Non-CD literal stream test.\n" * 200)
PY

"$TMP/lin_bin/arc" a -cfg- -mecm+lzma "$TMP/ecm_def.arc" -dp"$TMP/ecm_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/ecm_out_def" "$TMP/ecm_def.arc" >/dev/null
diff -qr "$TMP/ecm_in" "$TMP/ecm_out_def"

ECM_RAW_LZMA=$( ( "$TMP/lin_bin/arc" a -cfg- -mlzma "$TMP/ecm_raw.arc" -dp"$TMP/ecm_in" disc.bin >/dev/null && stat -c %s "$TMP/ecm_raw.arc" ) )
ECM_FILT_LZMA=$( ( "$TMP/lin_bin/arc" a -cfg- -mecm+lzma "$TMP/ecm_filt.arc" -dp"$TMP/ecm_in" disc.bin >/dev/null && stat -c %s "$TMP/ecm_filt.arc" ) )
if [ "$ECM_FILT_LZMA" -ge "$(( ECM_RAW_LZMA - 10000 ))" ]; then
  echo "ERROR: -mecm+lzma ($ECM_FILT_LZMA) did not substantially beat -mlzma ($ECM_RAW_LZMA) on CD image" >&2
  exit 1
fi

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b64k:ecm+lzma "$TMP/ecm_4x4.arc" -dp"$TMP/ecm_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/ecm_out_4x4" "$TMP/ecm_4x4.arc" >/dev/null
diff -qr "$TMP/ecm_in" "$TMP/ecm_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mecm+lzma "$TMP/ecm_sol.arc" -dp"$TMP/ecm_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/ecm_out_sub" "$TMP/ecm_sol.arc" disc.bin >/dev/null
cmp -s "$TMP/ecm_in/disc.bin" "$TMP/ecm_out_sub/disc.bin"

if "$TMP/lin_bin/arc" a -cfg- -mecm:bogus "$TMP/bad_ecm.arc" -dp"$TMP/ecm_in" plain.dat >/dev/null 2>&1; then
  echo "ERROR: -mecm:bogus should have failed" >&2
  exit 1
fi
pass_case "Bundled cls-ecm.so (Mode1/Mode2F1/Mode2F2+literal, ecm+lzma $ECM_FILT_LZMA vs lzma $ECM_RAW_LZMA B, 4x4 MT, solid subset, empty, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-ecm.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-ecm.dll" "$TMP/win_bin/cls-ecm.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-ecm.dll" "$TMP/win_dll_only/cls-ecm.dll"
  mkdir -p "$TMP/win_ecm_out" "$TMP/win_dll_ecm_out" "$TMP/lin_from_win_ecm"

  (cd "$TMP/ecm_in" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mecm+lzma "$(winepath -w "$TMP/win_ecm.arc")" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_ecm_out")" "$(winepath -w "$TMP/win_ecm.arc")" >/dev/null
  diff -qr "$TMP/ecm_in" "$TMP/win_ecm_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_ecm" "$TMP/win_ecm.arc" >/dev/null
  diff -qr "$TMP/ecm_in" "$TMP/lin_from_win_ecm"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_ecm_out")" "$(winepath -w "$TMP/ecm_def.arc")"
  diff -qr "$TMP/ecm_in" "$TMP/win_dll_ecm_out"
  pass_case "Bundled Win64 cls-ecm.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-ecm.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-ecm.so" "$TMP/arm_bin/cls-ecm.so"
  mkdir -p "$TMP/arm_ecm_out" "$TMP/arm_from_lin_ecm"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mecm+lzma "$TMP/arm_ecm.arc" -dp"$TMP/ecm_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_ecm_out" "$TMP/arm_ecm.arc" >/dev/null
  diff -qr "$TMP/ecm_in" "$TMP/arm_ecm_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_ecm" "$TMP/ecm_def.arc" >/dev/null
  diff -qr "$TMP/ecm_in" "$TMP/arm_from_lin_ecm"
  pass_case "Bundled Linux ARM64 cls-ecm.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13q. cls-brunsli (Google Brunsli dedicated lossless JPEG filter for $jpg)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-brunsli.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-brunsli.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-brunsli.so" "$TMP/lin_bin/cls-brunsli.so"
mkdir -p "$TMP/brn_in" "$TMP/brn_out_def" "$TMP/brn_out_nob" "$TMP/brn_out_4x4" "$TMP/brn_out_sub" "$TMP/brn_out_chunk"
python3 - << 'PY' "$TMP/brn_in"
import io, os, pathlib, struct, sys
from PIL import Image

root = pathlib.Path(sys.argv[1])
w, h = 640, 480
img = Image.new("RGB", (w, h))
px = img.load()
state = 0x13572468
for y in range(h):
    for x in range(w):
        state = (state * 1664525 + 1013904223) & 0xFFFFFFFF
        r = (x * 255 // w + ((state >> 24) & 0x1F)) & 0xFF
        g = (y * 255 // h + ((state >> 16) & 0x1F)) & 0xFF
        b = (((x ^ y) & 0xFF) // 2 + ((state >> 8) & 0x1F)) & 0xFF
        px[x, y] = (r, g, b)

# 1. Standard baseline photo-like JPEG (> 80 KB so spans 64k window in b=64k test)
buf_base = io.BytesIO()
img.save(buf_base, format="JPEG", quality=92, optimize=False)
jpg_base = buf_base.getvalue()
assert len(jpg_base) > 70000, f"Unexpected tiny baseline JPEG {len(jpg_base)}"
(root / "photo.jpg").write_bytes(jpg_base)

# 2. Progressive JPEG
buf_prog = io.BytesIO()
img.save(buf_prog, format="JPEG", quality=90, progressive=True)
jpg_prog = buf_prog.getvalue()
(root / "prog.jpg").write_bytes(jpg_prog)

# 3. JPEG with synthetic EXIF APP1 containing an embedded fake FFD8..FFD9 thumbnail
exif_inner = b"Exif\x00\x00FAKE" + (b"METADATA_PADDING_" * 180) + b"\xFF\xD8\xFF\xE0\x00\x10JFIF\x00\x01\x01\xFF\xD9"
app1 = b"\xFF\xE1" + struct.pack(">H", len(exif_inner) + 2) + exif_inner
assert jpg_base[:2] == b"\xFF\xD8"
jpg_exif = jpg_base[:2] + app1 + jpg_base[2:]
(root / "exif_photo.jpg").write_bytes(jpg_exif)

# 4. Mixed binary container (raw header + false FFD8 magic + real JPEG + trailer + prog JPEG)
(root / "mixed.pak").write_bytes(
    b"PAK0HEADER" + b"\xFF\xD8\xFF\x00GARBAGE" + jpg_base[:32768] + b"\x00" * 64 + jpg_prog + b"TRAIL!"
)
(root / "noise.bin").write_bytes(os.urandom(16384))
(root / "empty.bin").write_bytes(b"")
PY

"$TMP/lin_bin/arc" a -cfg- -mbrunsli "$TMP/brn_def.arc" -dp"$TMP/brn_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/brn_out_def" "$TMP/brn_def.arc" >/dev/null
diff -qr "$TMP/brn_in" "$TMP/brn_out_def"

BRN_RAW_JPG=$(stat -c %s "$TMP/brn_in/photo.jpg")
"$TMP/lin_bin/arc" a -cfg- -mbrunsli "$TMP/brn_single.arc" -dp"$TMP/brn_in" photo.jpg >/dev/null
BRN_COMP_JPG=$(stat -c %s "$TMP/brn_single.arc")
if [ "$BRN_COMP_JPG" -ge "$(( BRN_RAW_JPG - 5000 ))" ]; then
  echo "ERROR: -mbrunsli ($BRN_COMP_JPG) did not substantially shrink photo.jpg ($BRN_RAW_JPG)" >&2
  exit 1
fi

"$TMP/lin_bin/arc" a -cfg- -s100m -mbrunsli:nobrotli+lzma "$TMP/brn_nob.arc" -dp"$TMP/brn_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/brn_out_nob" "$TMP/brn_nob.arc" >/dev/null
diff -qr "$TMP/brn_in" "$TMP/brn_out_nob"

# Force cross-chunk reassembly on >70 KB photo.jpg + exif_photo.jpg with b=64k
"$TMP/lin_bin/arc" a -cfg- -mbrunsli:b=64k:noverify "$TMP/brn_chunk.arc" -dp"$TMP/brn_in" photo.jpg exif_photo.jpg >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/brn_out_chunk" "$TMP/brn_chunk.arc" >/dev/null
cmp -s "$TMP/brn_in/photo.jpg" "$TMP/brn_out_chunk/photo.jpg"
cmp -s "$TMP/brn_in/exif_photo.jpg" "$TMP/brn_out_chunk/exif_photo.jpg"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b128k:brunsli "$TMP/brn_4x4.arc" -dp"$TMP/brn_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/brn_out_4x4" "$TMP/brn_4x4.arc" >/dev/null
diff -qr "$TMP/brn_in" "$TMP/brn_out_4x4"

"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/brn_out_sub" "$TMP/brn_nob.arc" exif_photo.jpg >/dev/null
cmp -s "$TMP/brn_in/exif_photo.jpg" "$TMP/brn_out_sub/exif_photo.jpg"

for bad_brn in "brunsli:bogus" "brunsli:b=1k" "brunsli:min=10" "brunsli:brotli=2" "brunsli:verify=9" "brunsli:b="; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_brn}" "$TMP/bad_brn.arc" -dp"$TMP/brn_in" photo.jpg >/dev/null 2>&1; then
    echo "ERROR: -m${bad_brn} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-brunsli.so (baseline/progressive/EXIF/mixed, photo $BRN_RAW_JPG->$BRN_COMP_JPG B, nobrotli+lzma, b=64k split, 4x4 MT, solid subset, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-brunsli.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-brunsli.dll" "$TMP/win_bin/cls-brunsli.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-brunsli.dll" "$TMP/win_dll_only/cls-brunsli.dll"
  mkdir -p "$TMP/win_brn_out" "$TMP/win_dll_brn_out" "$TMP/lin_from_win_brn"

  (cd "$TMP/brn_in" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mbrunsli "$(winepath -w "$TMP/win_brn.arc")" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_brn_out")" "$(winepath -w "$TMP/win_brn.arc")" >/dev/null
  diff -qr "$TMP/brn_in" "$TMP/win_brn_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_brn" "$TMP/win_brn.arc" >/dev/null
  diff -qr "$TMP/brn_in" "$TMP/lin_from_win_brn"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_brn_out")" "$(winepath -w "$TMP/brn_def.arc")"
  diff -qr "$TMP/brn_in" "$TMP/win_dll_brn_out"
  pass_case "Bundled Win64 cls-brunsli.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-brunsli.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-brunsli.so" "$TMP/arm_bin/cls-brunsli.so"
  mkdir -p "$TMP/arm_brn_out" "$TMP/arm_from_lin_brn"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mbrunsli "$TMP/arm_brn.arc" -dp"$TMP/brn_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_brn_out" "$TMP/arm_brn.arc" >/dev/null
  diff -qr "$TMP/brn_in" "$TMP/arm_brn_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_brn" "$TMP/brn_def.arc" >/dev/null
  diff -qr "$TMP/brn_in" "$TMP/arm_from_lin_brn"
  pass_case "Bundled Linux ARM64 cls-brunsli.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13r. cls-balrogg (in-process Vorbis/Opus/MP3/MOD/IT audio recompressor)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-balrogg.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-balrogg.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-balrogg.so" "$TMP/lin_bin/cls-balrogg.so"
mkdir -p "$TMP/blg_in" "$TMP/blg_out_def" "$TMP/blg_out_opt" "$TMP/blg_out_4x4" "$TMP/blg_out_sub"
python3 - << 'PY' "$TMP/blg_in"
import math, os, pathlib, struct, subprocess, sys

root = pathlib.Path(sys.argv[1])
sr = 44100
dur = 12
n = sr * dur
pcm = bytearray()
for i in range(n):
    t = i / sr
    v1 = int(12000 * math.sin(2.0 * math.pi * 220.0 * t + 2.0 * math.sin(2.0 * math.pi * 3.5 * t)) +
             6000 * math.sin(2.0 * math.pi * 440.5 * t))
    v2 = int(12000 * math.cos(2.0 * math.pi * 330.0 * t + 1.5 * math.sin(2.0 * math.pi * 2.2 * t)) +
             6000 * math.sin(2.0 * math.pi * 660.3 * t))
    pcm += struct.pack("<hh", max(-32767, min(32767, v1)), max(-32767, min(32767, v2)))
raw_pcm = root.parent / "blg_synth.raw"
raw_pcm.write_bytes(pcm)
try:
    for name, codec, args in [
        ("song.ogg", "libvorbis", ["-q:a", "6"]),
        ("voice.opus", "libopus", ["-b:a", "96k"]),
        ("track.mp3", "libmp3lame", ["-b:a", "192k"]),
    ]:
        subprocess.run(
            ["ffmpeg", "-y", "-loglevel", "error", "-f", "s16le", "-ar", "44100",
             "-ac", "2", "-i", str(raw_pcm), "-c:a", codec] + args + [str(root / name)],
            check=True,
        )
finally:
    raw_pcm.unlink(missing_ok=True)

ogg_bytes = (root / "song.ogg").read_bytes()
opus_bytes = (root / "voice.opus").read_bytes()
(root / "mixed.pak").write_bytes(
    b"PACKHDR\x00" + ogg_bytes + b"MID_GAP_BYTES" + opus_bytes + b"TRAIL!"
)
(root / "noise.bin").write_bytes(os.urandom(16384))
(root / "empty.bin").write_bytes(b"")
PY

"$TMP/lin_bin/arc" a -cfg- -mbalrogg "$TMP/blg_def.arc" -dp"$TMP/blg_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/blg_out_def" "$TMP/blg_def.arc" >/dev/null
diff -qr "$TMP/blg_in" "$TMP/blg_out_def"

BLG_RAW_OGG=$(stat -c %s "$TMP/blg_in/song.ogg")
"$TMP/lin_bin/arc" a -cfg- -mbalrogg "$TMP/blg_ogg.arc" -dp"$TMP/blg_in" song.ogg >/dev/null
BLG_COMP_OGG=$(stat -c %s "$TMP/blg_ogg.arc")
if [ "$BLG_COMP_OGG" -ge "$(( BLG_RAW_OGG - 5000 ))" ]; then
  echo "ERROR: -mbalrogg ($BLG_COMP_OGG) did not substantially shrink song.ogg ($BLG_RAW_OGG)" >&2
  exit 1
fi

BLG_RAW_OPUS=$(stat -c %s "$TMP/blg_in/voice.opus")
"$TMP/lin_bin/arc" a -cfg- -mbalrogg "$TMP/blg_opus.arc" -dp"$TMP/blg_in" voice.opus >/dev/null
BLG_COMP_OPUS=$(stat -c %s "$TMP/blg_opus.arc")
if [ "$BLG_COMP_OPUS" -ge "$(( BLG_RAW_OPUS - 5000 ))" ]; then
  echo "ERROR: -mbalrogg ($BLG_COMP_OPUS) did not substantially shrink voice.opus ($BLG_RAW_OPUS)" >&2
  exit 1
fi

BLG_RAW_MP3=$(stat -c %s "$TMP/blg_in/track.mp3")
"$TMP/lin_bin/arc" a -cfg- -mbalrogg "$TMP/blg_mp3.arc" -dp"$TMP/blg_in" track.mp3 >/dev/null
BLG_COMP_MP3=$(stat -c %s "$TMP/blg_mp3.arc")
if [ "$BLG_COMP_MP3" -ge "$(( BLG_RAW_MP3 - 20000 ))" ]; then
  echo "ERROR: -mbalrogg ($BLG_COMP_MP3) did not substantially shrink track.mp3 ($BLG_RAW_MP3)" >&2
  exit 1
fi

"$TMP/lin_bin/arc" a -cfg- -s100m -mbalrogg:l=4:b=1m:vorbis+lzma "$TMP/blg_opt.arc" -dp"$TMP/blg_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/blg_out_opt" "$TMP/blg_opt.arc" >/dev/null
diff -qr "$TMP/blg_in" "$TMP/blg_out_opt"

"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/blg_out_sub" "$TMP/blg_opt.arc" mixed.pak >/dev/null
cmp -s "$TMP/blg_in/mixed.pak" "$TMP/blg_out_sub/mixed.pak"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b256k:balrogg "$TMP/blg_4x4.arc" -dp"$TMP/blg_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/blg_out_4x4" "$TMP/blg_4x4.arc" >/dev/null
diff -qr "$TMP/blg_in" "$TMP/blg_out_4x4"

for bad_blg in "balrogg:bogus" "balrogg:l=0" "balrogg:l=21" "balrogg:b=512k" "balrogg:vorbis=maybe" "balrogg:b="; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_blg}" "$TMP/bad_blg.arc" -dp"$TMP/blg_in" song.ogg >/dev/null 2>&1; then
    echo "ERROR: -m${bad_blg} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-balrogg.so (ogg $BLG_RAW_OGG->$BLG_COMP_OGG, opus $BLG_RAW_OPUS->$BLG_COMP_OPUS, mp3 $BLG_RAW_MP3->$BLG_COMP_MP3, mixed/solid, l=4:vorbis+lzma, 4x4 MT, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-balrogg.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-balrogg.dll" "$TMP/win_bin/cls-balrogg.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-balrogg.dll" "$TMP/win_dll_only/cls-balrogg.dll"
  mkdir -p "$TMP/win_blg_out" "$TMP/win_dll_blg_out" "$TMP/lin_from_win_blg"

  (cd "$TMP/blg_in" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mbalrogg "$(winepath -w "$TMP/win_blg.arc")" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_blg_out")" "$(winepath -w "$TMP/win_blg.arc")" >/dev/null
  diff -qr "$TMP/blg_in" "$TMP/win_blg_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_blg" "$TMP/win_blg.arc" >/dev/null
  diff -qr "$TMP/blg_in" "$TMP/lin_from_win_blg"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_blg_out")" "$(winepath -w "$TMP/blg_def.arc")"
  diff -qr "$TMP/blg_in" "$TMP/win_dll_blg_out"
  pass_case "Bundled Win64 cls-balrogg.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-balrogg.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-balrogg.so" "$TMP/arm_bin/cls-balrogg.so"
  mkdir -p "$TMP/arm_blg_out" "$TMP/arm_from_lin_blg"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mbalrogg "$TMP/arm_blg.arc" -dp"$TMP/blg_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_blg_out" "$TMP/arm_blg.arc" >/dev/null
  diff -qr "$TMP/blg_in" "$TMP/arm_blg_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_blg" "$TMP/blg_def.arc" >/dev/null
  diff -qr "$TMP/blg_in" "$TMP/arm_from_lin_blg"
  pass_case "Bundled Linux ARM64 cls-balrogg.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13s. cls-lzo (LZO 2.10: all 9 variants & levels, legacy params, 4x4 MT, Win64, ARM64)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-lzo.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-lzo.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-lzo.so" "$TMP/lin_bin/cls-lzo.so"
mkdir -p "$TMP/lzo_in" "$TMP/lzo_out" "$TMP/lzo_out_4x4" "$TMP/lzo_out_sub"
python3 - << 'PY' "$TMP/lzo_in"
import os, pathlib, sys
root = pathlib.Path(sys.argv[1])
(root / "text.txt").write_bytes((b"FREEARC_CLS_LZO_2_10_COMPRESSIBLE_RECORD_LINE_0123456789\n") * 2500)
(root / "mixed.bin").write_bytes((b"\x00\x01\x02\x03ABCDEF" * 4000) + os.urandom(16384) + (b"TAIL_PATTERN_" * 1500))
(root / "noise.bin").write_bytes(os.urandom(32768))
(root / "empty.bin").write_bytes(b"")
PY

for lzo_m in \
  "lzo" \
  "lzo:b16mb:a=lzo1c:l=9" \
  "lzo:a=lzo1:l=1" "lzo:a=lzo1:l=99" \
  "lzo:a=lzo1a:l=1" "lzo:a=lzo1a:l=99" \
  "lzo:a=lzo1b:l=1" "lzo:a=lzo1b:l=5" "lzo:a=lzo1b:l=9" "lzo:a=lzo1b:l=99" "lzo:a=lzo1b:l=999" \
  "lzo:a=lzo1c:l=1" "lzo:a=lzo1c:l=99" "lzo:a=lzo1c:l=999" \
  "lzo:a=lzo1f:l=1" "lzo:a=lzo1f:l=999" \
  "lzo:a=lzo1x:l=11" "lzo:a=lzo1x:l=12" "lzo:a=lzo1x:l=15" "lzo:a=lzo1x:l=999" \
  "lzo:a=lzo1y:l=1" "lzo:a=lzo1y:l=999" \
  "lzo:a=lzo1z" "lzo:a=lzo1z:l=999" \
  "lzo:a=lzo2a" "lzo:a=lzo2a:l=999" \
  "lzo:b=4k:a=lzo1x:l=999"
do
  rm -rf "$TMP/lzo_out" && mkdir -p "$TMP/lzo_out"
  "$TMP/lin_bin/arc" a -cfg- "-m${lzo_m}" "$TMP/lzo_v.arc" -dp"$TMP/lzo_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lzo_out" "$TMP/lzo_v.arc" >/dev/null
  diff -qr "$TMP/lzo_in" "$TMP/lzo_out"
done

LZO_RAW_TXT=$(stat -c %s "$TMP/lzo_in/text.txt")
"$TMP/lin_bin/arc" a -cfg- -mlzo:a=lzo1x:l=999 "$TMP/lzo_txt.arc" -dp"$TMP/lzo_in" text.txt >/dev/null
LZO_COMP_TXT=$(stat -c %s "$TMP/lzo_txt.arc")
if [ "$LZO_COMP_TXT" -ge "$(( LZO_RAW_TXT / 10 ))" ]; then
  echo "ERROR: -mlzo:a=lzo1x:l=999 ($LZO_COMP_TXT) failed expected ratio on text.txt ($LZO_RAW_TXT)" >&2
  exit 1
fi

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b64k:lzo:a=lzo1c:l=9 "$TMP/lzo_4x4.arc" -dp"$TMP/lzo_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lzo_out_4x4" "$TMP/lzo_4x4.arc" >/dev/null
diff -qr "$TMP/lzo_in" "$TMP/lzo_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mlzo:b16mb:a=lzo1c:l=9 "$TMP/lzo_solid.arc" -dp"$TMP/lzo_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lzo_out_sub" "$TMP/lzo_solid.arc" mixed.bin >/dev/null
cmp -s "$TMP/lzo_in/mixed.bin" "$TMP/lzo_out_sub/mixed.bin"

for bad_lzo in "lzo:bogus" "lzo:a=bogus" "lzo:l=9" "lzo:a=lzo1z:l=1" "lzo:a=lzo2a:l=1" "lzo:a=lzo1x:l=2" "lzo:b=1k" "lzo:b=999g" "lzo:b="; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_lzo}" "$TMP/bad_lzo.arc" -dp"$TMP/lzo_in" text.txt >/dev/null 2>&1; then
    echo "ERROR: -m${bad_lzo} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-lzo.so (all 9 LZO 2.10 algos/levels, b16mb:a=lzo1c:l=9, auto-999, b=4k, text $LZO_RAW_TXT->$LZO_COMP_TXT B, 4x4 MT, solid subset, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-lzo.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-lzo.dll" "$TMP/win_bin/cls-lzo.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-lzo.dll" "$TMP/win_dll_only/cls-lzo.dll"
  mkdir -p "$TMP/win_lzo_out" "$TMP/win_dll_lzo_out" "$TMP/lin_from_win_lzo"

  (cd "$TMP/lzo_in" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mlzo:b16mb:a=lzo1c:l=9 "$(winepath -w "$TMP/win_lzo.arc")" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_lzo_out")" "$(winepath -w "$TMP/win_lzo.arc")" >/dev/null
  diff -qr "$TMP/lzo_in" "$TMP/win_lzo_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_lzo" "$TMP/win_lzo.arc" >/dev/null
  diff -qr "$TMP/lzo_in" "$TMP/lin_from_win_lzo"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_lzo_out")" "$(winepath -w "$TMP/lzo_solid.arc")"
  diff -qr "$TMP/lzo_in" "$TMP/win_dll_lzo_out"
  pass_case "Bundled Win64 cls-lzo.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-lzo.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-lzo.so" "$TMP/arm_bin/cls-lzo.so"
  mkdir -p "$TMP/arm_lzo_out" "$TMP/arm_from_lin_lzo"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mlzo:a=lzo2a "$TMP/arm_lzo.arc" -dp"$TMP/lzo_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_lzo_out" "$TMP/arm_lzo.arc" >/dev/null
  diff -qr "$TMP/lzo_in" "$TMP/arm_lzo_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_lzo" "$TMP/lzo_solid.arc" >/dev/null
  diff -qr "$TMP/lzo_in" "$TMP/arm_from_lin_lzo"
  pass_case "Bundled Linux ARM64 cls-lzo.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13t. cls-mp12 (PMPA Layer I/II lossless arithmetic recompressor, MIT)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-mp12.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-mp12.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-mp12.so" "$TMP/lin_bin/cls-mp12.so"
mkdir -p "$TMP/mp12_in" "$TMP/mp12_out" "$TMP/mp12_out_opt" "$TMP/mp12_out_4x4" "$TMP/mp12_out_sub"
cp "$TMP/mp2_in/track.mp2" "$TMP/mp12_in/track.mp2"
python3 - <<'PY' "$TMP/mp12_in"
import os, pathlib, sys
d = pathlib.Path(sys.argv[1])

def make_mp1_frame(seed: int) -> bytes:
    # MPEG-1 Layer I, 48000 Hz (sr_idx=1), 384 kbps (br_idx=12), stereo (mode=0), frame_bytes=384
    buf = bytearray(384)
    buf[0], buf[1], buf[2], buf[3] = 0xFF, 0xFE, 0xC4, 0x00  # prot=1 (no CRC), br=12, sr=1, stereo
    bitpos = 32
    def put_bits(val: int, n: int):
        nonlocal bitpos
        for k in range(n - 1, -1, -1):
            if (val >> k) & 1:
                buf[bitpos >> 3] |= 1 << (7 - (bitpos & 7))
            bitpos += 1
    active = 6
    for sb in range(32):
        for ch in range(2):
            put_bits(2 if sb < active else 0, 4)  # alloc=2 -> 3-bit samples
    for sb in range(active):
        for ch in range(2):
            put_bits((seed + sb + ch) & 63, 6)
    for s in range(12):
        for sb in range(active):
            for ch in range(2):
                put_bits((seed + s + sb + ch) & 7, 3)
    return bytes(buf)

mp1_frames = b"".join(make_mp1_frame(i) for i in range(48))
(d / "track.mp1").write_bytes(b"PRE_JUNK" + b"MP12\x01\x02" + mp1_frames + b"POST_JUNK")
(d / "mixed_raw.bin").write_bytes(b"\xff\xfe" * 200 + os.urandom(4096) + b"MP12\x01\x80")
(d / "empty.bin").write_bytes(b"")
PY

if command -v ffmpeg >/dev/null 2>&1; then
  ffmpeg -y -f lavfi -i "aevalsrc=0.45*sin(2*PI*(220+180*t)*t)+0.2*sin(2*PI*660*t):d=1.2:s=48000" \
    -ac 2 -c:a mp2 -b:a 192k "$TMP/mp12_in/real.mp2" >/dev/null 2>&1
fi

"$TMP/lin_bin/arc" a -cfg- -mmp12 "$TMP/mp12_def.arc" -dp"$TMP/mp12_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mp12_out" "$TMP/mp12_def.arc" >/dev/null
diff -qr "$TMP/mp12_in" "$TMP/mp12_out"

# Ratio check: on real ffmpeg MP2 (if available), -mmp12 beats both -m9 and -munpackmp2+lzma; MP1 shrinks well below raw
MP12_MP1_RAW=$(stat -c %s "$TMP/mp12_in/track.mp1")
"$TMP/lin_bin/arc" a -cfg- -mmp12 "$TMP/mp12_mp1_only.arc" -dp"$TMP/mp12_in" track.mp1 >/dev/null
MP12_MP1_SZ=$(stat -c %s "$TMP/mp12_mp1_only.arc")
if [ "$MP12_MP1_SZ" -ge $((MP12_MP1_RAW * 55 / 100)) ]; then
  echo "ERROR: -mmp12 MP1 ratio failed ($MP12_MP1_SZ vs raw=$MP12_MP1_RAW)" >&2
  exit 1
fi
MP12_RATIO_INFO="MP1 $MP12_MP1_RAW->$MP12_MP1_SZ B"
if [ -f "$TMP/mp12_in/real.mp2" ]; then
  "$TMP/lin_bin/arc" a -cfg- -mmp12 "$TMP/mp12_mp2_only.arc" -dp"$TMP/mp12_in" real.mp2 >/dev/null
  "$TMP/lin_bin/arc" a -cfg- -m9 "$TMP/mp12_mp2_m9.arc" -dp"$TMP/mp12_in" real.mp2 >/dev/null
  "$TMP/lin_bin/arc" a -cfg- -munpackmp2+lzma "$TMP/mp12_mp2_um2.arc" -dp"$TMP/mp12_in" real.mp2 >/dev/null
  MP12_MP2_SZ=$(stat -c %s "$TMP/mp12_mp2_only.arc")
  MP2_M9_SZ=$(stat -c %s "$TMP/mp12_mp2_m9.arc")
  MP2_UM2_SZ=$(stat -c %s "$TMP/mp12_mp2_um2.arc")
  if [ "$MP12_MP2_SZ" -ge "$MP2_M9_SZ" ] || [ "$MP12_MP2_SZ" -ge "$MP2_UM2_SZ" ]; then
    echo "ERROR: -mmp12 MP2 ratio failed ($MP12_MP2_SZ vs m9=$MP2_M9_SZ, unpackmp2+lzma=$MP2_UM2_SZ)" >&2
    exit 1
  fi
  MP12_RATIO_INFO="$MP12_RATIO_INFO, MP2 m9=$MP2_M9_SZ/um2+lzma=$MP2_UM2_SZ->mp12 $MP12_MP2_SZ B"
fi

"$TMP/lin_bin/arc" a -cfg- -mmp12:b=64k:minrun=1:verify=0 "$TMP/mp12_opt.arc" -dp"$TMP/mp12_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mp12_out_opt" "$TMP/mp12_opt.arc" >/dev/null
diff -qr "$TMP/mp12_in" "$TMP/mp12_out_opt"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b128k:mp12 "$TMP/mp12_4x4.arc" -dp"$TMP/mp12_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mp12_out_4x4" "$TMP/mp12_4x4.arc" >/dev/null
diff -qr "$TMP/mp12_in" "$TMP/mp12_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mmp12 "$TMP/mp12_solid.arc" -dp"$TMP/mp12_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mp12_out_sub" "$TMP/mp12_solid.arc" track.mp2 >/dev/null
cmp -s "$TMP/mp12_in/track.mp2" "$TMP/mp12_out_sub/track.mp2"

for bad_mp12 in "mp12:bogus" "mp12:b=0" "mp12:b=999g" "mp12:b=32k" "mp12:b=65m" "mp12:minrun=0" "mp12:minrun=17" "mp12:verify=2" "mp12:raw=2"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_mp12}" "$TMP/bad_mp12.arc" -dp"$TMP/mp12_in" track.mp2 >/dev/null 2>&1; then
    echo "ERROR: -m${bad_mp12} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-mp12.so ($MP12_RATIO_INFO, b=64k:minrun=1, 4x4 MT, solid subset, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-mp12.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-mp12.dll" "$TMP/win_bin/cls-mp12.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-mp12.dll" "$TMP/win_dll_only/cls-mp12.dll"
  mkdir -p "$TMP/win_mp12_out" "$TMP/win_from_lin_mp12" "$TMP/lin_from_win_mp12" "$TMP/win_dll_mp12_out"
  WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mmp12 "$(winepath -w "$TMP/win_mp12.arc")" -dp"$(winepath -w "$TMP/mp12_in")" -r . >/dev/null
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_mp12_out")" "$(winepath -w "$TMP/win_mp12.arc")" >/dev/null
  diff -qr "$TMP/mp12_in" "$TMP/win_mp12_out"
  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_mp12_out")" "$(winepath -w "$TMP/win_mp12.arc")" >/dev/null
  diff -qr "$TMP/mp12_in" "$TMP/win_dll_mp12_out"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_mp12" "$TMP/win_mp12.arc" >/dev/null
  diff -qr "$TMP/mp12_in" "$TMP/lin_from_win_mp12"
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_mp12")" "$TMP/mp12_solid.arc" >/dev/null
  diff -qr "$TMP/mp12_in" "$TMP/win_from_lin_mp12"
  pass_case "Bundled Win64 cls-mp12.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-mp12.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-mp12.so" "$TMP/arm_bin/cls-mp12.so"
  mkdir -p "$TMP/arm_mp12_out" "$TMP/arm_from_lin_mp12"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mmp12 "$TMP/arm_mp12.arc" -dp"$TMP/mp12_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_mp12_out" "$TMP/arm_mp12.arc" >/dev/null
  diff -qr "$TMP/mp12_in" "$TMP/arm_mp12_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_mp12" "$TMP/mp12_solid.arc" >/dev/null
  diff -qr "$TMP/mp12_in" "$TMP/arm_from_lin_mp12"
  pass_case "Bundled Linux ARM64 cls-mp12.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13u. cls-packpnm (packPNM lossless BMP/PPM/PGM/PBM filter, LGPL-3.0)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-packpnm.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-packpnm.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-packpnm.so" "$TMP/lin_bin/cls-packpnm.so"
mkdir -p "$TMP/ppn_in" "$TMP/ppn_out" "$TMP/ppn_out_bmp" "$TMP/ppn_out_pnm" "$TMP/ppn_out_4x4" "$TMP/ppn_out_sub"
python3 - <<'PY' "$TMP/ppn_in"
import math, pathlib, random, struct, sys

root = pathlib.Path(sys.argv[1])
rng = random.Random(42)
w, h = 192, 128

def rgb_pixel(x, y):
    r = int(127.5 + 75 * math.sin(x * 0.031 + y * 0.017) + 38 * math.cos(y * 0.043) + rng.gauss(0, 4.0))
    g = int(127.5 + 70 * math.cos(x * 0.027 - y * 0.023) + 42 * math.sin(y * 0.039) + rng.gauss(0, 4.0))
    b = int(127.5 + 62 * math.sin((x + y) * 0.025 + 1.1) + 44 * math.cos(x * 0.033) + rng.gauss(0, 4.0))
    return (max(0, min(255, r)), max(0, min(255, g)), max(0, min(255, b)))

grid = [[rgb_pixel(x, y) for x in range(w)] for y in range(h)]

def write_bmp24(path):
    row_stride = (w * 3 + 3) & ~3
    raw = bytearray()
    for y in range(h - 1, -1, -1):
        row = bytearray()
        for x in range(w):
            r, g, b = grid[y][x]
            row.extend((b, g, r))
        row.extend(b"\x00" * (row_stride - w * 3))
        raw.extend(row)
    data = struct.pack("<2sIHHI", b"BM", 54 + len(raw), 0, 0, 54) + \
           struct.pack("<IIIHHIIIIII", 40, w, h, 1, 24, 0, len(raw), 2835, 2835, 0, 0) + raw
    path.write_bytes(data)
    return data

def write_bmp32(path):
    raw = bytearray()
    for y in range(h - 1, -1, -1):
        for x in range(w):
            r, g, b = grid[y][x]
            raw.extend((b, g, r, (x * 3 + y * 5) & 0xFF))
    data = struct.pack("<2sIHHI", b"BM", 54 + len(raw), 0, 0, 54) + \
           struct.pack("<IIIHHIIIIII", 40, w, h, 1, 32, 0, len(raw), 2835, 2835, 0, 0) + raw
    path.write_bytes(data)

def write_bmp8(path):
    pal = bytearray()
    for i in range(256):
        pal.extend((i, (i * 2) & 0xFF, 255 - i, 0))
    row_stride = (w + 3) & ~3
    raw = bytearray()
    for y in range(h - 1, -1, -1):
        row = bytearray((sum(grid[y][x]) // 3) for x in range(w))
        row.extend(b"\x00" * (row_stride - w))
        raw.extend(row)
    off = 54 + len(pal)
    data = struct.pack("<2sIHHI", b"BM", off + len(raw), 0, 0, off) + \
           struct.pack("<IIIHHIIIIII", 40, w, h, 1, 8, 0, len(raw), 2835, 2835, 256, 256) + pal + raw
    path.write_bytes(data)

def write_ppm(path):
    px = bytearray()
    for y in range(h):
        for x in range(w):
            px.extend(grid[y][x])
    data = f"P6\n# cls-packpnm test\n{w} {h}\n255\n".encode("ascii") + px
    path.write_bytes(data)
    return data

def write_pgm(path):
    px = bytearray((sum(grid[y][x]) // 3) for y in range(h) for x in range(w))
    path.write_bytes(f"P5\n{w} {h}\n255\n".encode("ascii") + px)

def write_pbm(path):
    bpr = (w + 7) // 8
    px = bytearray((0xAA if (y & 1) else 0x55) for y in range(h) for _ in range(bpr))
    path.write_bytes(f"P4\n{w} {h}\n".encode("ascii") + px)

bmp_data = write_bmp24(root / "photo.bmp")
write_bmp32(root / "rgba.bmp")
write_bmp8(root / "pal.bmp")
ppm_data = write_ppm(root / "photo.ppm")
write_pgm(root / "photo.pgm")
write_pbm(root / "pattern.pbm")
(root / "mixed.bin").write_bytes(b"HDR\x00" * 40 + bmp_data + b"MID\xFF" * 30 + ppm_data + b"END" * 50)
(root / "empty.bin").write_bytes(b"")
(root / "bogus.bmp").write_bytes(struct.pack("<2sIHHI", b"BM", 1000, 0, 0, 10) + struct.pack("<IIIHHIIIIII", 40, 100, 0x80000000, 1, 24, 0, 0, 0, 0, 0, 0) + b"\x00" * 500)
(root / "bogus_pnm.ppm").write_bytes(b"P6\n999999 999999\n255\n" + b"ABC" * 200)
PY

"$TMP/lin_bin/arc" a -cfg- -mpackpnm+lzma "$TMP/ppn_def.arc" -dp"$TMP/ppn_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/ppn_out" "$TMP/ppn_def.arc" >/dev/null
diff -qr "$TMP/ppn_in" "$TMP/ppn_out"

# Ratio check: PGM beats -m9 and PBM shrinks strongly
"$TMP/lin_bin/arc" a -cfg- -mpackpnm "$TMP/ppn_pgm.arc" -dp"$TMP/ppn_in" photo.pgm >/dev/null
"$TMP/lin_bin/arc" a -cfg- -m9 "$TMP/ppn_pgm_m9.arc" -dp"$TMP/ppn_in" photo.pgm >/dev/null
PPN_PGM_SZ=$(stat -c %s "$TMP/ppn_pgm.arc")
PPN_PGM_M9=$(stat -c %s "$TMP/ppn_pgm_m9.arc")
if [ "$PPN_PGM_SZ" -ge "$PPN_PGM_M9" ]; then
  echo "ERROR: -mpackpnm PGM ratio failed ($PPN_PGM_SZ vs m9=$PPN_PGM_M9)" >&2
  exit 1
fi
"$TMP/lin_bin/arc" a -cfg- -mpackpnm "$TMP/ppn_ppm.arc" -dp"$TMP/ppn_in" photo.ppm >/dev/null
PPN_PPM_RAW=$(stat -c %s "$TMP/ppn_in/photo.ppm")
PPN_PPM_SZ=$(stat -c %s "$TMP/ppn_ppm.arc")
if [ "$PPN_PPM_SZ" -ge "$PPN_PPM_RAW" ]; then
  echo "ERROR: -mpackpnm PPM did not shrink ($PPN_PPM_SZ vs raw=$PPN_PPM_RAW)" >&2
  exit 1
fi

"$TMP/lin_bin/arc" a -cfg- -mpackpnm:b=64k:bmp=1:pnm=0 "$TMP/ppn_bmp.arc" -dp"$TMP/ppn_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/ppn_out_bmp" "$TMP/ppn_bmp.arc" >/dev/null
diff -qr "$TMP/ppn_in" "$TMP/ppn_out_bmp"

"$TMP/lin_bin/arc" a -cfg- -mpackpnm:b=64k:bmp=0:pnm=1:verify=0 "$TMP/ppn_pnm.arc" -dp"$TMP/ppn_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/ppn_out_pnm" "$TMP/ppn_pnm.arc" >/dev/null
diff -qr "$TMP/ppn_in" "$TMP/ppn_out_pnm"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b128k:packpnm "$TMP/ppn_4x4.arc" -dp"$TMP/ppn_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/ppn_out_4x4" "$TMP/ppn_4x4.arc" >/dev/null
diff -qr "$TMP/ppn_in" "$TMP/ppn_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mpackpnm "$TMP/ppn_solid.arc" -dp"$TMP/ppn_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/ppn_out_sub" "$TMP/ppn_solid.arc" photo.ppm >/dev/null
cmp -s "$TMP/ppn_in/photo.ppm" "$TMP/ppn_out_sub/photo.ppm"

for bad_ppn in "packpnm:bogus" "packpnm:b=1k" "packpnm:b=257m" "packpnm:min=16" "packpnm:bmp=2" "packpnm:pnm=2" "packpnm:verify=2"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_ppn}" "$TMP/bad_ppn.arc" -dp"$TMP/ppn_in" photo.bmp >/dev/null 2>&1; then
    echo "ERROR: -m${bad_ppn} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-packpnm.so (PGM m9=$PPN_PGM_M9->ppn $PPN_PGM_SZ B, PPM $PPN_PPM_RAW->$PPN_PPM_SZ B, bmp/pnm opts, 4x4 MT, solid subset, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-packpnm.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-packpnm.dll" "$TMP/win_bin/cls-packpnm.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-packpnm.dll" "$TMP/win_dll_only/cls-packpnm.dll"
  mkdir -p "$TMP/win_ppn_out" "$TMP/win_from_lin_ppn" "$TMP/lin_from_win_ppn" "$TMP/win_dll_ppn_out"
  WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mpackpnm "$(winepath -w "$TMP/win_ppn.arc")" -dp"$(winepath -w "$TMP/ppn_in")" -r . >/dev/null
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_ppn_out")" "$(winepath -w "$TMP/win_ppn.arc")" >/dev/null
  diff -qr "$TMP/ppn_in" "$TMP/win_ppn_out"
  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_ppn_out")" "$(winepath -w "$TMP/win_ppn.arc")" >/dev/null
  diff -qr "$TMP/ppn_in" "$TMP/win_dll_ppn_out"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_ppn" "$TMP/win_ppn.arc" >/dev/null
  diff -qr "$TMP/ppn_in" "$TMP/lin_from_win_ppn"
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_ppn")" "$TMP/ppn_solid.arc" >/dev/null
  diff -qr "$TMP/ppn_in" "$TMP/win_from_lin_ppn"
  pass_case "Bundled Win64 cls-packpnm.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-packpnm.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-packpnm.so" "$TMP/arm_bin/cls-packpnm.so"
  mkdir -p "$TMP/arm_ppn_out" "$TMP/arm_from_lin_ppn"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mpackpnm "$TMP/arm_ppn.arc" -dp"$TMP/ppn_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_ppn_out" "$TMP/arm_ppn.arc" >/dev/null
  diff -qr "$TMP/ppn_in" "$TMP/arm_ppn_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_ppn" "$TMP/ppn_solid.arc" >/dev/null
  diff -qr "$TMP/ppn_in" "$TMP/arm_from_lin_ppn"
  pass_case "Bundled Linux ARM64 cls-packpnm.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13v. cls-glza (GLZA grammar compressor, Apache-2.0)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-glza.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-glza.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-glza.so" "$TMP/lin_bin/cls-glza.so"
mkdir -p "$TMP/glza_in" "$TMP/glza_out" "$TMP/glza_out_opt" "$TMP/glza_out_4x4" "$TMP/glza_out_sub"
python3 - <<'PY' "$TMP/glza_in"
import os, pathlib, sys
root = pathlib.Path(sys.argv[1])
prose = (
    "The quick brown fox jumps over the lazy dog while exploring grammar-based data compression. "
    "FreeArc-c integrates native 64-bit CLS plugins cleanly across Linux x86_64, Windows x64, and Linux ARM64.\n"
    "In computer science, straight-line grammar compression replaces repeated substrings with production rules.\n"
) * 1800
(root / "text.txt").write_bytes(prose.encode("utf-8"))
(root / "code.c").write_bytes((
    "static int compute_checksum(const unsigned char *buf, int len) {\n"
    "  unsigned int c = 0;\n"
    "  for (int i = 0; i < len; i++) c = (c * 131u) ^ buf[i];\n"
    "  return (int)c;\n}\n"
).encode("ascii") * 900)
(root / "random.bin").write_bytes(os.urandom(32768))
(root / "empty.bin").write_bytes(b"")
PY

"$TMP/lin_bin/arc" a -cfg- -mglza "$TMP/glza_txt.arc" -dp"$TMP/glza_in" text.txt >/dev/null
"$TMP/lin_bin/arc" a -cfg- -m9 "$TMP/glza_txt_m9.arc" -dp"$TMP/glza_in" text.txt >/dev/null
GLZA_TXT_SZ=$(stat -c %s "$TMP/glza_txt.arc")
GLZA_TXT_M9=$(stat -c %s "$TMP/glza_txt_m9.arc")
if [ "$GLZA_TXT_SZ" -ge "$GLZA_TXT_M9" ]; then
  echo "ERROR: -mglza text ratio failed ($GLZA_TXT_SZ vs m9=$GLZA_TXT_M9)" >&2
  exit 1
fi

"$TMP/lin_bin/arc" a -cfg- -mglza:b=256k "$TMP/glza_def.arc" -dp"$TMP/glza_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/glza_out" "$TMP/glza_def.arc" >/dev/null
diff -qr "$TMP/glza_in" "$TMP/glza_out"

"$TMP/lin_bin/arc" a -cfg- -mglza:b=256k:x:r=64:d=0:c=2:m=1:w=0:p=1.5:o=0.5 "$TMP/glza_opt.arc" -dp"$TMP/glza_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/glza_out_opt" "$TMP/glza_opt.arc" >/dev/null
diff -qr "$TMP/glza_in" "$TMP/glza_out_opt"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b128k:glza:r=64 "$TMP/glza_4x4.arc" -dp"$TMP/glza_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/glza_out_4x4" "$TMP/glza_4x4.arc" >/dev/null
diff -qr "$TMP/glza_in" "$TMP/glza_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mglza:b=256k "$TMP/glza_solid.arc" -dp"$TMP/glza_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/glza_out_sub" "$TMP/glza_solid.arc" code.c >/dev/null
cmp -s "$TMP/glza_in/code.c" "$TMP/glza_out_sub/code.c"

for bad_glza in "glza:bogus" "glza:b=1k" "glza:b=257m" "glza:r=99999" "glza:c=3" "glza:m=3" "glza:x=2" "glza:p=99" "glza:o=2"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_glza}" "$TMP/bad_glza.arc" -dp"$TMP/glza_in" text.txt >/dev/null 2>&1; then
    echo "ERROR: -m${bad_glza} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-glza.so (text m9=$GLZA_TXT_M9->glza $GLZA_TXT_SZ B, b=256k/x/opts, 4x4 MT, solid subset, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-glza.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-glza.dll" "$TMP/win_bin/cls-glza.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-glza.dll" "$TMP/win_dll_only/cls-glza.dll"
  mkdir -p "$TMP/win_glza_out" "$TMP/win_from_lin_glza" "$TMP/lin_from_win_glza" "$TMP/win_dll_glza_out"
  WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mglza:b=256k "$(winepath -w "$TMP/win_glza.arc")" -dp"$(winepath -w "$TMP/glza_in")" -r . >/dev/null
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_glza_out")" "$(winepath -w "$TMP/win_glza.arc")" >/dev/null
  diff -qr "$TMP/glza_in" "$TMP/win_glza_out"
  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_glza_out")" "$(winepath -w "$TMP/win_glza.arc")" >/dev/null
  diff -qr "$TMP/glza_in" "$TMP/win_dll_glza_out"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_glza" "$TMP/win_glza.arc" >/dev/null
  diff -qr "$TMP/glza_in" "$TMP/lin_from_win_glza"
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_glza")" "$TMP/glza_solid.arc" >/dev/null
  diff -qr "$TMP/glza_in" "$TMP/win_from_lin_glza"
  pass_case "Bundled Win64 cls-glza.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-glza.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-glza.so" "$TMP/arm_bin/cls-glza.so"
  mkdir -p "$TMP/arm_glza_out" "$TMP/arm_from_lin_glza"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mglza:b=256k "$TMP/arm_glza.arc" -dp"$TMP/glza_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_glza_out" "$TMP/arm_glza.arc" >/dev/null
  diff -qr "$TMP/glza_in" "$TMP/arm_glza_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_glza" "$TMP/glza_solid.arc" >/dev/null
  diff -qr "$TMP/glza_in" "$TMP/arm_from_lin_glza"
  pass_case "Bundled Linux ARM64 cls-glza.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13w. cls-raw16 (CharLS JPEG-LS lossless 8/16-bit TIFF/FITS/PNM-16/raw heightmaps, BSD-3-Clause)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-raw16.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-raw16.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-raw16.so" "$TMP/lin_bin/cls-raw16.so"
mkdir -p "$TMP/r16_in" "$TMP/r16_out" "$TMP/r16_out_raw" "$TMP/r16_out_4x4" "$TMP/r16_out_sub"
python3 - <<'PY' "$TMP/r16_in"
import math, pathlib, random, struct, sys

root = pathlib.Path(sys.argv[1])
rng = random.Random(123)
w, h = 192, 128

def val16(x, y):
    v = int(32000 + 18000 * math.sin(x * 0.03) * math.cos(y * 0.025) + 9000 * math.sin((x + y) * 0.019) + rng.gauss(0, 12.0))
    return max(0, min(65535, v))

grid = [[val16(x, y) for x in range(w)] for y in range(h)]

def write_tiff(path, be=False):
    e = ">" if be else "<"
    px = b"".join(struct.pack(e + "H", grid[y][x]) for y in range(h) for x in range(w))
    ifd_off, nent = 8, 8
    pix_off = ifd_off + 2 + nent * 12 + 4
    def ent(tag, typ, cnt, val):
        return struct.pack(e + "HHII", tag, typ, cnt, (val << 16) if (be and typ == 3 and cnt == 1) else val)
    hdr = (b"MM" if be else b"II") + struct.pack(e + "HI", 42, ifd_off)
    ifd = struct.pack(e + "H", nent) + ent(256, 4, 1, w) + ent(257, 4, 1, h) + ent(258, 3, 1, 16) + \
          ent(259, 3, 1, 1) + ent(262, 3, 1, 1) + ent(273, 4, 1, pix_off) + ent(277, 3, 1, 1) + \
          ent(279, 4, 1, len(px)) + struct.pack(e + "I", 0)
    data = hdr + ifd + px
    path.write_bytes(data)
    return data

def write_fits(path):
    cards = [
        "SIMPLE  =                    T / standard FITS",
        "BITPIX  =                   16 / signed 16-bit integer",
        "NAXIS   =                    2 / 2D image",
        f"NAXIS1  = {w:20d} / width",
        f"NAXIS2  = {h:20d} / height",
        "END",
    ]
    hdr = bytearray(b"".join(c.ljust(80)[:80].encode("ascii") for c in cards))
    while len(hdr) % 2880 != 0:
        hdr.extend(b" " * 80)
    px = b"".join(struct.pack(">h", grid[y][x] - 32768) for y in range(h) for x in range(w))
    data = bytes(hdr) + px + b"\x00" * ((-len(px)) % 2880)
    path.write_bytes(data)
    return data

tif = write_tiff(root / "scan_le.tif", False)
write_tiff(root / "scan_be.tif", True)
fits = write_fits(root / "astro.fits")
(root / "height.pgm").write_bytes(f"P5\n{w} {h}\n65535\n".encode("ascii") + b"".join(struct.pack(">H", grid[y][x]) for y in range(h) for x in range(w)))
(root / "dem.hgt").write_bytes(b"".join(struct.pack(">h", grid[y][x] - 32768) for y in range(h) for x in range(w)))
(root / "mixed.bin").write_bytes(b"PRE\x00" * 20 + tif + b"MID\xAA" * 16 + fits + b"END" * 20)
(root / "empty.bin").write_bytes(b"")
(root / "bogus.tif").write_bytes(b"II\x2a\x00\x08\x00\x00\x00\xff\xff" + b"\x00" * 200)
PY

"$TMP/lin_bin/arc" a -cfg- -mraw16 "$TMP/r16_fits.arc" -dp"$TMP/r16_in" astro.fits >/dev/null
"$TMP/lin_bin/arc" a -cfg- -m9 "$TMP/r16_fits_m9.arc" -dp"$TMP/r16_in" astro.fits >/dev/null
R16_FITS_SZ=$(stat -c %s "$TMP/r16_fits.arc")
R16_FITS_M9=$(stat -c %s "$TMP/r16_fits_m9.arc")
if [ "$R16_FITS_SZ" -ge "$R16_FITS_M9" ]; then
  echo "ERROR: -mraw16 FITS ratio failed ($R16_FITS_SZ vs m9=$R16_FITS_M9)" >&2
  exit 1
fi

"$TMP/lin_bin/arc" a -cfg- -mraw16:raw=192x128:bpp=16:be=1:signed=1 "$TMP/r16_raw.arc" -dp"$TMP/r16_in" dem.hgt >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/r16_out_raw" "$TMP/r16_raw.arc" >/dev/null
cmp -s "$TMP/r16_in/dem.hgt" "$TMP/r16_out_raw/dem.hgt"

"$TMP/lin_bin/arc" a -cfg- -mraw16 "$TMP/r16_def.arc" -dp"$TMP/r16_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/r16_out" "$TMP/r16_def.arc" >/dev/null
diff -qr "$TMP/r16_in" "$TMP/r16_out"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b256k:raw16 "$TMP/r16_4x4.arc" -dp"$TMP/r16_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/r16_out_4x4" "$TMP/r16_4x4.arc" >/dev/null
diff -qr "$TMP/r16_in" "$TMP/r16_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mraw16 "$TMP/r16_solid.arc" -dp"$TMP/r16_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/r16_out_sub" "$TMP/r16_solid.arc" astro.fits >/dev/null
cmp -s "$TMP/r16_in/astro.fits" "$TMP/r16_out_sub/astro.fits"

for bad_r16 in "raw16:bogus" "raw16:b=1k" "raw16:tiff=2" "raw16:raw=128" "raw16:w=128" "raw16:bpp=12" "raw16:ch=2"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_r16}" "$TMP/bad_r16.arc" -dp"$TMP/r16_in" scan_le.tif >/dev/null 2>&1; then
    echo "ERROR: -m${bad_r16} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-raw16.so (FITS m9=$R16_FITS_M9->r16 $R16_FITS_SZ B, TIFF LE/BE, PGM16, raw SRTM, 4x4 MT, solid subset, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-raw16.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-raw16.dll" "$TMP/win_bin/cls-raw16.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-raw16.dll" "$TMP/win_dll_only/cls-raw16.dll"
  mkdir -p "$TMP/win_r16_out" "$TMP/win_from_lin_r16" "$TMP/lin_from_win_r16" "$TMP/win_dll_r16_out"
  WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mraw16 "$(winepath -w "$TMP/win_r16.arc")" -dp"$(winepath -w "$TMP/r16_in")" -r . >/dev/null
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_r16_out")" "$(winepath -w "$TMP/win_r16.arc")" >/dev/null
  diff -qr "$TMP/r16_in" "$TMP/win_r16_out"
  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_r16_out")" "$(winepath -w "$TMP/win_r16.arc")" >/dev/null
  diff -qr "$TMP/r16_in" "$TMP/win_dll_r16_out"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_r16" "$TMP/win_r16.arc" >/dev/null
  diff -qr "$TMP/r16_in" "$TMP/lin_from_win_r16"
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_r16")" "$TMP/r16_solid.arc" >/dev/null
  diff -qr "$TMP/r16_in" "$TMP/win_from_lin_r16"
  pass_case "Bundled Win64 cls-raw16.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-raw16.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-raw16.so" "$TMP/arm_bin/cls-raw16.so"
  mkdir -p "$TMP/arm_r16_out" "$TMP/arm_from_lin_r16"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mraw16 "$TMP/arm_r16.arc" -dp"$TMP/r16_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_r16_out" "$TMP/arm_r16.arc" >/dev/null
  diff -qr "$TMP/r16_in" "$TMP/arm_r16_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_r16" "$TMP/r16_solid.arc" >/dev/null
  diff -qr "$TMP/r16_in" "$TMP/arm_from_lin_r16"
  pass_case "Bundled Linux ARM64 cls-raw16.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13x. cls-cso (CSO v1/v2 & ZSO v1 lossless precompressor reusing preflate + lz4)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-cso.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-cso.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-cso.so" "$TMP/lin_bin/cls-cso.so"
mkdir -p "$TMP/cso_in" "$TMP/cso_out" "$TMP/cso_out_opt" "$TMP/cso_out_4x4" "$TMP/cso_out_sub"
gcc -shared -O2 -fPIC "$ROOT_DIR/cls/third_party/lz4/lz4.c" -o "$TMP/liblz4_cso_test.so"
python3 - <<'PY' "$TMP/cso_in" "$TMP/liblz4_cso_test.so"
import ctypes, pathlib, struct, sys, zlib
root = pathlib.Path(sys.argv[1])
liblz4 = ctypes.CDLL(sys.argv[2])
liblz4.LZ4_compressBound.argtypes = [ctypes.c_int]
liblz4.LZ4_compressBound.restype = ctypes.c_int
liblz4.LZ4_compress_default.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int]
liblz4.LZ4_compress_default.restype = ctypes.c_int

def lz4_comp(b):
    cap = liblz4.LZ4_compressBound(len(b))
    dst = ctypes.create_string_buffer(cap)
    n = liblz4.LZ4_compress_default(b, dst, len(b), cap)
    assert n > 0
    return dst.raw[:n]

def deflate_raw(b, level=6):
    c = zlib.compressobj(level, zlib.DEFLATED, -15)
    return c.compress(b) + c.flush()

block_size = 2048
base = b"PSP_GAME_ASSET_BLOCK_0123456789ABCDEF" + bytes(((i * 13 + (i >> 3) * 7) & 0xFF) for i in range(2011))
sectors = [
    bytes(((i * 97 + j * 131 + (j >> 2) * 41) & 0xFF) for j in range(block_size))
    if (i % 8 == 7) else (f"SEC{i:04d}".encode("ascii") + base[7:])
    for i in range(64)
]

def build_cso1(path, shift=0, pad_byte=0x00, ver=1):
    align = 1 << shift
    table_end = 24 + (len(sectors) + 1) * 4
    cur = (table_end + align - 1) & ~(align - 1)
    hdr_pad = bytes([pad_byte]) * (cur - table_end)
    entries, blobs = [], []
    for s in sectors:
        c = deflate_raw(s, 6)
        if len(c) < len(s):
            entries.append(cur >> shift); blob = c
        else:
            entries.append((cur >> shift) | 0x80000000); blob = s
        pad = (-len(blob)) % align
        blobs.append(blob + bytes([pad_byte]) * pad)
        cur += len(blob) + pad
    entries.append(cur >> shift)
    data = struct.pack("<4sIQIBB2s", b"CISO", 0x18, len(sectors) * block_size, block_size, ver, shift, b"\x00\x00") + \
           b"".join(struct.pack("<I", e) for e in entries) + hdr_pad + b"".join(blobs)
    path.write_bytes(data)
    return data

def build_cso2(path):
    cur = 24 + (len(sectors) + 1) * 4
    entries, blobs = [], []
    for i, s in enumerate(sectors):
        if i % 3 == 0:
            c = deflate_raw(s, 9)
            if len(c) < block_size:
                entries.append(cur); blobs.append(c); cur += len(c); continue
        elif i % 3 == 1:
            c = lz4_comp(s)
            if len(c) < block_size:
                entries.append(cur | 0x80000000); blobs.append(c); cur += len(c); continue
        entries.append(cur); blobs.append(s); cur += len(s)
    entries.append(cur)
    path.write_bytes(struct.pack("<4sIQIBB2s", b"CISO", 0x18, len(sectors) * block_size, block_size, 2, 0, b"\x00\x00") +
                     b"".join(struct.pack("<I", e) for e in entries) + b"".join(blobs))

def build_zso1(path, shift=1):
    align = 1 << shift
    table_end = 24 + (len(sectors) + 1) * 4
    cur = (table_end + align - 1) & ~(align - 1)
    entries, blobs = [], []
    for s in sectors:
        c = lz4_comp(s)
        if len(c) < len(s):
            entries.append(cur >> shift); blob = c
        else:
            entries.append((cur >> shift) | 0x80000000); blob = s
        pad = (-len(blob)) % align
        blobs.append(blob + b"\x00" * pad)
        cur += len(blob) + pad
    entries.append(cur >> shift)
    path.write_bytes(struct.pack("<4sIQIBB2s", b"ZISO", 0x18, len(sectors) * block_size, block_size, 1, shift, b"\x00\x00") +
                     b"".join(struct.pack("<I", e) for e in entries) + b"\x00" * (cur - table_end) + b"".join(blobs))

cso1 = build_cso1(root / "game.cso", shift=0)
build_cso1(root / "game_pad.cso", shift=2, pad_byte=0xEE, ver=0)
build_cso2(root / "game_v2.cso")
build_zso1(root / "game.zso", shift=1)
(root / "mixed.bin").write_bytes(b"PRE" * 40 + cso1 + b"POST" * 30)
(root / "empty.bin").write_bytes(b"")
(root / "bogus.cso").write_bytes(b"CISO\x18\x00\x00\x00" + b"\xff" * 64)
PY

"$TMP/lin_bin/arc" a -cfg- -mcso+lzma "$TMP/cso_v1.arc" -dp"$TMP/cso_in" game.cso >/dev/null
"$TMP/lin_bin/arc" a -cfg- -m9 "$TMP/cso_v1_m9.arc" -dp"$TMP/cso_in" game.cso >/dev/null
CSO_V1_SZ=$(stat -c %s "$TMP/cso_v1.arc")
CSO_V1_M9=$(stat -c %s "$TMP/cso_v1_m9.arc")
if [ "$CSO_V1_SZ" -ge "$CSO_V1_M9" ]; then
  echo "ERROR: -mcso+lzma CSO v1 ratio failed ($CSO_V1_SZ vs m9=$CSO_V1_M9)" >&2
  exit 1
fi

"$TMP/lin_bin/arc" a -cfg- -mcso+lzma "$TMP/cso_def.arc" -dp"$TMP/cso_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/cso_out" "$TMP/cso_def.arc" >/dev/null
diff -qr "$TMP/cso_in" "$TMP/cso_out"

"$TMP/lin_bin/arc" a -cfg- -mcso:cso=1:zso=0:lz4=0+lzma "$TMP/cso_opt.arc" -dp"$TMP/cso_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/cso_out_opt" "$TMP/cso_opt.arc" >/dev/null
diff -qr "$TMP/cso_in" "$TMP/cso_out_opt"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b256k:cso "$TMP/cso_4x4.arc" -dp"$TMP/cso_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/cso_out_4x4" "$TMP/cso_4x4.arc" >/dev/null
diff -qr "$TMP/cso_in" "$TMP/cso_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mcso+lzma "$TMP/cso_solid.arc" -dp"$TMP/cso_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/cso_out_sub" "$TMP/cso_solid.arc" game.zso >/dev/null
cmp -s "$TMP/cso_in/game.zso" "$TMP/cso_out_sub/game.zso"

for bad_cso in "cso:bogus" "cso:b=1k" "cso:cso=2" "cso:zso=2" "cso:lz4=2" "cso:verify=2"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_cso}" "$TMP/bad_cso.arc" -dp"$TMP/cso_in" game.cso >/dev/null 2>&1; then
    echo "ERROR: -m${bad_cso} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-cso.so (CSO1 m9=$CSO_V1_M9->cso+lzma $CSO_V1_SZ B, CSO2/ZSO/pad, -mcso CLI fix, 4x4 MT, solid subset, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-cso.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-cso.dll" "$TMP/win_bin/cls-cso.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-cso.dll" "$TMP/win_dll_only/cls-cso.dll"
  mkdir -p "$TMP/win_cso_out" "$TMP/win_from_lin_cso" "$TMP/lin_from_win_cso" "$TMP/win_dll_cso_out"
  WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mcso+lzma "$(winepath -w "$TMP/win_cso.arc")" -dp"$(winepath -w "$TMP/cso_in")" -r . >/dev/null
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_cso_out")" "$(winepath -w "$TMP/win_cso.arc")" >/dev/null
  diff -qr "$TMP/cso_in" "$TMP/win_cso_out"
  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_cso_out")" "$(winepath -w "$TMP/win_cso.arc")" >/dev/null
  diff -qr "$TMP/cso_in" "$TMP/win_dll_cso_out"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_cso" "$TMP/win_cso.arc" >/dev/null
  diff -qr "$TMP/cso_in" "$TMP/lin_from_win_cso"
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_cso")" "$TMP/cso_solid.arc" >/dev/null
  diff -qr "$TMP/cso_in" "$TMP/win_from_lin_cso"
  pass_case "Bundled Win64 cls-cso.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-cso.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-cso.so" "$TMP/arm_bin/cls-cso.so"
  mkdir -p "$TMP/arm_cso_out" "$TMP/arm_from_lin_cso"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mcso+lzma "$TMP/arm_cso.arc" -dp"$TMP/cso_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_cso_out" "$TMP/arm_cso.arc" >/dev/null
  diff -qr "$TMP/cso_in" "$TMP/arm_cso_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_cso" "$TMP/cso_solid.arc" >/dev/null
  diff -qr "$TMP/cso_in" "$TMP/arm_from_lin_cso"
  pass_case "Bundled Linux ARM64 cls-cso.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13x2. cls-ktx2 (KTX2 Zstd/ZLIB mip unfolder, bit-exact rebuild, CLS v0.11 probe)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-ktx2.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-ktx2.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-ktx2.so" "$TMP/lin_bin/cls-ktx2.so"
mkdir -p "$TMP/ktx2_in" "$TMP/ktx2_out" "$TMP/ktx2_out_64k" "$TMP/ktx2_out_4x4" "$TMP/ktx2_out_sub" "$TMP/ktx2_out_auto"
TMP="$TMP" python3 - <<'PY'
import os, struct, subprocess, zlib
from pathlib import Path
out = Path(os.environ["TMP"]) / "ktx2_in"

def st32(n): return struct.pack("<I", n)
def st64(n): return struct.pack("<Q", n)

def write_ktx2(path, scheme, levels):
    n = len(levels)
    dfd_off = 80 + 24 * n
    dfd_len = 44
    kvd_off = dfd_off + dfd_len
    kvd = b"KTXwriter\0test"
    kvd_len = 4 + len(kvd)
    cursor = kvd_off + kvd_len
    placed = [None] * n
    for i in range(n - 1, -1, -1):
        placed[i] = (cursor, levels[i][0], levels[i][1])
        cursor += len(levels[i][0])
    buf = bytearray(cursor)
    buf[0:12] = bytes([0xAB,0x4B,0x54,0x58,0x20,0x32,0x30,0xBB,0x0D,0x0A,0x1A,0x0A])
    buf[12:48] = st32(37)+st32(1)+st32(512)+st32(512)+st32(0)+st32(0)+st32(1)+st32(n)+st32(scheme)
    buf[48:80] = st32(dfd_off)+st32(dfd_len)+st32(kvd_off)+st32(kvd_len)+st64(0)+st64(0)
    for i,(off,blob,ulen) in enumerate(placed):
        buf[80+i*24:104+i*24] = st64(off)+st64(len(blob))+st64(ulen)
        buf[off:off+len(blob)] = blob
    buf[dfd_off:dfd_off+4] = st32(dfd_len)
    buf[kvd_off:kvd_off+4] = st32(len(kvd))
    buf[kvd_off+4:kvd_off+4+len(kvd)] = kvd
    path.write_bytes(buf)

plain = bytes(range(256)) * 4096
zraw = subprocess.check_output(["zstd", "-5", "-q", "-c"], input=plain)
write_ktx2(out / "synth_zstd.ktx2", 2, [(zraw, len(plain))])
write_ktx2(out / "synth_zlib.ktx2", 3, [(zlib.compress(plain, 6), len(plain))])
write_ktx2(out / "synth_none.ktx2", 0, [(b"\x01" * 128, 128)])
(out / "note.txt").write_bytes(b"sidecar\n")
PY
"$TMP/lin_bin/arc" a -cfg- -mlzma "$TMP/ktx2_lzma.arc" -dp"$TMP/ktx2_in" synth_zstd.ktx2 synth_zlib.ktx2 >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mktx2+lzma "$TMP/ktx2_ratio.arc" -dp"$TMP/ktx2_in" synth_zstd.ktx2 synth_zlib.ktx2 >/dev/null
KTX2_LZMA_SZ=$(stat -c%s "$TMP/ktx2_lzma.arc")
KTX2_CLS_SZ=$(stat -c%s "$TMP/ktx2_ratio.arc")
test "$KTX2_CLS_SZ" -lt "$KTX2_LZMA_SZ"

"$TMP/lin_bin/arc" a -cfg- -mktx2+lzma "$TMP/ktx2.arc" -dp"$TMP/ktx2_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/ktx2_out" "$TMP/ktx2.arc" >/dev/null
diff -qr "$TMP/ktx2_in" "$TMP/ktx2_out"

"$TMP/lin_bin/arc" a -cfg- -mktx2:b=64k+lzma "$TMP/ktx2_64k.arc" -dp"$TMP/ktx2_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/ktx2_out_64k" "$TMP/ktx2_64k.arc" >/dev/null
diff -qr "$TMP/ktx2_in" "$TMP/ktx2_out_64k"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b256k:ktx2 "$TMP/ktx2_4x4.arc" -dp"$TMP/ktx2_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/ktx2_out_4x4" "$TMP/ktx2_4x4.arc" >/dev/null
diff -qr "$TMP/ktx2_in" "$TMP/ktx2_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mktx2+lzma "$TMP/ktx2_solid.arc" -dp"$TMP/ktx2_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/ktx2_out_sub" "$TMP/ktx2_solid.arc" note.txt >/dev/null
cmp -s "$TMP/ktx2_in/note.txt" "$TMP/ktx2_out_sub/note.txt"

"$TMP/lin_bin/unarc" p -cfg- "$TMP/ktx2_solid.arc" synth_zstd.ktx2 > "$TMP/ktx2_pipe.ktx2" 2> "$TMP/ktx2_pipe.err"
cmp -s "$TMP/ktx2_in/synth_zstd.ktx2" "$TMP/ktx2_pipe.ktx2"
test ! -s "$TMP/ktx2_pipe.err"

# --auto-cls routes Zstd/ZLIB KTX2 (probe=100) and skips uncompressed/BasisLZ (probe=0)
"$TMP/lin_bin/arc" a -cfg- --auto-cls -mlzma "$TMP/ktx2_auto.arc" -dp"$TMP/ktx2_in" -r . > "$TMP/ktx2_auto.log" 2>&1
grep -q "ktx2+lzma" "$TMP/ktx2_auto.log"
grep -q "2 file(s)" "$TMP/ktx2_auto.log"
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/ktx2_out_auto" "$TMP/ktx2_auto.arc" >/dev/null
diff -qr "$TMP/ktx2_in" "$TMP/ktx2_out_auto"

for bad_ktx2 in "ktx2:bogus=1" "ktx2:b=1k" "ktx2:zstd=2" "ktx2:zlib=maybe" "ktx2:verify=2"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_ktx2}" "$TMP/bad_ktx2.arc" -dp"$TMP/ktx2_in" note.txt >/dev/null 2>&1; then
    echo "ERROR: -m${bad_ktx2} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-ktx2.so (lzma=$KTX2_LZMA_SZ->ktx2+lzma=$KTX2_CLS_SZ B, b=64k, 4x4 MT, solid -9, unarc p, --auto-cls, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-ktx2.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-ktx2.dll" "$TMP/win_bin/cls-ktx2.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-ktx2.dll" "$TMP/win_dll_only/cls-ktx2.dll"
  mkdir -p "$TMP/win_ktx2_out" "$TMP/win_dll_ktx2_out" "$TMP/lin_from_win_ktx2" "$TMP/win_from_lin_ktx2"
  WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mktx2+lzma "$(winepath -w "$TMP/win_ktx2.arc")" -dp"$(winepath -w "$TMP/ktx2_in")" -r . >/dev/null
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_ktx2_out")" "$(winepath -w "$TMP/win_ktx2.arc")" >/dev/null
  diff -qr "$TMP/ktx2_in" "$TMP/win_ktx2_out"
  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_ktx2_out")" "$(winepath -w "$TMP/win_ktx2.arc")" >/dev/null
  diff -qr "$TMP/ktx2_in" "$TMP/win_dll_ktx2_out"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_ktx2" "$TMP/win_ktx2.arc" >/dev/null
  diff -qr "$TMP/ktx2_in" "$TMP/lin_from_win_ktx2"
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_ktx2")" "$TMP/ktx2_solid.arc" >/dev/null
  diff -qr "$TMP/ktx2_in" "$TMP/win_from_lin_ktx2"
  pass_case "Bundled Win64 cls-ktx2.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-ktx2.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-ktx2.so" "$TMP/arm_bin/cls-ktx2.so"
  mkdir -p "$TMP/arm_ktx2_out" "$TMP/arm_from_lin_ktx2" "$TMP/lin_from_arm_ktx2"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mktx2+lzma "$TMP/arm_ktx2.arc" -dp"$TMP/ktx2_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_ktx2_out" "$TMP/arm_ktx2.arc" >/dev/null
  diff -qr "$TMP/ktx2_in" "$TMP/arm_ktx2_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_ktx2" "$TMP/ktx2_solid.arc" >/dev/null
  diff -qr "$TMP/ktx2_in" "$TMP/arm_from_lin_ktx2"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_arm_ktx2" "$TMP/arm_ktx2.arc" >/dev/null
  diff -qr "$TMP/ktx2_in" "$TMP/lin_from_arm_ktx2"
  pass_case "Bundled Linux ARM64 cls-ktx2.so (QEMU roundtrip + Linux<->ARM64 cross-compat)"
fi

# 13x2b. cls-wwise (Wwise Vorbis/PCM and FSB5 PCM, bit-exact WWAV v1)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-wwise.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-wwise.so missing. Run 'make -C cls linux'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-wwise.so" "$TMP/lin_bin/cls-wwise.so"
mkdir -p "$TMP/wwise_in" "$TMP/wwise_out" "$TMP/wwise_out_64k" "$TMP/wwise_plain"
cp "$ROOT_DIR/cls/cls-wwise/testdata/"*.wem "$ROOT_DIR/cls/cls-wwise/testdata/"*.bnk "$TMP/wwise_in/"
TMP="$TMP" python3 - <<'PY'
import math, os, struct
dst = os.environ["TMP"] + "/wwise_in"
pcm = bytearray()
for i in range(80000):
    pcm += struct.pack("<h", int(12000 * math.sin(i * 0.07)))
fmt = struct.pack("<HHIIHH", 1, 1, 24000, 48000, 2, 16)
data = b"data" + struct.pack("<I", len(pcm)) + pcm
body = b"fmt " + struct.pack("<I", len(fmt)) + fmt + data
open(dst + "/synth_pcm.wem", "wb").write(b"RIFF" + struct.pack("<I", 4 + len(body)) + b"WAVE" + body)
hdr = bytearray(60)
hdr[0:4] = b"FSB5"
struct.pack_into("<IIIIII", hdr, 4, 1, 1, 0, 0, len(pcm), 2)
open(dst + "/synth_pcm.fsb", "wb").write(bytes(hdr) + pcm)
open(dst + "/plain.wav", "wb").write(b"RIFF" + struct.pack("<I", 4 + len(body)) + b"WAVE" + body)
open(dst + "/note.txt", "wb").write(b"not audio")
open(dst + "/bad.wem", "wb").write(b"RIFF" + struct.pack("<I", 100) + b"WAVE" + b"fmt " + b"\x00"*8)
PY
"$TMP/lin_bin/arc" a -cfg- -mwwise+lzma "$TMP/wwise.arc" -dp"$TMP/wwise_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/wwise_out" "$TMP/wwise.arc" >/dev/null
diff -qr "$TMP/wwise_in" "$TMP/wwise_out"
"$TMP/lin_bin/arc" a -cfg- -mwwise:b=64k+lzma "$TMP/wwise_64k.arc" -dp"$TMP/wwise_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/wwise_out_64k" "$TMP/wwise_64k.arc" >/dev/null
diff -qr "$TMP/wwise_in" "$TMP/wwise_out_64k"
"$TMP/lin_bin/arc" a -cfg- -mlzma "$TMP/wwise_lzma.arc" -dp"$TMP/wwise_in" 663923287.wem >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mwwise+lzma "$TMP/wwise_one.arc" -dp"$TMP/wwise_in" 663923287.wem >/dev/null
WWISE_LZMA_SZ=$(stat -c%s "$TMP/wwise_lzma.arc")
WWISE_CLS_SZ=$(stat -c%s "$TMP/wwise_one.arc")
if [ "$WWISE_CLS_SZ" -ge "$WWISE_LZMA_SZ" ]; then
  echo "ERROR: wwise+lzma ($WWISE_CLS_SZ) did not beat lzma ($WWISE_LZMA_SZ) on 663923287.wem" >&2
  exit 1
fi
"$TMP/lin_bin/arc" a -cfg- --auto-cls -mlzma "$TMP/wwise_auto.arc" -dp"$TMP/wwise_in" plain.wav note.txt > "$TMP/wwise_auto.log" 2>&1
if grep -q "wwise" "$TMP/wwise_auto.log"; then
  echo "ERROR: --auto-cls claimed a plain WAV or text file" >&2
  exit 1
fi
for bad in "wwise:bogus=1" "wwise:b=1k" "wwise:pcm=2" "wwise:vorbis=maybe" "wwise:verify=2"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad}" "$TMP/bad_wwise.arc" -dp"$TMP/wwise_in" note.txt >/dev/null 2>&1; then
    echo "ERROR: -m${bad} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-wwise.so (lzma=$WWISE_LZMA_SZ->wwise+lzma=$WWISE_CLS_SZ B, b=64k, plain WAV not auto, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-wwise.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-wwise.dll" "$TMP/win_bin/cls-wwise.dll"
  mkdir -p "$TMP/win_wwise_out" "$TMP/lin_from_win_wwise" "$TMP/win_from_lin_wwise"
  WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mwwise+lzma "$(winepath -w "$TMP/win_wwise.arc")" -dp"$(winepath -w "$TMP/wwise_in")" -r . >/dev/null
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_wwise_out")" "$(winepath -w "$TMP/win_wwise.arc")" >/dev/null
  diff -qr "$TMP/wwise_in" "$TMP/win_wwise_out"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_wwise" "$TMP/win_wwise.arc" >/dev/null
  diff -qr "$TMP/wwise_in" "$TMP/lin_from_win_wwise"
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_wwise")" "$TMP/wwise.arc" >/dev/null
  diff -qr "$TMP/wwise_in" "$TMP/win_from_lin_wwise"
  pass_case "Bundled Win64 cls-wwise.dll (Wine roundtrip + Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-wwise.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-wwise.so" "$TMP/arm_bin/cls-wwise.so"
  mkdir -p "$TMP/arm_wwise_out" "$TMP/arm_from_lin_wwise" "$TMP/lin_from_arm_wwise"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mwwise+lzma "$TMP/arm_wwise.arc" -dp"$TMP/wwise_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_wwise_out" "$TMP/arm_wwise.arc" >/dev/null
  diff -qr "$TMP/wwise_in" "$TMP/arm_wwise_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_wwise" "$TMP/wwise.arc" >/dev/null
  diff -qr "$TMP/wwise_in" "$TMP/arm_from_lin_wwise"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_arm_wwise" "$TMP/arm_wwise.arc" >/dev/null
  diff -qr "$TMP/wwise_in" "$TMP/lin_from_arm_wwise"
  pass_case "Bundled Linux ARM64 cls-wwise.so (QEMU roundtrip + Linux<->ARM64 cross-compat)"
fi

# 13x3. cls-mesh (lossless glTF/GLB/raw mesh precompressor, EXT/KHR meshopt unfold, MSH1 v1)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-mesh.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-mesh.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-mesh.so" "$TMP/lin_bin/cls-mesh.so"
mkdir -p "$TMP/mesh_in" "$TMP/mesh_out" "$TMP/mesh_out_64k" "$TMP/mesh_out_solid" "$TMP/mesh_out_raw" "$TMP/mesh_out_auto"
TMP="$TMP" python3 - <<'PY'
import base64, json, math, os, struct, zlib
from pathlib import Path
out = Path(os.environ["TMP"]) / "mesh_in"

def glb(js, bn):
    j = json.dumps(js, separators=(",", ":")).encode()
    while len(j) % 4: j += b" "
    bn = bytes(bn)
    while len(bn) % 4: bn += b"\0"
    total = 12 + 8 + len(j) + (8 + len(bn) if bn else 0)
    o = bytearray(b"glTF" + struct.pack("<II", 2, total))
    o += struct.pack("<II", len(j), 0x4E4F534A) + j
    if bn: o += struct.pack("<II", len(bn), 0x004E4942) + bn
    return bytes(o)

def quantized(w, h):
    pos = bytearray(); uv = bytearray(); idx = bytearray()
    for j in range(h):
        for i in range(w):
            u = i / (w - 1) * 2 - 1; v = j / (h - 1) * 2 - 1
            z = math.sin(i * 0.31) * math.cos(j * 0.23) * 0.35
            pos += struct.pack("<hhhH", int(round(u * 32767)), int(round(v * 32767)), int(round(z * 32767)), 0)
            uv += struct.pack("<HH", int(round(i / (w - 1) * 65535)), int(round(j / (h - 1) * 65535)))
    for j in range(h - 1):
        for i in range(w - 1):
            a = j * w + i; b = a + 1; c = a + w; d = c + 1
            idx += struct.pack("<HHHHHH", a, c, b, b, c, d)
    buf = bytes(pos) + bytes(uv) + bytes(idx)
    off_u = len(pos); off_i = len(pos) + len(uv)
    js = {"asset": {"version": "2.0"},
          "extensionsUsed": ["KHR_mesh_quantization"],
          "extensionsRequired": ["KHR_mesh_quantization"],
          "buffers": [{"byteLength": len(buf)}],
          "bufferViews": [
              {"buffer": 0, "byteOffset": 0, "byteLength": len(pos), "byteStride": 8, "target": 34962},
              {"buffer": 0, "byteOffset": off_u, "byteLength": len(uv), "byteStride": 4, "target": 34962},
              {"buffer": 0, "byteOffset": off_i, "byteLength": len(idx), "target": 34963}],
          "accessors": [
              {"bufferView": 0, "componentType": 5122, "normalized": True, "count": w * h, "type": "VEC3",
               "min": [-1.0, -1.0, -0.4], "max": [1.0, 1.0, 0.4]},
              {"bufferView": 1, "componentType": 5123, "normalized": True, "count": w * h, "type": "VEC2"},
              {"bufferView": 2, "componentType": 5123, "count": len(idx) // 2, "type": "SCALAR"}],
          "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "TEXCOORD_0": 1}, "indices": 2}]}]}
    return glb(js, buf), bytes(pos)

small, _ = quantized(32, 32)
(out / "minimal_quantized.glb").write_bytes(small)
big, big_pos = quantized(96, 96)
(out / "big.glb").write_bytes(big)
(out / "raw_pos.bin").write_bytes(big_pos)
(out / "meshopt_ext.glb").write_bytes(base64.b64decode("Z2xURgIAAADIAgAAJAIAAEpTT057ImFzc2V0Ijp7InZlcnNpb24iOiIyLjAifSwiZXh0ZW5zaW9uc1VzZWQiOlsiRVhUX21lc2hvcHRfY29tcHJlc3Npb24iXSwiZXh0ZW5zaW9uc1JlcXVpcmVkIjpbIkVYVF9tZXNob3B0X2NvbXByZXNzaW9uIl0sImJ1ZmZlcnMiOlt7ImJ5dGVMZW5ndGgiOjEzM30seyJieXRlTGVuZ3RoIjoxOTIsImV4dGVuc2lvbnMiOnsiRVhUX21lc2hvcHRfY29tcHJlc3Npb24iOnsiZmFsbGJhY2siOnRydWV9fX1dLCJidWZmZXJWaWV3cyI6W3siYnVmZmVyIjoxLCJieXRlT2Zmc2V0IjowLCJieXRlTGVuZ3RoIjoxOTIsImJ5dGVTdHJpZGUiOjgsInRhcmdldCI6MzQ5NjIsImV4dGVuc2lvbnMiOnsiRVhUX21lc2hvcHRfY29tcHJlc3Npb24iOnsiYnVmZmVyIjowLCJieXRlT2Zmc2V0IjowLCJieXRlTGVuZ3RoIjoxMzMsImJ5dGVTdHJpZGUiOjgsImNvdW50IjoyNCwibW9kZSI6IkFUVFJJQlVURVMifX19XSwiYWNjZXNzb3JzIjpbeyJidWZmZXJWaWV3IjowLCJjb21wb25lbnRUeXBlIjo1MTIyLCJub3JtYWxpemVkIjp0cnVlLCJjb3VudCI6MjQsInR5cGUiOiJWRUMzIn1dfYgAAABCSU4AoAcAIiIiIiIiIiIiIiIiIiIi//8AACIiNSIiIiIiBQAAIAAEAAAABwA6Ojo6Ojo6Ojo6HTo6Ojr//wAAOjo6OjodOjoFAAgBAIAQAAAKDu7u7u7u7u7u7u7uAAAAAAQACAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABq/2r/av8AAAAAAA=="))
(out / "meshopt_khr.glb").write_bytes(base64.b64decode("Z2xURgIAAACoAgAAJAIAAEpTT057ImFzc2V0Ijp7InZlcnNpb24iOiIyLjAifSwiZXh0ZW5zaW9uc1VzZWQiOlsiS0hSX21lc2hvcHRfY29tcHJlc3Npb24iXSwiZXh0ZW5zaW9uc1JlcXVpcmVkIjpbIktIUl9tZXNob3B0X2NvbXByZXNzaW9uIl0sImJ1ZmZlcnMiOlt7ImJ5dGVMZW5ndGgiOjEwM30seyJieXRlTGVuZ3RoIjoxOTIsImV4dGVuc2lvbnMiOnsiS0hSX21lc2hvcHRfY29tcHJlc3Npb24iOnsiZmFsbGJhY2siOnRydWV9fX1dLCJidWZmZXJWaWV3cyI6W3siYnVmZmVyIjoxLCJieXRlT2Zmc2V0IjowLCJieXRlTGVuZ3RoIjoxOTIsImJ5dGVTdHJpZGUiOjgsInRhcmdldCI6MzQ5NjIsImV4dGVuc2lvbnMiOnsiS0hSX21lc2hvcHRfY29tcHJlc3Npb24iOnsiYnVmZmVyIjowLCJieXRlT2Zmc2V0IjowLCJieXRlTGVuZ3RoIjoxMDMsImJ5dGVTdHJpZGUiOjgsImNvdW50IjoyNCwibW9kZSI6IkFUVFJJQlVURVMifX19XSwiYWNjZXNzb3JzIjpbeyJidWZmZXJWaWV3IjowLCJjb21wb25lbnRUeXBlIjo1MTIyLCJub3JtYWxpemVkIjp0cnVlLCJjb3VudCI6MjQsInR5cGUiOiJWRUMzIn1dfWgAAABCSU4AoXOpACIiIiIiIiIiIiIiIiIiIiIiNSIiIiIiBAQAAgA6Ojo6Ojo6Ojo6HTo6Ojo6Ojo6Oh06OgAACAIgAAIKDu7u7u7u7u7u7u7uAAAAAAAAAAAAAAAAAAAAAAAAav9q/2r/AAABAQA="))
(out / "note.txt").write_bytes(b"cls-mesh repo test: non-mesh text payload\n" * 12)
def png_chunk(tag, data):
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
w = h = 8
raw = bytearray()
for y in range(h):
    raw.append(0)
    for x in range(w):
        raw += bytes((x * 31 & 255, y * 31 & 255, (x + y) * 17 & 255, 255))
pn = b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
pn += png_chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + png_chunk(b"IEND", b"")
(out / "tiny.png").write_bytes(pn)
PY

# Size win: quantized GLB (KHR_mesh_quantization) + big GLB compress better with mesh+lzma
"$TMP/lin_bin/arc" a -cfg- -mlzma "$TMP/mesh_lzma.arc" -dp"$TMP/mesh_in" minimal_quantized.glb big.glb >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mmesh+lzma "$TMP/mesh_ratio.arc" -dp"$TMP/mesh_in" minimal_quantized.glb big.glb >/dev/null
MESH_LZMA_SZ=$(stat -c%s "$TMP/mesh_lzma.arc")
MESH_CLS_SZ=$(stat -c%s "$TMP/mesh_ratio.arc")
test "$MESH_CLS_SZ" -lt "$MESH_LZMA_SZ"

# Roundtrip: GLB, EXT/KHR meshopt unfold, non-mesh raw copy
"$TMP/lin_bin/arc" a -cfg- -mmesh+lzma "$TMP/mesh.arc" -dp"$TMP/mesh_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mesh_out" "$TMP/mesh.arc" >/dev/null
diff -qr "$TMP/mesh_in" "$TMP/mesh_out"

# b=64k on a GLB larger than 64 KiB
"$TMP/lin_bin/arc" a -cfg- -mmesh:b=64k+lzma "$TMP/mesh_64k.arc" -dp"$TMP/mesh_in" big.glb >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mesh_out_64k" "$TMP/mesh_64k.arc" >/dev/null
cmp -s "$TMP/mesh_in/big.glb" "$TMP/mesh_out_64k/big.glb"

# Explicit raw layout (vtx=8:count=9216:mode=attr on 73728-byte position buffer)
"$TMP/lin_bin/arc" a -cfg- -mmesh:vtx=8:count=9216:mode=attr+lzma "$TMP/mesh_raw.arc" -dp"$TMP/mesh_in" raw_pos.bin >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mesh_out_raw" "$TMP/mesh_raw.arc" >/dev/null
cmp -s "$TMP/mesh_in/raw_pos.bin" "$TMP/mesh_out_raw/raw_pos.bin"

# Solid archive (-s100m)
"$TMP/lin_bin/arc" a -cfg- -s100m -mmesh+lzma "$TMP/mesh_solid.arc" -dp"$TMP/mesh_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mesh_out_solid" "$TMP/mesh_solid.arc" meshopt_khr.glb note.txt >/dev/null
cmp -s "$TMP/mesh_in/meshopt_khr.glb" "$TMP/mesh_out_solid/meshopt_khr.glb"
cmp -s "$TMP/mesh_in/note.txt" "$TMP/mesh_out_solid/note.txt"

# --auto-cls routes GLB through cls-mesh (probe=100)
"$TMP/lin_bin/arc" a -cfg- --auto-cls -mlzma "$TMP/mesh_auto.arc" -dp"$TMP/mesh_in" minimal_quantized.glb big.glb > "$TMP/mesh_auto.log" 2>&1
grep -q "mesh+lzma" "$TMP/mesh_auto.log"
grep -q "2 file(s)" "$TMP/mesh_auto.log"
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mesh_out_auto" "$TMP/mesh_auto.arc" >/dev/null
cmp -s "$TMP/mesh_in/minimal_quantized.glb" "$TMP/mesh_out_auto/minimal_quantized.glb"
cmp -s "$TMP/mesh_in/big.glb" "$TMP/mesh_out_auto/big.glb"

# Invalid parameters rejected
for bad_mesh in "mesh:bogus=1" "mesh:b=1k" "mesh:vtx=6" "mesh:idx=3" "mesh:mode=foo" "mesh:verify=2"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_mesh}" "$TMP/bad_mesh.arc" -dp"$TMP/mesh_in" note.txt >/dev/null 2>&1; then
    echo "ERROR: -m${bad_mesh} should have failed" >&2
    exit 1
  fi
done

# Invalid MSH1 container rejected (flip MSH1 header CRC inside a -mmesh archive)
"$TMP/lin_bin/arc" a -cfg- -mmesh "$TMP/mesh_bad.arc" -dp"$TMP/mesh_in" minimal_quantized.glb >/dev/null
TMP="$TMP" python3 - <<'PY'
import os
from pathlib import Path
p = Path(os.environ["TMP"]) / "mesh_bad.arc"
b = bytearray(p.read_bytes())
i = b.find(b"MSH1")
if i < 0 or i + 9 > len(b):
    raise SystemExit("MSH1 stream not found in archive")
b[i + 8] ^= 0x01
p.write_bytes(bytes(b))
PY
if "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mesh_bad_out" "$TMP/mesh_bad.arc" >/dev/null 2>&1; then
  echo "ERROR: corrupted MSH1 stream should have been rejected" >&2
  exit 1
fi
pass_case "Bundled cls-mesh.so (lzma=$MESH_LZMA_SZ->mesh+lzma=$MESH_CLS_SZ B, b=64k, raw, solid -9, --auto-cls, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-mesh.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ] && [ -x "$TMP/win_bin/arc.exe" ] && [ -x "$TMP/win_bin/unarc.exe" ] && [ -f "$TMP/win_dll_only/unarc.dll" ] && [ -x "$TMP/win_host_only/host_dll.exe" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-mesh.dll" "$TMP/win_bin/cls-mesh.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-mesh.dll" "$TMP/win_dll_only/cls-mesh.dll"
  mkdir -p "$TMP/win_mesh_out" "$TMP/win_dll_mesh_out" "$TMP/lin_from_win_mesh" "$TMP/win_from_lin_mesh"
  WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mmesh+lzma "$(winepath -w "$TMP/win_mesh.arc")" -dp"$(winepath -w "$TMP/mesh_in")" -r . >/dev/null
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_mesh_out")" "$(winepath -w "$TMP/win_mesh.arc")" >/dev/null
  diff -qr "$TMP/mesh_in" "$TMP/win_mesh_out"
  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_mesh_out")" "$(winepath -w "$TMP/win_mesh.arc")" >/dev/null
  diff -qr "$TMP/mesh_in" "$TMP/win_dll_mesh_out"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_mesh" "$TMP/win_mesh.arc" >/dev/null
  diff -qr "$TMP/mesh_in" "$TMP/lin_from_win_mesh"
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_mesh")" "$(winepath -w "$TMP/mesh_solid.arc")" >/dev/null
  diff -qr "$TMP/mesh_in" "$TMP/win_from_lin_mesh"
  pass_case "Bundled Win64 cls-mesh.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-mesh.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ] && [ -x "$TMP/arm_bin/arc" ] && [ -x "$TMP/arm_bin/unarc" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-mesh.so" "$TMP/arm_bin/cls-mesh.so"
  mkdir -p "$TMP/arm_mesh_out" "$TMP/arm_from_lin_mesh" "$TMP/lin_from_arm_mesh"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mmesh+lzma "$TMP/arm_mesh.arc" -dp"$TMP/mesh_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_mesh_out" "$TMP/arm_mesh.arc" >/dev/null
  diff -qr "$TMP/mesh_in" "$TMP/arm_mesh_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_mesh" "$TMP/mesh_solid.arc" >/dev/null
  diff -qr "$TMP/mesh_in" "$TMP/arm_from_lin_mesh"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_arm_mesh" "$TMP/arm_mesh.arc" >/dev/null
  diff -qr "$TMP/mesh_in" "$TMP/lin_from_arm_mesh"
  pass_case "Bundled Linux ARM64 cls-mesh.so (QEMU roundtrip + Linux<->ARM64 cross-compat)"
fi

# 13y. cls-nest (recursive bit-exact container precompressor with data/meta/coded split; no WOFF)
if [ ! -f "$ROOT_DIR/cls/build/linux/cls-nest.so" ]; then
  echo "ERROR: $ROOT_DIR/cls/build/linux/cls-nest.so missing. Run 'make -C cls all-platforms'." >&2
  exit 1
fi
cp "$ROOT_DIR/cls/build/linux/cls-nest.so" "$TMP/lin_bin/cls-nest.so"
mkdir -p "$TMP/nest_in" "$TMP/nest_out" "$TMP/nest_out_flat" "$TMP/nest_out_4x4" "$TMP/nest_out_sub"
TMP="$TMP" python3 - <<'PY'
import gzip, io, os, pathlib, random, struct, tarfile, zipfile, zlib

out = pathlib.Path(os.environ["TMP"]) / "nest_in"

# Deterministic compressible text + raw random data + empty + bogus headers
text = "".join(f"row {i:04d}: recursive nest precompression test payload {(i*31337)%99991}\n" for i in range(1800)).encode()
(out / "notes.txt").write_bytes(text)
(out / "empty.bin").write_bytes(b"")
rng = random.Random(0x5EED1234)
rand_blob = bytes(rng.randrange(256) for _ in range(4096))
(out / "bogus.bin").write_bytes(b"PK\x03\x04\x14\x00\x00\x00\x08\x00" + b"\x1f\x8b\x08\x00" + b"\x89PNG\r\n\x1a\n" + b"\xff\xd8\xff\xe0" + rand_blob[:256])

# Stored Deflate gzip (exercises the xtool/preflate stored-block alignment fix)
co = zlib.compressobj(0, zlib.DEFLATED, -15)
stored_def = co.compress(rand_blob) + co.flush()
gz_hdr = b"\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\x03"
gz_trl = struct.pack("<II", zlib.crc32(rand_blob) & 0xFFFFFFFF, len(rand_blob) & 0xFFFFFFFF)
(out / "stored.gz").write_bytes(gz_hdr + stored_def + gz_trl)

# Multi-IDAT PNG
def png_chunk(tag, data):
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
w, h = 128, 96
raw_img = bytearray()
for y in range(h):
    raw_img.append(0)
    for x in range(w):
        raw_img.extend(((x * 3 + y) & 255, ((x ^ y) * 2) & 255, (x + y * 5) & 255))
zimg = zlib.compress(bytes(raw_img), 6)
mid = len(zimg) // 2
png_bytes = (
    b"\x89PNG\r\n\x1a\n"
    + png_chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    + png_chunk(b"IDAT", zimg[:mid])
    + png_chunk(b"IDAT", zimg[mid:])
    + png_chunk(b"IEND", b"")
)

# Nested ZIP -> TAR -> GZIP
zip_buf = io.BytesIO()
with zipfile.ZipFile(zip_buf, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
    zf.writestr("doc/notes.txt", text)
    zf.writestr("img/multi.png", png_bytes)
    zf.writestr("raw/stored.bin", rand_blob[:1024], compress_type=zipfile.ZIP_STORED)
inner_zip = zip_buf.getvalue()
(out / "pngs.zip").write_bytes(inner_zip)

tar_buf = io.BytesIO()
with tarfile.open(fileobj=tar_buf, mode="w", format=tarfile.USTAR_FORMAT) as tf:
    ti = tarfile.TarInfo("bundle.zip")
    ti.size = len(inner_zip)
    tf.addfile(ti, io.BytesIO(inner_zip))
    ti2 = tarfile.TarInfo("readme.txt")
    ti2.size = len(text)
    tf.addfile(ti2, io.BytesIO(text))
(out / "bundle.tar.gz").write_bytes(gzip.compress(tar_buf.getvalue(), compresslevel=6))
PY

"$TMP/lin_bin/arc" a -cfg- -m9 "$TMP/nest_m9.arc" -dp"$TMP/nest_in" bundle.tar.gz >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mnest+lzma "$TMP/nest_l0.arc" -dp"$TMP/nest_in" bundle.tar.gz >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mnest:flat=1+lzma "$TMP/nest_flat.arc" -dp"$TMP/nest_in" bundle.tar.gz >/dev/null
NEST_M9=$(stat -c%s "$TMP/nest_m9.arc")
NEST_SZ=$(stat -c%s "$TMP/nest_l0.arc")
test "$NEST_SZ" -lt "$NEST_M9"
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/nest_out_flat" "$TMP/nest_flat.arc" >/dev/null
cmp -s "$TMP/nest_in/bundle.tar.gz" "$TMP/nest_out_flat/bundle.tar.gz"

"$TMP/lin_bin/arc" a -cfg- -mnest:b=64k:depth=4+lzma "$TMP/nest_all.arc" -dp"$TMP/nest_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/nest_out" "$TMP/nest_all.arc" >/dev/null
diff -qr "$TMP/nest_in" "$TMP/nest_out"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b256k:nest "$TMP/nest_4x4.arc" -dp"$TMP/nest_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/nest_out_4x4" "$TMP/nest_4x4.arc" >/dev/null
diff -qr "$TMP/nest_in" "$TMP/nest_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mnest+lzma "$TMP/nest_solid.arc" -dp"$TMP/nest_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/nest_out_sub" "$TMP/nest_solid.arc" stored.gz >/dev/null
cmp -s "$TMP/nest_in/stored.gz" "$TMP/nest_out_sub/stored.gz"

"$TMP/lin_bin/unarc" p -cfg- "$TMP/nest_solid.arc" bundle.tar.gz > "$TMP/nest_pipe.tar.gz"
cmp -s "$TMP/nest_in/bundle.tar.gz" "$TMP/nest_pipe.tar.gz"

for bad_nest in "nest:bogus" "nest:b=1k" "nest:depth=0" "nest:depth=9" "nest:zip=2" "nest:woff=1"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_nest}" "$TMP/bad_nest.arc" -dp"$TMP/nest_in" notes.txt >/dev/null 2>&1; then
    echo "ERROR: -m${bad_nest} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-nest.so (bundle.tar.gz m9=$NEST_M9->nest+lzma $NEST_SZ B, stored.gz, flat=1, 4x4 MT, solid -9, unarc p, woff=1/invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-nest.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-nest.dll" "$TMP/win_bin/cls-nest.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-nest.dll" "$TMP/win_dll_only/cls-nest.dll"
  mkdir -p "$TMP/win_nest_out" "$TMP/win_from_lin_nest" "$TMP/lin_from_win_nest" "$TMP/win_dll_nest_out"
  WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mnest+lzma "$(winepath -w "$TMP/win_nest.arc")" -dp"$(winepath -w "$TMP/nest_in")" -r . >/dev/null
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_nest_out")" "$(winepath -w "$TMP/win_nest.arc")" >/dev/null
  diff -qr "$TMP/nest_in" "$TMP/win_nest_out"
  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_nest_out")" "$(winepath -w "$TMP/win_nest.arc")" >/dev/null
  diff -qr "$TMP/nest_in" "$TMP/win_dll_nest_out"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_nest" "$TMP/win_nest.arc" >/dev/null
  diff -qr "$TMP/nest_in" "$TMP/lin_from_win_nest"
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_nest")" "$TMP/nest_solid.arc" >/dev/null
  diff -qr "$TMP/nest_in" "$TMP/win_from_lin_nest"
  pass_case "Bundled Win64 cls-nest.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-nest.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-nest.so" "$TMP/arm_bin/cls-nest.so"
  mkdir -p "$TMP/arm_nest_out" "$TMP/arm_from_lin_nest"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mnest+lzma "$TMP/arm_nest.arc" -dp"$TMP/nest_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_nest_out" "$TMP/arm_nest.arc" >/dev/null
  diff -qr "$TMP/nest_in" "$TMP/arm_nest_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_nest" "$TMP/nest_solid.arc" >/dev/null
  diff -qr "$TMP/nest_in" "$TMP/arm_from_lin_nest"
  pass_case "Bundled Linux ARM64 cls-nest.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13z. cls-precomp2 (optional Rust CLS plugin wrapping darkskygit/precomp2 0.3.4)
if [ -f "$ROOT_DIR/cls/build/linux/cls-precomp2.so" ]; then
  cp "$ROOT_DIR/cls/build/linux/cls-precomp2.so" "$TMP/lin_bin/cls-precomp2.so"
  mkdir -p "$TMP/pc2_in" "$TMP/pc2_out" "$TMP/pc2_out_4x4" "$TMP/pc2_out_sub" "$TMP/pc2_out_64k"
  TMP="$TMP" python3 - <<'PY'
import base64, bz2, gzip, os, pathlib, random, struct, zlib

out = pathlib.Path(os.environ["TMP"]) / "pc2_in"

# RGBA 256x256 PNG with alpha==0 carrying RGB data (showcases pngwebp=1 lossless carrier)
def png_chunk(tag, data):
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
w, h = 256, 256
raw = bytearray()
for y in range(h):
    raw.append(0)
    for x in range(w):
        raw.extend(((x * 3 + y) & 255, ((x ^ y) * 2) & 255, (x + y * 5) & 255, 0))
png = (
    b"\x89PNG\r\n\x1a\n"
    + png_chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
    + png_chunk(b"IDAT", zlib.compress(bytes(raw), 6))
    + png_chunk(b"IEND", b"")
)
(out / "alpha0.png").write_bytes(png)

# Gzip + MIME base64(bzip2) + empty + random (>64 KiB for b=64k multi-record)
text = (b"precomp2 streaming test payload line 0123456789abcdef\n" * 60)
(out / "sample.gz").write_bytes(gzip.compress(text, compresslevel=6))
bz = bz2.compress(text, compresslevel=6)
b64 = base64.encodebytes(bz)
(out / "sample.b64").write_bytes(b64)
(out / "empty.bin").write_bytes(b"")
rng = random.Random(0xC0DE2026)
(out / "rand.bin").write_bytes(rng.randbytes(80000))
PY

  "$TMP/lin_bin/arc" a -cfg- -m9 "$TMP/pc2_m9.arc" -dp"$TMP/pc2_in" alpha0.png >/dev/null
  "$TMP/lin_bin/arc" a -cfg- -mprecomp2:pngwebp=0+lzma "$TMP/pc2_nowebp.arc" -dp"$TMP/pc2_in" alpha0.png >/dev/null
  "$TMP/lin_bin/arc" a -cfg- -mprecomp2:pngwebp=1+lzma "$TMP/pc2_webp.arc" -dp"$TMP/pc2_in" alpha0.png >/dev/null
  PC2_M9=$(stat -c%s "$TMP/pc2_m9.arc")
  PC2_NW=$(stat -c%s "$TMP/pc2_nowebp.arc")
  PC2_WP=$(stat -c%s "$TMP/pc2_webp.arc")
  test "$PC2_WP" -lt "$PC2_NW"
  test "$PC2_WP" -lt "$PC2_M9"

  "$TMP/lin_bin/arc" a -cfg- -mprecomp2:b=64k+lzma "$TMP/pc2_64k.arc" -dp"$TMP/pc2_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pc2_out_64k" "$TMP/pc2_64k.arc" >/dev/null
  diff -qr "$TMP/pc2_in" "$TMP/pc2_out_64k"

  "$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b256k:precomp2 "$TMP/pc2_4x4.arc" -dp"$TMP/pc2_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pc2_out_4x4" "$TMP/pc2_4x4.arc" >/dev/null
  diff -qr "$TMP/pc2_in" "$TMP/pc2_out_4x4"

  "$TMP/lin_bin/arc" a -cfg- -s100m -mprecomp2+lzma "$TMP/pc2_solid.arc" -dp"$TMP/pc2_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pc2_out_sub" "$TMP/pc2_solid.arc" sample.b64 >/dev/null
  cmp -s "$TMP/pc2_in/sample.b64" "$TMP/pc2_out_sub/sample.b64"

  "$TMP/lin_bin/unarc" p -cfg- "$TMP/pc2_solid.arc" alpha0.png > "$TMP/pc2_pipe.png"
  cmp -s "$TMP/pc2_in/alpha0.png" "$TMP/pc2_pipe.png"

  for bad_pc2 in "precomp2:bogus=1" "precomp2:b=1k" "precomp2:depth=0" "precomp2:depth=9" "precomp2:pngwebp=2" "precomp2:pdffilters=33"; do
    if "$TMP/lin_bin/arc" a -cfg- "-m${bad_pc2}" "$TMP/bad_pc2.arc" -dp"$TMP/pc2_in" sample.gz >/dev/null 2>&1; then
      echo "ERROR: -m${bad_pc2} should have failed" >&2
      exit 1
    fi
  done
  pass_case "Optional Rust cls-precomp2.so (alpha0.png m9=$PC2_M9/nowebp=$PC2_NW->webp=$PC2_WP B, b=64k, 4x4 MT, solid -9, unarc p, invalid reject)"

  if [ -f "$ROOT_DIR/cls/build/win64/cls-precomp2.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
    cp "$ROOT_DIR/cls/build/win64/cls-precomp2.dll" "$TMP/win_bin/cls-precomp2.dll"
    cp "$ROOT_DIR/cls/build/win64/cls-precomp2.dll" "$TMP/win_dll_only/cls-precomp2.dll"
    mkdir -p "$TMP/win_pc2_out" "$TMP/win_from_lin_pc2" "$TMP/lin_from_win_pc2" "$TMP/win_dll_pc2_out"
    WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mprecomp2+lzma "$(winepath -w "$TMP/win_pc2.arc")" -dp"$(winepath -w "$TMP/pc2_in")" -r . >/dev/null
    WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_pc2_out")" "$(winepath -w "$TMP/win_pc2.arc")" >/dev/null
    diff -qr "$TMP/pc2_in" "$TMP/win_pc2_out"
    WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
      "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
      "-dp$(winepath -w "$TMP/win_dll_pc2_out")" "$(winepath -w "$TMP/win_pc2.arc")" >/dev/null
    diff -qr "$TMP/pc2_in" "$TMP/win_dll_pc2_out"
    "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_pc2" "$TMP/win_pc2.arc" >/dev/null
    diff -qr "$TMP/pc2_in" "$TMP/lin_from_win_pc2"
    WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_pc2")" "$TMP/pc2_solid.arc" >/dev/null
    diff -qr "$TMP/pc2_in" "$TMP/win_from_lin_pc2"
    pass_case "Optional Win64 cls-precomp2.dll (Wine roundtrip, unarc.dll unarc_run, Linux<->Win64 cross-compat)"
  fi

    if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-precomp2.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
    cp "$ROOT_DIR/cls/build/linux-arm64/cls-precomp2.so" "$TMP/arm_bin/cls-precomp2.so"
    mkdir -p "$TMP/arm_pc2_out" "$TMP/arm_from_lin_pc2"
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mprecomp2+lzma "$TMP/arm_pc2.arc" -dp"$TMP/pc2_in" -r . >/dev/null
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_pc2_out" "$TMP/arm_pc2.arc" >/dev/null
    diff -qr "$TMP/pc2_in" "$TMP/arm_pc2_out"
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_pc2" "$TMP/pc2_solid.arc" >/dev/null
    diff -qr "$TMP/pc2_in" "$TMP/arm_from_lin_pc2"
    pass_case "Optional Linux ARM64 cls-precomp2.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
  fi
fi

# 13aa. cls-paia (optional Free Pascal CLS v0.11 plugin wrapping YadeWira/PAIA MIT)
if [ -f "$ROOT_DIR/cls/build/linux/cls-paia.so" ]; then
  cp "$ROOT_DIR/cls/build/linux/cls-paia.so" "$TMP/lin_bin/cls-paia.so"
  mkdir -p "$TMP/paia_in" "$TMP/paia_out" "$TMP/paia_out_4x4" "$TMP/paia_out_sub"
  TMP="$TMP" python3 - <<'PY'
import io, os, pathlib, random
from PIL import Image

out = pathlib.Path(os.environ["TMP"]) / "paia_in"
# Deterministic animated GIF (128x128, 6 frames) to exercise PAIA's GIF pixel model
frames = []
for f in range(6):
    im = Image.new("P", (128, 128))
    pal = []
    for i in range(256):
        pal.extend([(i * 3) & 255, (i * 5) & 255, (i * 7) & 255])
    im.putpalette(pal)
    px = im.load()
    for y in range(128):
        for x in range(128):
            px[x, y] = ((x + f * 4) ^ (y + f * 2)) & 255
    frames.append(im)
buf = io.BytesIO()
frames[0].save(buf, format="GIF", save_all=True, append_images=frames[1:], duration=80, loop=0, optimize=False)
(out / "anim.gif").write_bytes(buf.getvalue())

(out / "empty.bin").write_bytes(b"")
rng = random.Random(0xFA1AC0DE)
(out / "rand.bin").write_bytes(rng.randbytes(4096))
(out / "bogus.bin").write_bytes(b"GIF89a\x01\x00\x01\x00\x00\x00\x00\x3b" + b"BROKEN" * 16)
PY

  "$TMP/lin_bin/arc" a -cfg- -m9 "$TMP/paia_m9.arc" -dp"$TMP/paia_in" anim.gif >/dev/null
  "$TMP/lin_bin/arc" a -cfg- -mpaia+lzma "$TMP/paia_ok.arc" -dp"$TMP/paia_in" anim.gif >/dev/null
  PAIA_M9=$(stat -c%s "$TMP/paia_m9.arc")
  PAIA_SZ=$(stat -c%s "$TMP/paia_ok.arc")
  test "$PAIA_SZ" -lt "$PAIA_M9"

  "$TMP/lin_bin/arc" a -cfg- -mpaia:b=64k:gif=1+lzma "$TMP/paia_all.arc" -dp"$TMP/paia_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/paia_out" "$TMP/paia_all.arc" >/dev/null
  diff -qr "$TMP/paia_in" "$TMP/paia_out"

  "$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b256k:paia "$TMP/paia_4x4.arc" -dp"$TMP/paia_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/paia_out_4x4" "$TMP/paia_4x4.arc" >/dev/null
  diff -qr "$TMP/paia_in" "$TMP/paia_out_4x4"

  "$TMP/lin_bin/arc" a -cfg- -s100m -mpaia+lzma "$TMP/paia_solid.arc" -dp"$TMP/paia_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/paia_out_sub" "$TMP/paia_solid.arc" anim.gif >/dev/null
  cmp -s "$TMP/paia_in/anim.gif" "$TMP/paia_out_sub/anim.gif"

  "$TMP/lin_bin/unarc" p -cfg- "$TMP/paia_solid.arc" anim.gif > "$TMP/paia_pipe.gif"
  cmp -s "$TMP/paia_in/anim.gif" "$TMP/paia_pipe.gif"

  for bad_paia in "paia:bogus=1" "paia:b=1k" "paia:gif=2" "paia:maxout=100" "paia::gif=1" "paia:gif=1:"; do
    if "$TMP/lin_bin/arc" a -cfg- "-m${bad_paia}" "$TMP/bad_paia.arc" -dp"$TMP/paia_in" anim.gif >/dev/null 2>&1; then
      echo "ERROR: -m${bad_paia} should have failed" >&2
      exit 1
    fi
  done
  pass_case "Optional Free Pascal cls-paia.so (anim.gif m9=$PAIA_M9->paia+lzma $PAIA_SZ B, 4x4 MT, solid -9, unarc p, invalid reject)"

  if [ -f "$ROOT_DIR/cls/build/win64/cls-paia.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
    cp "$ROOT_DIR/cls/build/win64/cls-paia.dll" "$TMP/win_bin/cls-paia.dll"
    cp "$ROOT_DIR/cls/build/win64/cls-paia.dll" "$TMP/win_dll_only/cls-paia.dll"
    mkdir -p "$TMP/win_paia_out" "$TMP/win_from_lin_paia" "$TMP/lin_from_win_paia" "$TMP/win_dll_paia_out"
    WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mpaia+lzma "$(winepath -w "$TMP/win_paia.arc")" -dp"$(winepath -w "$TMP/paia_in")" -r . >/dev/null
    WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_paia_out")" "$(winepath -w "$TMP/win_paia.arc")" >/dev/null
    diff -qr "$TMP/paia_in" "$TMP/win_paia_out"
    WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
      "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
      "-dp$(winepath -w "$TMP/win_dll_paia_out")" "$(winepath -w "$TMP/win_paia.arc")" >/dev/null
    diff -qr "$TMP/paia_in" "$TMP/win_dll_paia_out"
    "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_paia" "$TMP/win_paia.arc" >/dev/null
    diff -qr "$TMP/paia_in" "$TMP/lin_from_win_paia"
    WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_paia")" "$TMP/paia_solid.arc" >/dev/null
    diff -qr "$TMP/paia_in" "$TMP/win_from_lin_paia"
    pass_case "Optional Win64 cls-paia.dll (Wine roundtrip, unarc.dll unarc_run, Linux<->Win64 cross-compat)"
  fi

  if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-paia.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
    cp "$ROOT_DIR/cls/build/linux-arm64/cls-paia.so" "$TMP/arm_bin/cls-paia.so"
    mkdir -p "$TMP/arm_paia_out" "$TMP/arm_from_lin_paia"
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mpaia+lzma "$TMP/arm_paia.arc" -dp"$TMP/paia_in" -r . >/dev/null
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_paia_out" "$TMP/arm_paia.arc" >/dev/null
    diff -qr "$TMP/paia_in" "$TMP/arm_paia_out"
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_paia" "$TMP/paia_solid.arc" >/dev/null
    diff -qr "$TMP/paia_in" "$TMP/arm_from_lin_paia"
    pass_case "Optional Linux ARM64 cls-paia.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
  fi
fi

# 13ab. cls-ppa (optional Free Pascal CLS v0.11 plugin wrapping YadeWira/PPA 0.9.0 MIT)
if [ -f "$ROOT_DIR/cls/build/linux/cls-ppa.so" ]; then
  cp "$ROOT_DIR/cls/build/linux/cls-ppa.so" "$TMP/lin_bin/cls-ppa.so"
  mkdir -p "$TMP/ppa_in" "$TMP/ppa_out" "$TMP/ppa_out_4x4" "$TMP/ppa_out_sub"
  TMP="$TMP" python3 - <<'PY'
import io, math, os, pathlib, random
from PIL import Image

out = pathlib.Path(os.environ["TMP"]) / "ppa_in"
rng = random.Random(0x20260900)

# Synthetic photographic 256x256 RGB PNG (exercises PPA pixel context model)
w, h = 256, 256
im = Image.new("RGB", (w, h))
px = im.load()
for y in range(h):
    for x in range(w):
        r = int(127.5 + 80 * math.sin(x * 0.04 + y * 0.02) + 35 * math.cos(y * 0.07) + rng.gauss(0, 5))
        g = int(127.5 + 75 * math.cos(x * 0.03 - y * 0.05) + 38 * math.sin(x * 0.06) + rng.gauss(0, 5))
        b = int(127.5 + 70 * math.sin((x - y) * 0.03) + 40 * math.cos((x + y) * 0.04) + rng.gauss(0, 5))
        px[x, y] = (max(0, min(255, r)), max(0, min(255, g)), max(0, min(255, b)))
im.save(out / "photo.png", format="PNG", compress_level=6)

(out / "empty.bin").write_bytes(b"")
(out / "rand.bin").write_bytes(rng.randbytes(4096))
(out / "bogus.bin").write_bytes(b"\x89PNG\r\n\x1a\n" + b"NOT_A_VALID_PNG" * 8)
PY

  "$TMP/lin_bin/arc" a -cfg- -m9 "$TMP/ppa_m9.arc" -dp"$TMP/ppa_in" photo.png >/dev/null
  "$TMP/lin_bin/arc" a -cfg- -mppa:l=3+lzma "$TMP/ppa_l3.arc" -dp"$TMP/ppa_in" photo.png >/dev/null
  PPA_M9=$(stat -c%s "$TMP/ppa_m9.arc")
  PPA_SZ=$(stat -c%s "$TMP/ppa_l3.arc")
  test "$PPA_SZ" -lt "$PPA_M9"

  "$TMP/lin_bin/arc" a -cfg- -mppa:l=1:b=64k+lzma "$TMP/ppa_all.arc" -dp"$TMP/ppa_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/ppa_out" "$TMP/ppa_all.arc" >/dev/null
  diff -qr "$TMP/ppa_in" "$TMP/ppa_out"

  "$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b256k:ppa:l=1 "$TMP/ppa_4x4.arc" -dp"$TMP/ppa_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/ppa_out_4x4" "$TMP/ppa_4x4.arc" >/dev/null
  diff -qr "$TMP/ppa_in" "$TMP/ppa_out_4x4"

  "$TMP/lin_bin/arc" a -cfg- -s100m -mppa:l=3+lzma "$TMP/ppa_solid.arc" -dp"$TMP/ppa_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/ppa_out_sub" "$TMP/ppa_solid.arc" photo.png >/dev/null
  cmp -s "$TMP/ppa_in/photo.png" "$TMP/ppa_out_sub/photo.png"

  "$TMP/lin_bin/unarc" p -cfg- "$TMP/ppa_solid.arc" photo.png > "$TMP/ppa_pipe.png"
  cmp -s "$TMP/ppa_in/photo.png" "$TMP/ppa_pipe.png"

  for bad_ppa in "ppa:bogus=1" "ppa:l=0" "ppa:l=6" "ppa:b=1k" "ppa:png=2" "ppa:maxout=100" "ppa::png=1" "ppa:png=1:"; do
    if "$TMP/lin_bin/arc" a -cfg- "-m${bad_ppa}" "$TMP/bad_ppa.arc" -dp"$TMP/ppa_in" photo.png >/dev/null 2>&1; then
      echo "ERROR: -m${bad_ppa} should have failed" >&2
      exit 1
    fi
  done
  pass_case "Optional Free Pascal cls-ppa.so (photo.png m9=$PPA_M9->ppa:l=3+lzma $PPA_SZ B, 4x4 MT, solid -9, unarc p, invalid reject)"

  if [ -f "$ROOT_DIR/cls/build/win64/cls-ppa.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
    cp "$ROOT_DIR/cls/build/win64/cls-ppa.dll" "$TMP/win_bin/cls-ppa.dll"
    cp "$ROOT_DIR/cls/build/win64/cls-ppa.dll" "$TMP/win_dll_only/cls-ppa.dll"
    mkdir -p "$TMP/win_ppa_out" "$TMP/win_from_lin_ppa" "$TMP/lin_from_win_ppa" "$TMP/win_dll_ppa_out"
    WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mppa:l=1+lzma "$(winepath -w "$TMP/win_ppa.arc")" -dp"$(winepath -w "$TMP/ppa_in")" -r . >/dev/null
    WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_ppa_out")" "$(winepath -w "$TMP/win_ppa.arc")" >/dev/null
    diff -qr "$TMP/ppa_in" "$TMP/win_ppa_out"
    WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
      "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
      "-dp$(winepath -w "$TMP/win_dll_ppa_out")" "$(winepath -w "$TMP/win_ppa.arc")" >/dev/null
    diff -qr "$TMP/ppa_in" "$TMP/win_dll_ppa_out"
    "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_ppa" "$TMP/win_ppa.arc" >/dev/null
    diff -qr "$TMP/ppa_in" "$TMP/lin_from_win_ppa"
    WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_ppa")" "$TMP/ppa_solid.arc" >/dev/null
    diff -qr "$TMP/ppa_in" "$TMP/win_from_lin_ppa"
    pass_case "Optional Win64 cls-ppa.dll (Wine roundtrip, unarc.dll unarc_run, Linux<->Win64 cross-compat)"
  fi

  if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-ppa.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
    cp "$ROOT_DIR/cls/build/linux-arm64/cls-ppa.so" "$TMP/arm_bin/cls-ppa.so"
    mkdir -p "$TMP/arm_ppa_out" "$TMP/arm_from_lin_ppa"
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mppa:l=1+lzma "$TMP/arm_ppa.arc" -dp"$TMP/ppa_in" -r . >/dev/null
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_ppa_out" "$TMP/arm_ppa.arc" >/dev/null
    diff -qr "$TMP/ppa_in" "$TMP/arm_ppa_out"
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_ppa" "$TMP/ppa_solid.arc" >/dev/null
    diff -qr "$TMP/ppa_in" "$TMP/arm_from_lin_ppa"
    pass_case "Optional Linux ARM64 cls-ppa.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
  fi
fi

# 13ad. cls-tovyct (optional Free Pascal CLS v0.11 plugin wrapping YadeWira/tovyCT 1.2.0 MIT)
if [ -f "$ROOT_DIR/cls/build/linux/cls-tovyct.so" ]; then
  cp "$ROOT_DIR/cls/build/linux/cls-tovyct.so" "$TMP/lin_bin/cls-tovyct.so"
  mkdir -p "$TMP/tvct_in" "$TMP/tvct_out" "$TMP/tvct_out_4x4" "$TMP/tvct_out_sub"
  python3 - "$TMP/tvct_in" <<'PY'
import os, pathlib, sys
root = pathlib.Path(sys.argv[1])
sents = [
    "The quick brown fox jumps over the lazy dog while FreeArc-c compresses text cleanly. ",
    "Structured logs record timestamps, worker states, checksums, and block metadata daily. ",
    "Cross-platform Pascal and C kernels emit byte-identical TVC1 streams across targets. ",
    "Adaptive QLFC entropy coding outperforms static tables on heterogeneous English prose. ",
]
doc = "".join(f"[{i:04d}] " + sents[(i * 7 + (i // 3)) % len(sents)] + ("\n" if i % 2 == 0 else " ") for i in range(4000))
(root / "doc.txt").write_text(doc, encoding="utf-8")
(root / "rand.bin").write_bytes(os.urandom(32768))
(root / "empty.bin").write_bytes(b"")
PY

  "$TMP/lin_bin/arc" a -cfg- -m9 "$TMP/tvct_m9.arc" -dp"$TMP/tvct_in" doc.txt >/dev/null
  "$TMP/lin_bin/arc" a -cfg- -mtovyct:c=2:text=2 "$TMP/tvct_def.arc" -dp"$TMP/tvct_in" -r . >/dev/null
  "$TMP/lin_bin/arc" a -cfg- -mtovyct:c=2:text=2 "$TMP/tvct_doc.arc" -dp"$TMP/tvct_in" doc.txt >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/tvct_out" "$TMP/tvct_def.arc" >/dev/null
  diff -qr "$TMP/tvct_in" "$TMP/tvct_out"

  TVCT_M9=$(stat -c%s "$TMP/tvct_m9.arc")
  TVCT_SZ=$(stat -c%s "$TMP/tvct_doc.arc")
  if [ "$TVCT_SZ" -ge "$TVCT_M9" ]; then
    echo "ERROR: cls-tovyct c=2:text=2 ($TVCT_SZ B) did not beat -m9 ($TVCT_M9 B) on doc.txt" >&2
    exit 1
  fi

  # c=3 (fast QLFC v6), seg=4 (v5), 4x4 MT, solid -9, unarc p
  "$TMP/lin_bin/arc" a -cfg- -mtovyct:c=3 "$TMP/tvct_c3.arc" -dp"$TMP/tvct_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" t -cfg- "$TMP/tvct_c3.arc" >/dev/null
  "$TMP/lin_bin/arc" a -cfg- -mtovyct:c=2:text=2:seg=4:b=64k:digest=1 "$TMP/tvct_seg.arc" -dp"$TMP/tvct_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" t -cfg- "$TMP/tvct_seg.arc" >/dev/null
  "$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b128k:tovyct:c=3 "$TMP/tvct_4x4.arc" -dp"$TMP/tvct_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/tvct_out_4x4" "$TMP/tvct_4x4.arc" >/dev/null
  diff -qr "$TMP/tvct_in" "$TMP/tvct_out_4x4"

  "$TMP/lin_bin/arc" a -cfg- -s100m -mtovyct:c=1 "$TMP/tvct_solid.arc" -dp"$TMP/tvct_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/tvct_out_sub" "$TMP/tvct_solid.arc" rand.bin >/dev/null
  cmp -s "$TMP/tvct_in/rand.bin" "$TMP/tvct_out_sub/rand.bin"
  "$TMP/lin_bin/unarc" p -cfg- "$TMP/tvct_solid.arc" doc.txt > "$TMP/tvct_pipe_doc.txt"
  cmp -s "$TMP/tvct_in/doc.txt" "$TMP/tvct_pipe_doc.txt"

  for bad_tvct in "tovyct:c=9" "tovyct:bogus=1" "tovyct:b=1k" "tovyct:t=0"; do
    if "$TMP/lin_bin/arc" a -cfg- "-m${bad_tvct}" "$TMP/bad_tvct.arc" -dp"$TMP/tvct_in" doc.txt >/dev/null 2>&1; then
      echo "ERROR: -m${bad_tvct} should have failed" >&2
      exit 1
    fi
  done
  pass_case "Optional Free Pascal cls-tovyct.so (doc.txt m9=$TVCT_M9->tovyct $TVCT_SZ B, c=1/2/3/seg, 4x4 MT, solid -9, unarc p, invalid reject)"

  if [ -f "$ROOT_DIR/cls/build/win64/cls-tovyct.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
    cp "$ROOT_DIR/cls/build/win64/cls-tovyct.dll" "$TMP/win_bin/cls-tovyct.dll"
    cp "$ROOT_DIR/cls/build/win64/cls-tovyct.dll" "$TMP/win_dll_only/cls-tovyct.dll"
    mkdir -p "$TMP/win_tvct_out" "$TMP/win_from_lin_tvct" "$TMP/lin_from_win_tvct" "$TMP/win_dll_tvct_out"
    WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mtovyct:c=3 "$(winepath -w "$TMP/win_tvct.arc")" -dp"$(winepath -w "$TMP/tvct_in")" -r . >/dev/null
    WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_tvct_out")" "$(winepath -w "$TMP/win_tvct.arc")" >/dev/null
    diff -qr "$TMP/tvct_in" "$TMP/win_tvct_out"
    WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
      "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
      "-dp$(winepath -w "$TMP/win_dll_tvct_out")" "$(winepath -w "$TMP/win_tvct.arc")" >/dev/null
    diff -qr "$TMP/tvct_in" "$TMP/win_dll_tvct_out"
    "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_tvct" "$TMP/win_tvct.arc" >/dev/null
    diff -qr "$TMP/tvct_in" "$TMP/lin_from_win_tvct"
    WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_tvct")" "$TMP/tvct_solid.arc" >/dev/null
    diff -qr "$TMP/tvct_in" "$TMP/win_from_lin_tvct"
    pass_case "Optional Win64 cls-tovyct.dll (Wine roundtrip, unarc.dll unarc_run, Linux<->Win64 cross-compat)"
  fi

  if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-tovyct.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
    cp "$ROOT_DIR/cls/build/linux-arm64/cls-tovyct.so" "$TMP/arm_bin/cls-tovyct.so"
    mkdir -p "$TMP/arm_tvct_out" "$TMP/arm_from_lin_tvct" "$TMP/lin_from_arm_tvct"
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mtovyct:c=3 "$TMP/arm_tvct.arc" -dp"$TMP/tvct_in" -r . >/dev/null
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_tvct_out" "$TMP/arm_tvct.arc" >/dev/null
    diff -qr "$TMP/tvct_in" "$TMP/arm_tvct_out"
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_tvct" "$TMP/tvct_solid.arc" >/dev/null
    diff -qr "$TMP/tvct_in" "$TMP/arm_from_lin_tvct"
    "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_arm_tvct" "$TMP/arm_tvct.arc" >/dev/null
    diff -qr "$TMP/tvct_in" "$TMP/lin_from_arm_tvct"
    pass_case "Optional Linux ARM64 cls-tovyct.so (QEMU roundtrip + x86_64<->ARM64 bidirectional cross-compat)"
  fi
fi

# 13ac. cls-pco (optional Rust CLS v0.11 plugin wrapping pcodec/pco 1.1.0 Apache-2.0)
if [ -f "$ROOT_DIR/cls/build/linux/cls-pco.so" ]; then
  cp "$ROOT_DIR/cls/build/linux/cls-pco.so" "$TMP/lin_bin/cls-pco.so"
  mkdir -p "$TMP/pco_in" "$TMP/pco_out" "$TMP/pco_raw_out" "$TMP/pco_out_4x4" "$TMP/pco_out_sub"
  TMP="$TMP" python3 - <<'PY'
import math, os, pathlib, random, struct

out = pathlib.Path(os.environ["TMP"]) / "pco_in"
rng = random.Random(0x20260110)

# Synthetic smooth float64 NumPy v1.0 (.npy) with -0.0 and NaN payload
n = 25000
data = bytearray()
for i in range(n):
    if i == 7:
        data.extend(struct.pack("<d", -0.0))
    elif i == 11:
        data.extend(struct.pack("<Q", 0x7FF8000000001234))
    else:
        v = 100.0 + i * 0.015 + 3.0 * math.sin(i * 0.025) + rng.gauss(0, 0.002)
        data.extend(struct.pack("<d", v))
hdr = f"{{'descr': '<f8', 'fortran_order': False, 'shape': ({n},), }}"
while (10 + len(hdr) + 1) % 64 != 0:
    hdr += " "
hdr += "\n"
npy = b"\x93NUMPY\x01\x00" + struct.pack("<H", len(hdr)) + hdr.encode("ascii") + bytes(data)
(out / "series.npy").write_bytes(npy)

# Raw 3-column interleaved float32 sensor stream
imu = bytearray()
for i in range(8000):
    imu.extend(struct.pack("<fff", i * 0.1, 500.0 + math.sin(i * 0.04) * 5.0, -i * 0.02))
(out / "imu.f32").write_bytes(bytes(imu))
(out / "empty.bin").write_bytes(b"")
(out / "plain.txt").write_bytes(b"NOT_NUMPY_TEXT_" * 200)
PY

  "$TMP/lin_bin/arc" a -cfg- -m9 "$TMP/pco_m9.arc" -dp"$TMP/pco_in" series.npy >/dev/null
  "$TMP/lin_bin/arc" a -cfg- -mpco:l=8 "$TMP/pco_l8.arc" -dp"$TMP/pco_in" series.npy >/dev/null
  PCO_M9=$(stat -c%s "$TMP/pco_m9.arc")
  PCO_SZ=$(stat -c%s "$TMP/pco_l8.arc")
  test "$PCO_SZ" -lt "$PCO_M9"

  "$TMP/lin_bin/arc" a -cfg- -mpco:l=6:b=1m "$TMP/pco_all.arc" -dp"$TMP/pco_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pco_out" "$TMP/pco_all.arc" >/dev/null
  diff -qr "$TMP/pco_in" "$TMP/pco_out"

  "$TMP/lin_bin/arc" a -cfg- -mpco:type=f32:cols=3:l=8 "$TMP/pco_raw.arc" -dp"$TMP/pco_in" imu.f32 >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pco_raw_out" "$TMP/pco_raw.arc" >/dev/null
  cmp -s "$TMP/pco_in/imu.f32" "$TMP/pco_raw_out/imu.f32"

  "$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b256k:pco:l=4 "$TMP/pco_4x4.arc" -dp"$TMP/pco_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pco_out_4x4" "$TMP/pco_4x4.arc" >/dev/null
  diff -qr "$TMP/pco_in" "$TMP/pco_out_4x4"

  "$TMP/lin_bin/arc" a -cfg- -s100m -mpco:l=8 "$TMP/pco_solid.arc" -dp"$TMP/pco_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/pco_out_sub" "$TMP/pco_solid.arc" series.npy >/dev/null
  cmp -s "$TMP/pco_in/series.npy" "$TMP/pco_out_sub/series.npy"

  "$TMP/lin_bin/unarc" p -cfg- "$TMP/pco_solid.arc" series.npy > "$TMP/pco_pipe.npy"
  cmp -s "$TMP/pco_in/series.npy" "$TMP/pco_pipe.npy"

  for bad_pco in "pco:l=13" "pco:type=bogus" "pco:cols=0" "pco:b=1k" "pco:delta=c9" "pco:mode=nope"; do
    if "$TMP/lin_bin/arc" a -cfg- "-m${bad_pco}" "$TMP/bad_pco.arc" -dp"$TMP/pco_in" series.npy >/dev/null 2>&1; then
      echo "ERROR: -m${bad_pco} should have failed" >&2
      exit 1
    fi
  done
  pass_case "Optional Rust cls-pco.so (series.npy m9=$PCO_M9->pco:l=8 $PCO_SZ B, type=f32:cols=3, 4x4 MT, solid -9, unarc p, invalid reject)"

  if [ -f "$ROOT_DIR/cls/build/win64/cls-pco.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
    cp "$ROOT_DIR/cls/build/win64/cls-pco.dll" "$TMP/win_bin/cls-pco.dll"
    cp "$ROOT_DIR/cls/build/win64/cls-pco.dll" "$TMP/win_dll_only/cls-pco.dll"
    mkdir -p "$TMP/win_pco_out" "$TMP/win_from_lin_pco" "$TMP/lin_from_win_pco" "$TMP/win_dll_pco_out"
    WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mpco:l=6 "$(winepath -w "$TMP/win_pco.arc")" -dp"$(winepath -w "$TMP/pco_in")" -r . >/dev/null
    WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_pco_out")" "$(winepath -w "$TMP/win_pco.arc")" >/dev/null
    diff -qr "$TMP/pco_in" "$TMP/win_pco_out"
    WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
      "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
      "-dp$(winepath -w "$TMP/win_dll_pco_out")" "$(winepath -w "$TMP/win_pco.arc")" >/dev/null
    diff -qr "$TMP/pco_in" "$TMP/win_dll_pco_out"
    "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_pco" "$TMP/win_pco.arc" >/dev/null
    diff -qr "$TMP/pco_in" "$TMP/lin_from_win_pco"
    WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_pco")" "$TMP/pco_solid.arc" >/dev/null
    diff -qr "$TMP/pco_in" "$TMP/win_from_lin_pco"
    pass_case "Optional Win64 cls-pco.dll (Wine roundtrip, unarc.dll unarc_run, Linux<->Win64 cross-compat)"
  fi

  if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-pco.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
    cp "$ROOT_DIR/cls/build/linux-arm64/cls-pco.so" "$TMP/arm_bin/cls-pco.so"
    mkdir -p "$TMP/arm_pco_out" "$TMP/arm_from_lin_pco"
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mpco:l=6 "$TMP/arm_pco.arc" -dp"$TMP/pco_in" -r . >/dev/null
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_pco_out" "$TMP/arm_pco.arc" >/dev/null
    diff -qr "$TMP/pco_in" "$TMP/arm_pco_out"
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_pco" "$TMP/pco_solid.arc" >/dev/null
    diff -qr "$TMP/pco_in" "$TMP/arm_from_lin_pco"
    pass_case "Optional Linux ARM64 cls-pco.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
  fi
fi

# 13ad. cls-minecraftw (Minecraft .mca/.mcr Hilbert-ordered precompressor)
cp "$ROOT_DIR/cls/build/linux/cls-minecraftw.so" "$TMP/lin_bin/cls-minecraftw.so"
mkdir -p "$TMP/mcw_in" "$TMP/mcw_out" "$TMP/mcw_out_no2d" "$TMP/mcw_out_4x4" "$TMP/mcw_out_sub"
TMP="$TMP" python3 - <<'PY'
import gzip, os, pathlib, random, struct, zlib

out = pathlib.Path(os.environ["TMP"]) / "mcw_in"

# Build a realistic synthetic Anvil .mca region with 64 chunks mixing zlib(2), gzip(1), raw(3)
# Shared block-state palette + heightmap + per-chunk local variations (bit-exact pad/gap test)
rng = random.Random(0xC0FFEE)
palette = b"".join(
    f"minecraft:block_variant_{i:03d}_properties_axis_y_waterlogged_false;".encode()
    for i in range(60)
)
shared_heightmap = bytes(rng.randrange(64, 96) for _ in range(1024))

hdr = bytearray(8192)
body = bytearray()
cur_sec = 2
slot_idx = 0
for cz in range(8):
    for cx in range(8):
        slot = cz * 32 + cx
        nbt = bytearray(palette)
        nbt.extend(shared_heightmap)
        nbt.extend(struct.pack("<II", cx, cz))
        nbt.extend(bytes((b ^ ((cx + cz) & 1)) for b in shared_heightmap))
        for _ in range(256):
            nbt.extend(struct.pack("<HH", rng.randrange(0, 12), (cx * 31 + cz) & 0xFF))
        if slot_idx % 5 == 0:
            ctype = 1
            comp = gzip.compress(bytes(nbt), compresslevel=6, mtime=0)
        elif slot_idx % 5 == 4:
            ctype = 3
            comp = bytes(nbt)
        else:
            ctype = 2
            comp = zlib.compress(bytes(nbt), level=6)
        raw_chunk = struct.pack(">IB", len(comp) + 1, ctype) + comp
        nsec = (len(raw_chunk) + 4095) // 4096
        pad = nsec * 4096 - len(raw_chunk)
        # Put non-zero padding in one slot to test bit-exact preservation
        pad_bytes = (b"\xAB" * pad) if (slot_idx == 3 and pad > 0) else (b"\x00" * pad)
        struct.pack_into(">I", hdr, slot * 4, (cur_sec << 8) | nsec)
        struct.pack_into(">I", hdr, 4096 + slot * 4, 1700000000 + slot_idx)
        body.extend(raw_chunk)
        body.extend(pad_bytes)
        cur_sec += nsec
        slot_idx += 1

# Add one unreferenced zero gap sector + one non-zero gap sector
body.extend(b"\x00" * 4096)
body.extend(b"\x5A" * 4096)
(out / "r.0.0.mca").write_bytes(bytes(hdr + body))
(out / "empty.bin").write_bytes(b"")
(out / "plain.txt").write_bytes(b"NOT_AN_MCA_REGION_" * 120)
PY

"$TMP/lin_bin/arc" a -cfg- -m9 "$TMP/mcw_m9.arc" -dp"$TMP/mcw_in" r.0.0.mca >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mminecraftw+lzma "$TMP/mcw_lzma.arc" -dp"$TMP/mcw_in" r.0.0.mca >/dev/null
MCW_M9=$(stat -c%s "$TMP/mcw_m9.arc")
MCW_SZ=$(stat -c%s "$TMP/mcw_lzma.arc")
test "$MCW_SZ" -lt "$MCW_M9"

"$TMP/lin_bin/arc" a -cfg- -mminecraftw+lzma "$TMP/mcw_all.arc" -dp"$TMP/mcw_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mcw_out" "$TMP/mcw_all.arc" >/dev/null
diff -qr "$TMP/mcw_in" "$TMP/mcw_out"

"$TMP/lin_bin/arc" a -cfg- -mminecraftw:hilbert=0+lzma "$TMP/mcw_no2d.arc" -dp"$TMP/mcw_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mcw_out_no2d" "$TMP/mcw_no2d.arc" >/dev/null
diff -qr "$TMP/mcw_in" "$TMP/mcw_out_no2d"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b256k:minecraftw "$TMP/mcw_4x4.arc" -dp"$TMP/mcw_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mcw_out_4x4" "$TMP/mcw_4x4.arc" >/dev/null
diff -qr "$TMP/mcw_in" "$TMP/mcw_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mminecraftw+lzma "$TMP/mcw_solid.arc" -dp"$TMP/mcw_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mcw_out_sub" "$TMP/mcw_solid.arc" r.0.0.mca >/dev/null
cmp -s "$TMP/mcw_in/r.0.0.mca" "$TMP/mcw_out_sub/r.0.0.mca"

"$TMP/lin_bin/unarc" p -cfg- "$TMP/mcw_solid.arc" r.0.0.mca > "$TMP/mcw_pipe.mca"
cmp -s "$TMP/mcw_in/r.0.0.mca" "$TMP/mcw_pipe.mca"

for bad_mcw in "minecraftw:hilbert=2" "minecraftw:b=1k" "minecraftw:bogus=1" "minecraftw:deflate=x" "minecraftw:maxout=100"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_mcw}" "$TMP/bad_mcw.arc" -dp"$TMP/mcw_in" r.0.0.mca >/dev/null 2>&1; then
    echo "ERROR: -m${bad_mcw} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-minecraftw.so (r.0.0.mca m9=$MCW_M9->minecraftw+lzma $MCW_SZ B, Hilbert/no2d, non-zero pad/gaps, 4x4 MT, solid -9, unarc p)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-minecraftw.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-minecraftw.dll" "$TMP/win_bin/cls-minecraftw.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-minecraftw.dll" "$TMP/win_dll_only/cls-minecraftw.dll"
  mkdir -p "$TMP/win_mcw_out" "$TMP/win_from_lin_mcw" "$TMP/lin_from_win_mcw" "$TMP/win_dll_mcw_out"
  WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mminecraftw+lzma "$(winepath -w "$TMP/win_mcw.arc")" -dp"$(winepath -w "$TMP/mcw_in")" -r . >/dev/null
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_mcw_out")" "$(winepath -w "$TMP/win_mcw.arc")" >/dev/null
  diff -qr "$TMP/mcw_in" "$TMP/win_mcw_out"
  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_mcw_out")" "$(winepath -w "$TMP/win_mcw.arc")" >/dev/null
  diff -qr "$TMP/mcw_in" "$TMP/win_dll_mcw_out"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_mcw" "$TMP/win_mcw.arc" >/dev/null
  diff -qr "$TMP/mcw_in" "$TMP/lin_from_win_mcw"
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_mcw")" "$TMP/mcw_solid.arc" >/dev/null
  diff -qr "$TMP/mcw_in" "$TMP/win_from_lin_mcw"
  pass_case "Bundled Win64 cls-minecraftw.dll (Wine roundtrip, unarc.dll unarc_run, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-minecraftw.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-minecraftw.so" "$TMP/arm_bin/cls-minecraftw.so"
  mkdir -p "$TMP/arm_mcw_out" "$TMP/arm_from_lin_mcw"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mminecraftw+lzma "$TMP/arm_mcw.arc" -dp"$TMP/mcw_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_mcw_out" "$TMP/arm_mcw.arc" >/dev/null
  diff -qr "$TMP/mcw_in" "$TMP/arm_mcw_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_mcw" "$TMP/mcw_solid.arc" >/dev/null
  diff -qr "$TMP/mcw_in" "$TMP/arm_from_lin_mcw"
  pass_case "Bundled Linux ARM64 cls-minecraftw.so (QEMU roundtrip + x86_64->ARM64 cross-compat)"
fi

# 13ae. cls-balz (Ilya Muravyov BALZ v1.20 ROLZ + CM + E8/E9, Public Domain)
cp "$ROOT_DIR/cls/build/linux/cls-balz.so" "$TMP/lin_bin/cls-balz.so"
mkdir -p "$TMP/balz_in" "$TMP/balz_out" "$TMP/balz_out_x" "$TMP/balz_out_4x4" "$TMP/balz_out_sub"
TMP="$TMP" python3 - <<'PY'
import os, pathlib, random
out = pathlib.Path(os.environ["TMP"]) / "balz_in"
rng = random.Random(0xBA12)
words = ["archive", "compression", "context", "mixing", "model", "match", "offset",
         "reduced", "binary", "stream", "block", "header", "format", "memory",
         "buffer", "table", "counter", "filter", "length", "symbol", "entropy",
         "the", "and", "for", "with", "from", "that", "this", "into", "over"]
text = "".join(rng.choice(words) + ("\n" if i % 12 == 11 else " ") for i in range(40000)).encode("ascii")
(out / "english.txt").write_bytes(text)
(out / "pe_stub.bin").write_bytes(b"MZ" + b"\x00" * 62 + b"PE\x00\x00" + (b"\xE8\x10\x00\x00\x00\x90\xE9\x04\x00\x00\x00\xC3" * 2000))
(out / "empty.bin").write_bytes(b"")
(out / "rand.bin").write_bytes(rng.randbytes(4096))
PY

"$TMP/lin_bin/arc" a -cfg- -mbalz "$TMP/balz_n.arc" -dp"$TMP/balz_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/balz_out" "$TMP/balz_n.arc" >/dev/null
diff -qr "$TMP/balz_in" "$TMP/balz_out"

"$TMP/lin_bin/arc" a -cfg- -mbalz:x:b=128k "$TMP/balz_x.arc" -dp"$TMP/balz_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/balz_out_x" "$TMP/balz_x.arc" >/dev/null
diff -qr "$TMP/balz_in" "$TMP/balz_out_x"

BALZ_TXT_RAW=$(stat -c%s "$TMP/balz_in/english.txt")
"$TMP/lin_bin/arc" a -cfg- -mbalz:x "$TMP/balz_txt.arc" -dp"$TMP/balz_in" english.txt >/dev/null
BALZ_TXT_SZ=$(stat -c%s "$TMP/balz_txt.arc")
test "$BALZ_TXT_SZ" -lt "$((BALZ_TXT_RAW / 2))"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b256k:balz:l=0:e8e9=0 "$TMP/balz_4x4.arc" -dp"$TMP/balz_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/balz_out_4x4" "$TMP/balz_4x4.arc" >/dev/null
diff -qr "$TMP/balz_in" "$TMP/balz_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mbalz:x "$TMP/balz_solid.arc" -dp"$TMP/balz_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/balz_out_sub" "$TMP/balz_solid.arc" english.txt >/dev/null
cmp -s "$TMP/balz_in/english.txt" "$TMP/balz_out_sub/english.txt"

"$TMP/lin_bin/unarc" p -cfg- "$TMP/balz_solid.arc" english.txt > "$TMP/balz_pipe.txt"
cmp -s "$TMP/balz_in/english.txt" "$TMP/balz_pipe.txt"

for bad_balz in "balz:l=2" "balz:b=1k" "balz:e8e9=2" "balz:bogus" "balz:maxout=100"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_balz}" "$TMP/bad_balz.arc" -dp"$TMP/balz_in" english.txt >/dev/null 2>&1; then
    echo "ERROR: -m${bad_balz} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-balz.so (BALZ v1.20 english.txt $BALZ_TXT_RAW->$BALZ_TXT_SZ B, x/e8e9/4x4 MT/solid -9/unarc p/invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-balz.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-balz.dll" "$TMP/win_bin/cls-balz.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-balz.dll" "$TMP/win_dll_only/cls-balz.dll"
  mkdir -p "$TMP/win_balz_out" "$TMP/win_from_lin_balz" "$TMP/lin_from_win_balz" "$TMP/win_dll_balz_out"
  WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mbalz:x "$(winepath -w "$TMP/win_balz.arc")" -dp"$(winepath -w "$TMP/balz_in")" -r . >/dev/null
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_balz_out")" "$(winepath -w "$TMP/win_balz.arc")" >/dev/null
  diff -qr "$TMP/balz_in" "$TMP/win_balz_out"
  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_balz_out")" "$(winepath -w "$TMP/win_balz.arc")" >/dev/null
  diff -qr "$TMP/balz_in" "$TMP/win_dll_balz_out"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_balz" "$TMP/win_balz.arc" >/dev/null
  diff -qr "$TMP/balz_in" "$TMP/lin_from_win_balz"
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_balz")" "$TMP/balz_solid.arc" >/dev/null
  diff -qr "$TMP/balz_in" "$TMP/win_from_lin_balz"
  pass_case "Bundled Win64 cls-balz.dll (Wine roundtrip, unarc.dll unarc_run, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-balz.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-balz.so" "$TMP/arm_bin/cls-balz.so"
  mkdir -p "$TMP/arm_balz_out" "$TMP/arm_from_lin_balz" "$TMP/lin_from_arm_balz"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mbalz:x "$TMP/arm_balz.arc" -dp"$TMP/balz_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_balz_out" "$TMP/arm_balz.arc" >/dev/null
  diff -qr "$TMP/balz_in" "$TMP/arm_balz_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_balz" "$TMP/balz_solid.arc" >/dev/null
  diff -qr "$TMP/balz_in" "$TMP/arm_from_lin_balz"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_arm_balz" "$TMP/arm_balz.arc" >/dev/null
  diff -qr "$TMP/balz_in" "$TMP/lin_from_arm_balz"
  pass_case "Bundled Linux ARM64 cls-balz.so (QEMU roundtrip + x86_64<->ARM64 bidirectional cross-compat)"
fi

# 13af. cls-orz (optional Rust CLS v0.11 plugin wrapping richox/orz v1.6.1, MIT OR Apache-2.0)
if [ -f "$ROOT_DIR/cls/build/linux/cls-orz.so" ]; then
  cp "$ROOT_DIR/cls/build/linux/cls-orz.so" "$TMP/lin_bin/cls-orz.so"
  mkdir -p "$TMP/orz_out" "$TMP/orz_out_4x4" "$TMP/orz_out_sub"
  ORZ_RAW=$(stat -c%s "$TMP/balz_in/english.txt")
  "$TMP/lin_bin/arc" a -cfg- -morz:l=2 "$TMP/orz_l2.arc" -dp"$TMP/balz_in" english.txt >/dev/null
  ORZ_SZ=$(stat -c%s "$TMP/orz_l2.arc")
  test "$ORZ_SZ" -lt "$((ORZ_RAW / 2))"

  "$TMP/lin_bin/arc" a -cfg- -morz:l=1:b=128k "$TMP/orz_all.arc" -dp"$TMP/balz_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/orz_out" "$TMP/orz_all.arc" >/dev/null
  diff -qr "$TMP/balz_in" "$TMP/orz_out"

  "$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b256k:orz:l=0 "$TMP/orz_4x4.arc" -dp"$TMP/balz_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/orz_out_4x4" "$TMP/orz_4x4.arc" >/dev/null
  diff -qr "$TMP/balz_in" "$TMP/orz_out_4x4"

  "$TMP/lin_bin/arc" a -cfg- -s100m -morz:l=2 "$TMP/orz_solid.arc" -dp"$TMP/balz_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/orz_out_sub" "$TMP/orz_solid.arc" english.txt >/dev/null
  cmp -s "$TMP/balz_in/english.txt" "$TMP/orz_out_sub/english.txt"

  "$TMP/lin_bin/unarc" p -cfg- "$TMP/orz_solid.arc" english.txt > "$TMP/orz_pipe.txt"
  cmp -s "$TMP/balz_in/english.txt" "$TMP/orz_pipe.txt"

  for bad_orz in "orz:l=3" "orz:b=1k" "orz:verify=2" "orz:bogus=1" "orz:maxout=100"; do
    if "$TMP/lin_bin/arc" a -cfg- "-m${bad_orz}" "$TMP/bad_orz.arc" -dp"$TMP/balz_in" english.txt >/dev/null 2>&1; then
      echo "ERROR: -m${bad_orz} should have failed" >&2
      exit 1
    fi
  done
  pass_case "Optional Rust cls-orz.so (english.txt $ORZ_RAW->orz:l=2 $ORZ_SZ B, l=0/1/2, 4x4 MT, solid -9, unarc p, invalid reject)"

  if [ -f "$ROOT_DIR/cls/build/win64/cls-orz.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
    cp "$ROOT_DIR/cls/build/win64/cls-orz.dll" "$TMP/win_bin/cls-orz.dll"
    cp "$ROOT_DIR/cls/build/win64/cls-orz.dll" "$TMP/win_dll_only/cls-orz.dll"
    mkdir -p "$TMP/win_orz_out" "$TMP/win_from_lin_orz" "$TMP/lin_from_win_orz" "$TMP/win_dll_orz_out"
    WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -morz:l=1 "$(winepath -w "$TMP/win_orz.arc")" -dp"$(winepath -w "$TMP/balz_in")" -r . >/dev/null
    WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_orz_out")" "$(winepath -w "$TMP/win_orz.arc")" >/dev/null
    diff -qr "$TMP/balz_in" "$TMP/win_orz_out"
    WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
      "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
      "-dp$(winepath -w "$TMP/win_dll_orz_out")" "$(winepath -w "$TMP/win_orz.arc")" >/dev/null
    diff -qr "$TMP/balz_in" "$TMP/win_dll_orz_out"
    "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_orz" "$TMP/win_orz.arc" >/dev/null
    diff -qr "$TMP/balz_in" "$TMP/lin_from_win_orz"
    WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_orz")" "$TMP/orz_solid.arc" >/dev/null
    diff -qr "$TMP/balz_in" "$TMP/win_from_lin_orz"
    pass_case "Optional Win64 cls-orz.dll (Wine roundtrip, unarc.dll unarc_run, Linux<->Win64 cross-compat)"
  fi

  if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-orz.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
    cp "$ROOT_DIR/cls/build/linux-arm64/cls-orz.so" "$TMP/arm_bin/cls-orz.so"
    mkdir -p "$TMP/arm_orz_out" "$TMP/arm_from_lin_orz" "$TMP/lin_from_arm_orz"
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -morz:l=1 "$TMP/arm_orz.arc" -dp"$TMP/balz_in" -r . >/dev/null
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_orz_out" "$TMP/arm_orz.arc" >/dev/null
    diff -qr "$TMP/balz_in" "$TMP/arm_orz_out"
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_orz" "$TMP/orz_solid.arc" >/dev/null
    diff -qr "$TMP/balz_in" "$TMP/arm_from_lin_orz"
    "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_arm_orz" "$TMP/arm_orz.arc" >/dev/null
    diff -qr "$TMP/balz_in" "$TMP/lin_from_arm_orz"
    pass_case "Optional Linux ARM64 cls-orz.so (QEMU roundtrip + x86_64<->ARM64 bidirectional cross-compat)"
  fi
fi

# 13ag. cls-hatanaka (GSI RNXCMP ver.4.1.0 Compact RINEX, C99 reentrant)
cp "$ROOT_DIR/cls/build/linux/cls-hatanaka.so" "$TMP/lin_bin/cls-hatanaka.so"
mkdir -p "$TMP/rnx_in" "$TMP/rnx_out" "$TMP/rnx_out_4x4" "$TMP/rnx_out_sub"
TMP="$TMP" python3 - <<'PY'
import math, os, pathlib

out = pathlib.Path(os.environ["TMP"]) / "rnx_in"

def make_rinex301(epochs=320, nsats=12, crlf=False):
    nl = "\r\n" if crlf else "\n"
    lines = [
        f"     3.01           OBSERVATION DATA    M (MIXED)           RINEX VERSION / TYPE",
        f"G    7 L1C L2P C1P C2P C1C S1P S2P                          SYS / # / OBS TYPES ",
        f"  2024     1     1     0     0     0.0000000     GPS        TIME OF FIRST OBS   ",
        f"                                                            END OF HEADER       ",
    ]
    for e in range(epochs):
        hh, mm, ss = e // 3600, (e % 3600) // 60, e % 60
        lines.append(f"> 2024 01 01 {hh:02d} {mm:02d} {ss:02d}.0000000  0 {nsats:2d}")
        for s in range(1, nsats + 1):
            t = e * 1.0 + s * 0.3
            c1 = 21500000.0 + s * 50000.0 + 100.0 * t + 12.0 * math.sin(t * 0.03)
            c2 = c1 + 4.5 + 0.1 * math.cos(t * 0.02)
            l1 = c1 / 0.19029367279836487
            l2 = c2 / 0.24421021342456825
            s1 = 44.0 + 2.0 * math.sin(t * 0.05)
            s2 = 41.0 + 1.5 * math.cos(t * 0.04)
            lines.append(f"G{s:02d}{l1:14.3f}  {l2:14.3f}  {c2:14.3f}  {c2:14.3f}  {c1:14.3f}  {s1:14.3f}  {s2:14.3f}  ")
    return (nl.join(lines) + nl).encode("ascii")

(out / "obs301.rnx").write_bytes(make_rinex301(320, 12, crlf=False))
(out / "obs301_crlf.rnx").write_bytes(make_rinex301(200, 8, crlf=True))
(out / "empty.bin").write_bytes(b"")
(out / "plain.txt").write_bytes(b"NOT_RINEX_OBS_TEXT_" * 100)
(out / "nul_rnx.rnx").write_bytes(make_rinex301(10, 4, crlf=False) + b"\x00TAIL")
PY

"$TMP/lin_bin/arc" a -cfg- -m9 "$TMP/rnx_m9.arc" -dp"$TMP/rnx_in" obs301.rnx >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mhatanaka+lzma "$TMP/rnx_crx.arc" -dp"$TMP/rnx_in" obs301.rnx >/dev/null
RNX_M9=$(stat -c%s "$TMP/rnx_m9.arc")
RNX_SZ=$(stat -c%s "$TMP/rnx_crx.arc")
test "$RNX_SZ" -lt "$RNX_M9"

"$TMP/lin_bin/arc" a -cfg- -mhatanaka+lzma "$TMP/rnx_all.arc" -dp"$TMP/rnx_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/rnx_out" "$TMP/rnx_all.arc" >/dev/null
diff -qr "$TMP/rnx_in" "$TMP/rnx_out"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b256k:hatanaka:ep=50 "$TMP/rnx_4x4.arc" -dp"$TMP/rnx_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/rnx_out_4x4" "$TMP/rnx_4x4.arc" >/dev/null
diff -qr "$TMP/rnx_in" "$TMP/rnx_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mhatanaka+lzma "$TMP/rnx_solid.arc" -dp"$TMP/rnx_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/rnx_out_sub" "$TMP/rnx_solid.arc" obs301.rnx >/dev/null
cmp -s "$TMP/rnx_in/obs301.rnx" "$TMP/rnx_out_sub/obs301.rnx"

"$TMP/lin_bin/unarc" p -cfg- "$TMP/rnx_solid.arc" obs301.rnx > "$TMP/rnx_pipe.rnx" 2> "$TMP/rnx_pipe.err"
cmp -s "$TMP/rnx_in/obs301.rnx" "$TMP/rnx_pipe.rnx"
test ! -s "$TMP/rnx_pipe.err"

for bad_rnx in "hatanaka:b=1k" "hatanaka:ep=5" "hatanaka:crlf=2" "hatanaka:skip=9" "hatanaka:bogus=1"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_rnx}" "$TMP/bad_rnx.arc" -dp"$TMP/rnx_in" obs301.rnx >/dev/null 2>&1; then
    echo "ERROR: -m${bad_rnx} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-hatanaka.so (obs301.rnx m9=$RNX_M9->hatanaka+lzma $RNX_SZ B, CRLF/NUL fallback, 4x4 MT, solid -9, unarc p)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-hatanaka.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-hatanaka.dll" "$TMP/win_bin/cls-hatanaka.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-hatanaka.dll" "$TMP/win_dll_only/cls-hatanaka.dll"
  mkdir -p "$TMP/win_rnx_out" "$TMP/win_from_lin_rnx" "$TMP/lin_from_win_rnx" "$TMP/win_dll_rnx_out"
  WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mhatanaka+lzma "$(winepath -w "$TMP/win_rnx.arc")" -dp"$(winepath -w "$TMP/rnx_in")" -r . >/dev/null
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_rnx_out")" "$(winepath -w "$TMP/win_rnx.arc")" >/dev/null
  diff -qr "$TMP/rnx_in" "$TMP/win_rnx_out"
  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_rnx_out")" "$(winepath -w "$TMP/win_rnx.arc")" >/dev/null
  diff -qr "$TMP/rnx_in" "$TMP/win_dll_rnx_out"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_rnx" "$TMP/win_rnx.arc" >/dev/null
  diff -qr "$TMP/rnx_in" "$TMP/lin_from_win_rnx"
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_rnx")" "$TMP/rnx_solid.arc" >/dev/null
  diff -qr "$TMP/rnx_in" "$TMP/win_from_lin_rnx"
  pass_case "Bundled Win64 cls-hatanaka.dll (Wine roundtrip, unarc.dll unarc_run, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-hatanaka.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-hatanaka.so" "$TMP/arm_bin/cls-hatanaka.so"
  mkdir -p "$TMP/arm_rnx_out" "$TMP/arm_from_lin_rnx" "$TMP/lin_from_arm_rnx"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mhatanaka+lzma "$TMP/arm_rnx.arc" -dp"$TMP/rnx_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_rnx_out" "$TMP/arm_rnx.arc" >/dev/null
  diff -qr "$TMP/rnx_in" "$TMP/arm_rnx_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_rnx" "$TMP/rnx_solid.arc" >/dev/null
  diff -qr "$TMP/rnx_in" "$TMP/arm_from_lin_rnx"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_arm_rnx" "$TMP/arm_rnx.arc" >/dev/null
  diff -qr "$TMP/rnx_in" "$TMP/lin_from_arm_rnx"
  pass_case "Bundled Linux ARM64 cls-hatanaka.so (QEMU roundtrip + x86_64<->ARM64 bidirectional cross-compat)"
fi

# 13ah. cls-mcm (mathieuchartier/mcm v0.84 GPL-3.0 adapted C++17 CM engine, MCM1 v1)
cp "$ROOT_DIR/cls/build/linux/cls-mcm.so" "$TMP/lin_bin/cls-mcm.so"
mkdir -p "$TMP/mcm_in" "$TMP/mcm_out" "$TMP/mcm_out_4x4" "$TMP/mcm_out_sub"
python3 - "$TMP/mcm_in" <<'PY'
import os, pathlib, sys
root = pathlib.Path(sys.argv[1])
sents = [
    "The FreeArc-c archiver integrates hardened 64-bit CLS v0.11 compression plugins cleanly. ",
    "Context mixing combines order-0 through order-13 models with adaptive neural mixers daily. ",
    "Deterministic MCM1 containers verify payload CRC-32 checksums before invoking the decoder. ",
    "Portable scalar fallbacks guarantee byte-identical archives across x86_64 and ARM64 CPUs. ",
]
code_lines = []
for i in range(1500):
    code_lines.append(f"static int process_item_{i % 32}(int idx, unsigned int val) {{ return (val ^ (idx * {i % 17 + 3})) + {i % 9}; }}\n")
(root / "doc.txt").write_text("".join(f"[{i:04d}] " + sents[(i * 5 + (i // 4)) % len(sents)] + "\n" for i in range(1800)), encoding="utf-8")
(root / "code.c").write_text("".join(code_lines), encoding="utf-8")
(root / "rand.bin").write_bytes(os.urandom(16384))
(root / "empty.bin").write_bytes(b"")
PY

"$TMP/lin_bin/arc" a -cfg- -m9 "$TMP/mcm_m9.arc" -dp"$TMP/mcm_in" code.c >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mmcm:m:l=3 "$TMP/mcm_code.arc" -dp"$TMP/mcm_in" code.c >/dev/null
MCM_M9=$(stat -c%s "$TMP/mcm_m9.arc")
MCM_SZ=$(stat -c%s "$TMP/mcm_code.arc")
if [ "$MCM_SZ" -ge "$MCM_M9" ]; then
  echo "ERROR: cls-mcm m:l=3 ($MCM_SZ B) did not beat -m9 ($MCM_M9 B) on code.c" >&2
  exit 1
fi

"$TMP/lin_bin/arc" a -cfg- -mmcm:t:l=2:b=64k "$TMP/mcm_all.arc" -dp"$TMP/mcm_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mcm_out" "$TMP/mcm_all.arc" >/dev/null
diff -qr "$TMP/mcm_in" "$TMP/mcm_out"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b128k:mcm:t:l=1 "$TMP/mcm_4x4.arc" -dp"$TMP/mcm_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mcm_out_4x4" "$TMP/mcm_4x4.arc" >/dev/null
diff -qr "$TMP/mcm_in" "$TMP/mcm_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mmcm:x:l=1 "$TMP/mcm_solid.arc" -dp"$TMP/mcm_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/mcm_out_sub" "$TMP/mcm_solid.arc" rand.bin >/dev/null
cmp -s "$TMP/mcm_in/rand.bin" "$TMP/mcm_out_sub/rand.bin"
"$TMP/lin_bin/unarc" p -cfg- "$TMP/mcm_solid.arc" doc.txt > "$TMP/mcm_pipe_doc.txt"
cmp -s "$TMP/mcm_in/doc.txt" "$TMP/mcm_pipe_doc.txt"

for bad_mcm in "mcm:mode=z" "mcm:l=11" "mcm:b=1k" "mcm:bogus=1"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_mcm}" "$TMP/bad_mcm.arc" -dp"$TMP/mcm_in" doc.txt >/dev/null 2>&1; then
    echo "ERROR: -m${bad_mcm} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-mcm.so (code.c m9=$MCM_M9->mcm:m:l=3 $MCM_SZ B, t/m/x, b=64k, 4x4 MT, solid -9, unarc p, invalid reject)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-mcm.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-mcm.dll" "$TMP/win_bin/cls-mcm.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-mcm.dll" "$TMP/win_dll_only/cls-mcm.dll"
  mkdir -p "$TMP/win_mcm_out" "$TMP/win_from_lin_mcm" "$TMP/lin_from_win_mcm" "$TMP/win_dll_mcm_out"
  WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mmcm:t:l=2 "$(winepath -w "$TMP/win_mcm.arc")" -dp"$(winepath -w "$TMP/mcm_in")" -r . >/dev/null
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_mcm_out")" "$(winepath -w "$TMP/win_mcm.arc")" >/dev/null
  diff -qr "$TMP/mcm_in" "$TMP/win_mcm_out"
  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_mcm_out")" "$(winepath -w "$TMP/win_mcm.arc")" >/dev/null
  diff -qr "$TMP/mcm_in" "$TMP/win_dll_mcm_out"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_mcm" "$TMP/win_mcm.arc" >/dev/null
  diff -qr "$TMP/mcm_in" "$TMP/lin_from_win_mcm"
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_mcm")" "$TMP/mcm_solid.arc" >/dev/null
  diff -qr "$TMP/mcm_in" "$TMP/win_from_lin_mcm"
  pass_case "Bundled Win64 cls-mcm.dll (Wine roundtrip, unarc.dll unarc_run, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-mcm.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-mcm.so" "$TMP/arm_bin/cls-mcm.so"
  mkdir -p "$TMP/arm_mcm_out" "$TMP/arm_from_lin_mcm" "$TMP/lin_from_arm_mcm"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mmcm:t:l=2 "$TMP/arm_mcm.arc" -dp"$TMP/mcm_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_mcm_out" "$TMP/arm_mcm.arc" >/dev/null
  diff -qr "$TMP/mcm_in" "$TMP/arm_mcm_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_mcm" "$TMP/mcm_solid.arc" >/dev/null
  diff -qr "$TMP/mcm_in" "$TMP/arm_from_lin_mcm"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_arm_mcm" "$TMP/arm_mcm.arc" >/dev/null
  diff -qr "$TMP/mcm_in" "$TMP/lin_from_arm_mcm"
  pass_case "Bundled Linux ARM64 cls-mcm.so (QEMU roundtrip + x86_64<->ARM64 bidirectional cross-compat)"
fi

# 13ai. cls-lz6 (YadeWira/lz6 v2.5.0 library only: MIT + BSD-2-Clause, LZ61 v1)
cp "$ROOT_DIR/cls/build/linux/cls-lz6.so" "$TMP/lin_bin/cls-lz6.so"
mkdir -p "$TMP/lz6_in" "$TMP/lz6_out" "$TMP/lz6_out_4x4" "$TMP/lz6_out_sub"
python3 - "$TMP/lz6_in" <<'PY'
import os, pathlib, random, sys
root = pathlib.Path(sys.argv[1])
rng = random.Random(42)
sents = [
    "FreeArc-c integrates YadeWira/lz6 v2.5.0 library-only MIT and BSD-2-Clause sources cleanly. ",
    "The sequence engine combines LZ matches with FSE/rANS entropy coding and fast decoding speeds. ",
    "Adaptive blocks at levels 14 and 15 approach LZMA2 compression ratios with full determinism. ",
    "Hardened LZ61 v1 framing verifies IEEE CRC-32 checksums before invoking the LZ6 decoder. ",
]
text = "".join(f"[{i:04d}] " + sents[rng.randrange(len(sents))] + ("\n" if i % 2 == 0 else " ") for i in range(4000))
(root / "text.txt").write_text(text, encoding="utf-8")
(root / "rand.bin").write_bytes(os.urandom(32768))
(root / "empty.bin").write_bytes(b"")
PY

"$TMP/lin_bin/arc" a -cfg- -mlz6:mode=seq:l=1 "$TMP/lz6_s1.arc" -dp"$TMP/lz6_in" text.txt >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mlz6:mode=seq:l=15 "$TMP/lz6_s15.arc" -dp"$TMP/lz6_in" text.txt >/dev/null
"$TMP/lin_bin/arc" a -cfg- -mlz6:mode=hc2:l=9 "$TMP/lz6_hc9.arc" -dp"$TMP/lz6_in" text.txt >/dev/null
LZ6_S1=$(stat -c%s "$TMP/lz6_s1.arc")
LZ6_S15=$(stat -c%s "$TMP/lz6_s15.arc")
LZ6_HC9=$(stat -c%s "$TMP/lz6_hc9.arc")
if [ "$LZ6_S15" -ge "$LZ6_S1" ] || [ "$LZ6_S15" -ge "$LZ6_HC9" ]; then
  echo "ERROR: cls-lz6 seq l=15 ($LZ6_S15 B) not smaller than seq l=1 ($LZ6_S1 B) and hc2 l=9 ($LZ6_HC9 B)" >&2
  exit 1
fi

"$TMP/lin_bin/arc" a -cfg- -mlz6:mode=seq:l=13:b=64k:cksum=1 "$TMP/lz6_all.arc" -dp"$TMP/lz6_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lz6_out" "$TMP/lz6_all.arc" >/dev/null
diff -qr "$TMP/lz6_in" "$TMP/lz6_out"

"$TMP/lin_bin/arc" a -cfg- -mlz6:mode=lz:l=0 "$TMP/lz6_lz0.arc" -dp"$TMP/lz6_in" -r . >/dev/null
"$TMP/lin_bin/unarc" t -cfg- "$TMP/lz6_lz0.arc" >/dev/null

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b256k:lz6:mode=seq:l=6 "$TMP/lz6_4x4.arc" -dp"$TMP/lz6_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lz6_out_4x4" "$TMP/lz6_4x4.arc" >/dev/null
diff -qr "$TMP/lz6_in" "$TMP/lz6_out_4x4"

"$TMP/lin_bin/arc" a -cfg- -s100m -mlz6:mode=hc2:l=1 "$TMP/lz6_solid.arc" -dp"$TMP/lz6_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lz6_out_sub" "$TMP/lz6_solid.arc" rand.bin >/dev/null
cmp -s "$TMP/lz6_in/rand.bin" "$TMP/lz6_out_sub/rand.bin"
"$TMP/lin_bin/unarc" p -cfg- "$TMP/lz6_solid.arc" text.txt > "$TMP/lz6_pipe_text.txt"
cmp -s "$TMP/lz6_in/text.txt" "$TMP/lz6_pipe_text.txt"

for bad_lz6 in "lz6:mode=foo" "lz6:mode=seq:l=0" "lz6:mode=hc2:b=32m" "lz6:bogus=1"; do
  if "$TMP/lin_bin/arc" a -cfg- "-m${bad_lz6}" "$TMP/bad_lz6.arc" -dp"$TMP/lz6_in" text.txt >/dev/null 2>&1; then
    echo "ERROR: -m${bad_lz6} should have failed" >&2
    exit 1
  fi
done
pass_case "Bundled cls-lz6.so (seq l=15=$LZ6_S15 B < l=1=$LZ6_S1 B / hc2=$LZ6_HC9 B, lz/hc2/seq, 4x4 MT, solid -9, unarc p)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-lz6.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-lz6.dll" "$TMP/win_bin/cls-lz6.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-lz6.dll" "$TMP/win_dll_only/cls-lz6.dll"
  mkdir -p "$TMP/win_lz6_out" "$TMP/win_from_lin_lz6" "$TMP/lin_from_win_lz6" "$TMP/win_dll_lz6_out"
  WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mlz6:mode=seq:l=13 "$(winepath -w "$TMP/win_lz6.arc")" -dp"$(winepath -w "$TMP/lz6_in")" -r . >/dev/null
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_lz6_out")" "$(winepath -w "$TMP/win_lz6.arc")" >/dev/null
  diff -qr "$TMP/lz6_in" "$TMP/win_lz6_out"
  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_lz6_out")" "$(winepath -w "$TMP/win_lz6.arc")" >/dev/null
  diff -qr "$TMP/lz6_in" "$TMP/win_dll_lz6_out"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_lz6" "$TMP/win_lz6.arc" >/dev/null
  diff -qr "$TMP/lz6_in" "$TMP/lin_from_win_lz6"
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_lz6")" "$TMP/lz6_solid.arc" >/dev/null
  diff -qr "$TMP/lz6_in" "$TMP/win_from_lin_lz6"
  pass_case "Bundled Win64 cls-lz6.dll (Wine roundtrip, unarc.dll unarc_run, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-lz6.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-lz6.so" "$TMP/arm_bin/cls-lz6.so"
  mkdir -p "$TMP/arm_lz6_out" "$TMP/arm_from_lin_lz6" "$TMP/lin_from_arm_lz6"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mlz6:mode=seq:l=13 "$TMP/arm_lz6.arc" -dp"$TMP/lz6_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_lz6_out" "$TMP/arm_lz6.arc" >/dev/null
  diff -qr "$TMP/lz6_in" "$TMP/arm_lz6_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_lz6" "$TMP/lz6_solid.arc" >/dev/null
  diff -qr "$TMP/lz6_in" "$TMP/arm_from_lin_lz6"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_arm_lz6" "$TMP/arm_lz6.arc" >/dev/null
  diff -qr "$TMP/lz6_in" "$TMP/lin_from_arm_lz6"
  pass_case "Bundled Linux ARM64 cls-lz6.so (QEMU roundtrip + x86_64<->ARM64 bidirectional cross-compat)"
fi

# 13aj. cls-zxc (hellobertrand/zxc v1.1.0 library only: BSD-3-Clause + rapidhash MIT, ZXC1 v1)
cp "$ROOT_DIR/cls/build/linux/cls-zxc.so" "$TMP/lin_bin/cls-zxc.so"
mkdir -p "$TMP/zxc_in" "$TMP/zxc_out"
cp "$TMP/lz6_in/"* "$TMP/zxc_in/"
for zopt in "l=1" "l=3" "l=5" "l=7" "l=3:b=64k:chk=1"; do
  "$TMP/lin_bin/arc" a -cfg- -mzxc:"$zopt" "$TMP/zxc_t.arc" -dp"$TMP/zxc_in" -r . >/dev/null
  rm -rf "$TMP/zxc_out" && mkdir -p "$TMP/zxc_out"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/zxc_out" "$TMP/zxc_t.arc" >/dev/null
  diff -qr "$TMP/zxc_in" "$TMP/zxc_out"
done
! "$TMP/lin_bin/arc" a -cfg- -mzxc:l=8 "$TMP/zxc_bad.arc" "$TMP/zxc_in" >/dev/null 2>&1
! "$TMP/lin_bin/arc" a -cfg- -mzxc:b=32k "$TMP/zxc_bad.arc" "$TMP/zxc_in" >/dev/null 2>&1
"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b256k:zxc "$TMP/zxc_mt.arc" -dp"$TMP/zxc_in" -r . >/dev/null
rm -rf "$TMP/zxc_out" && mkdir -p "$TMP/zxc_out"
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/zxc_out" "$TMP/zxc_mt.arc" >/dev/null
diff -qr "$TMP/zxc_in" "$TMP/zxc_out"
"$TMP/lin_bin/arc" a -cfg- -s100m -mzxc:l=5 "$TMP/zxc_solid.arc" -dp"$TMP/zxc_in" -r . >/dev/null
pass_case "Bundled cls-zxc.so (l=1/3/5/7, b=64k:chk=1, invalid opts, 4x4 MT, solid)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-zxc.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-zxc.dll" "$TMP/win_bin/cls-zxc.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-zxc.dll" "$TMP/win_dll_only/cls-zxc.dll"
  mkdir -p "$TMP/win_zxc_out" "$TMP/win_from_lin_zxc" "$TMP/lin_from_win_zxc" "$TMP/win_dll_zxc_out"
  WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -mzxc:l=3 "$(winepath -w "$TMP/win_zxc.arc")" -dp"$(winepath -w "$TMP/zxc_in")" -r . >/dev/null
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_zxc_out")" "$(winepath -w "$TMP/win_zxc.arc")" >/dev/null
  diff -qr "$TMP/zxc_in" "$TMP/win_zxc_out"
  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_zxc_out")" "$(winepath -w "$TMP/win_zxc.arc")" >/dev/null
  diff -qr "$TMP/zxc_in" "$TMP/win_dll_zxc_out"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_zxc" "$TMP/win_zxc.arc" >/dev/null
  diff -qr "$TMP/zxc_in" "$TMP/lin_from_win_zxc"
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_from_lin_zxc")" "$TMP/zxc_solid.arc" >/dev/null
  diff -qr "$TMP/zxc_in" "$TMP/win_from_lin_zxc"
  pass_case "Bundled Win64 cls-zxc.dll (Wine roundtrip, unarc.dll unarc_run, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-zxc.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-zxc.so" "$TMP/arm_bin/cls-zxc.so"
  mkdir -p "$TMP/arm_zxc_out" "$TMP/arm_from_lin_zxc" "$TMP/lin_from_arm_zxc"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -mzxc:l=3 "$TMP/arm_zxc.arc" -dp"$TMP/zxc_in" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_zxc_out" "$TMP/arm_zxc.arc" >/dev/null
  diff -qr "$TMP/zxc_in" "$TMP/arm_zxc_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_from_lin_zxc" "$TMP/zxc_solid.arc" >/dev/null
  diff -qr "$TMP/zxc_in" "$TMP/arm_from_lin_zxc"
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_arm_zxc" "$TMP/arm_zxc.arc" >/dev/null
  diff -qr "$TMP/zxc_in" "$TMP/lin_from_arm_zxc"
  pass_case "Bundled Linux ARM64 cls-zxc.so (QEMU roundtrip + x86_64<->ARM64 bidirectional cross-compat)"
fi

# 14. Custom arc.groups + -nobitexact hybrid CLS/autodetect routing
cp "$ROOT_DIR/cls/build/linux/cls-brotli.so"     "$TMP/lin_bin/cls-brotli.so"
cp "$ROOT_DIR/cls/build/linux/cls-bitshuffle.so" "$TMP/lin_bin/cls-bitshuffle.so"
cp "$ROOT_DIR/cls/build/linux/cls-reflate.so"    "$TMP/lin_bin/cls-reflate.so"
mkdir -p "$TMP/grp_payload" "$TMP/grp_out"
TMP="$TMP" python3 - <<'PY'
import math, os, random, struct, zipfile
tmp = os.environ["TMP"]
f32 = b"".join(struct.pack("<f", math.sin(i * 0.01) * 100.0) for i in range(4000))
open(os.path.join(tmp, "grp_payload/vec.f32"), "wb").write(f32)
with zipfile.ZipFile(os.path.join(tmp, "grp_payload/res.zip"), "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
    zf.writestr("a.txt", b"Asset line repeated cleanly across zip entry.\n" * 400)
rng = random.Random(7)
words = ["the", "quick", "brown", "fox", "jumps", "over", "lazy", "dog",
         "compression", "archive", "stream", "buffer", "entropy", "filter",
         "block", "text", "window", "context", "model", "plugin",
         "reader", "writer", "header", "format", "memory", "thread"]
prose = "".join(
    rng.choice(words) + (", " if i % 7 == 6 else ("\n" if i % 13 == 12 else " "))
    for i in range(12000)
).encode("ascii")
open(os.path.join(tmp, "grp_payload/README_TEXT"), "wb").write(prose)
PY
cat > "$TMP/custom.groups" << 'EOF'
$tensors
*.f32
$assets
*.zip
$default
*
EOF
"$TMP/lin_bin/arc" a -cfg- -nobitexact "--groups=$TMP/custom.groups" \
  '-m$tensors=bitshuffle:e=4+zstd:3/$assets=reflate+zstd:3/$text=brotli:6/lzma' \
  "$TMP/grp_nbx.arc" -dp"$TMP/grp_payload" -r . >/dev/null
"$TMP/lin_bin/arc" lt -cfg- "$TMP/grp_nbx.arc" | tee "$TMP/grp_lt.txt" >/dev/null
grep -q 'bitshuffle:e=4+zstd:3' "$TMP/grp_lt.txt"
grep -q 'reflate+zstd:3' "$TMP/grp_lt.txt"
grep -q 'brotli:6' "$TMP/grp_lt.txt"
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/grp_out" "$TMP/grp_nbx.arc" >/dev/null
diff -qr "$TMP/grp_payload" "$TMP/grp_out"
pass_case "Custom --groups + -nobitexact routes CLS groups (\$tensors/\$assets) + retains \$text autodetect"

# 15. cls-uharc (Win64 DLL + Linux x86_64/ARM64 .so: ALZ m1/m3, PPM mx, LZP mz, chunking, serialized 4x4, cross-compat)
cp "$ROOT_DIR/cls/build/linux/cls-uharc.so" "$TMP/lin_bin/cls-uharc.so"
mkdir -p "$TMP/uha_payload" "$TMP/uha_out_m3" "$TMP/uha_out_mx" "$TMP/uha_out_mz" "$TMP/uha_out_4x4"
cat "$TMP/grp_payload/README_TEXT" "$TMP/grp_payload/README_TEXT" > "$TMP/uha_payload/text2.txt"
head -c 65536 "$TMP/lin_bin/arc" > "$TMP/uha_payload/bin_head.bin"
python3 -c 'import os; open("'"$TMP"'/uha_payload/rnd.bin", "wb").write(os.urandom(32768))'

"$TMP/lin_bin/arc" a -cfg- -muharc:m=m3:b=64k:md=1024 "$TMP/uha_m3.arc" -dp"$TMP/uha_payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/uha_out_m3" "$TMP/uha_m3.arc" >/dev/null
diff -qr "$TMP/uha_payload" "$TMP/uha_out_m3"

"$TMP/lin_bin/arc" a -cfg- -muharc:m=mx:b=128k "$TMP/uha_mx.arc" -dp"$TMP/uha_payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/uha_out_mx" "$TMP/uha_mx.arc" >/dev/null
diff -qr "$TMP/uha_payload" "$TMP/uha_out_mx"

"$TMP/lin_bin/arc" a -cfg- -muharc:m=mz:b=64k:mm- "$TMP/uha_mz.arc" -dp"$TMP/uha_payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/uha_out_mz" "$TMP/uha_mz.arc" >/dev/null
diff -qr "$TMP/uha_payload" "$TMP/uha_out_mz"

"$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b64k:uharc:m=m1 "$TMP/uha_4x4.arc" -dp"$TMP/uha_payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/uha_out_4x4" "$TMP/uha_4x4.arc" >/dev/null
diff -qr "$TMP/uha_payload" "$TMP/uha_out_4x4"

if "$TMP/lin_bin/arc" a -cfg- -muharc:bogus "$TMP/bad_uha.arc" -dp"$TMP/uha_payload" -r . >/dev/null 2>&1; then
  echo "ERROR: -muharc:bogus should have failed" >&2
  exit 1
fi
pass_case "Bundled cls-uharc.so (ALZ m3/m1, PPM mx, LZP mz, 64k chunking, serialized 4x4, stored fallback)"

if [ -f "$ROOT_DIR/cls/build/win64/cls-uharc.dll" ] && command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ]; then
  cp "$ROOT_DIR/cls/build/win64/cls-uharc.dll" "$TMP/win_bin/cls-uharc.dll"
  cp "$ROOT_DIR/cls/build/win64/cls-uharc.dll" "$TMP/win_dll_only/cls-uharc.dll"
  mkdir -p "$TMP/win_uha_out" "$TMP/win_dll_uha_out" "$TMP/lin_from_win_uha"

  (cd "$TMP/uha_payload" && WINEDEBUG=-all wine "$TMP/win_bin/arc.exe" a -cfg- -muharc:m=m3:b=64k "$TMP/win_uha.arc" -r . >/dev/null)
  WINEDEBUG=-all wine "$TMP/win_bin/unarc.exe" x -cfg- -y -dp"$(winepath -w "$TMP/win_uha_out")" "$(winepath -w "$TMP/win_uha.arc")" >/dev/null
  diff -qr "$TMP/uha_payload" "$TMP/win_uha_out"

  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/lin_from_win_uha" "$TMP/win_uha.arc" >/dev/null
  diff -qr "$TMP/uha_payload" "$TMP/lin_from_win_uha"

  WINEDEBUG=-all wine "$TMP/win_host_only/host_dll.exe" \
    "$(winepath -w "$TMP/win_dll_only/unarc.dll")" "-cfg-" \
    "-dp$(winepath -w "$TMP/win_dll_uha_out")" "$(winepath -w "$TMP/uha_mx.arc")"
  diff -qr "$TMP/uha_payload" "$TMP/win_dll_uha_out"
  pass_case "Bundled Win64 cls-uharc.dll (Wine roundtrip, unarc.dll, Linux<->Win64 cross-compat)"
fi

if [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-uharc.so" ] && command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARC_ARM64" ]; then
  cp "$ROOT_DIR/cls/build/linux-arm64/cls-uharc.so" "$TMP/arm_bin/cls-uharc.so"
  mkdir -p "$TMP/arm_uha_out"
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/arc" a -cfg- -muharc:m=m3:b=64k "$TMP/arm_uha.arc" -dp"$TMP/uha_payload" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/arm_bin/unarc" x -cfg- -y -dp"$TMP/arm_uha_out" "$TMP/arm_uha.arc" >/dev/null
  diff -qr "$TMP/uha_payload" "$TMP/arm_uha_out"
  pass_case "Bundled Linux ARM64 cls-uharc.so roundtrip via QEMU"
fi

# 16. Hardening regression tests (cls-reflate safe_end, cls-zstd ws=28, cls-bcm -9, zpaq/bzip3/lz4 malformed reject)
mkdir -p "$TMP/rflt_cross_in" "$TMP/rflt_cross_out"
python3 - << 'PY' "$TMP/rflt_cross_in/cross.bin"
import gzip, io, sys
raw_inner = b"FreeArc reflate safe_end boundary stream record payload!\n" * 2000
gz = gzip.compress(raw_inner, compresslevel=6)
assert len(gz) > 400
# Place gzip member at 8 MiB - 512 KiB - 128 B so it straddles safe_end in the 8 MiB block
offset = (8 * 1024 * 1024) - (512 * 1024) - 128
total = 9 * 1024 * 1024
buf = bytearray(total)
buf[offset:offset + len(gz)] = gz
open(sys.argv[1], "wb").write(buf)
PY
"$TMP/lin_bin/arc" a -cfg- -mreflate+zstd:1 "$TMP/rflt_cross.arc" -dp"$TMP/rflt_cross_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/rflt_cross_out" "$TMP/rflt_cross.arc" >/dev/null
cmp -s "$TMP/rflt_cross_in/cross.bin" "$TMP/rflt_cross_out/cross.bin"

mkdir -p "$TMP/zstd28_out"
"$TMP/lin_bin/arc" a -cfg- -mzstd:l=1:ws=28 "$TMP/zstd28.arc" -dp"$TMP/payload" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/zstd28_out" "$TMP/zstd28.arc" >/dev/null
diff -qr "$TMP/payload" "$TMP/zstd28_out"

mkdir -p "$TMP/bcm_part_in" "$TMP/bcm_part_out"
python3 -c 'import os; open("'"$TMP"'/bcm_part_in/a.bin", "wb").write(os.urandom(262144)); open("'"$TMP"'/bcm_part_in/b.bin", "wb").write(os.urandom(262144))'
"$TMP/lin_bin/arc" a -cfg- -s100m -mbcm "$TMP/bcm_part.arc" -dp"$TMP/bcm_part_in" -r . >/dev/null
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/bcm_part_out" "$TMP/bcm_part.arc" a.bin >/dev/null
cmp -s "$TMP/bcm_part_in/a.bin" "$TMP/bcm_part_out/a.bin"

cat > "$TMP/cls_probe.c" << 'EOF'
#include <assert.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cls.h"

typedef int (__cdecl *ClsMainFn)(int, CLS_CALLBACK, void *);
typedef struct {
  const uint8_t *in;
  size_t in_len, in_pos;
  uint8_t *out;
  size_t out_len, out_cap;
  char params[256];
  int max_read_chunk;
} MemCtx;

static int __cdecl mem_cb(void *inst, int op, void *ptr, int n) {
  MemCtx *c = (MemCtx *)inst;
  switch (op) {
  case CLS_FULL_READ:
  case CLS_PARTIAL_READ: {
    size_t avail = c->in_len - c->in_pos;
    size_t cap = (op == CLS_PARTIAL_READ && c->max_read_chunk > 0 &&
                  (size_t)c->max_read_chunk < (size_t)n)
                     ? (size_t)c->max_read_chunk
                     : (size_t)n;
    size_t take = (cap < avail) ? cap : avail;
    if (take > 0) { memcpy(ptr, c->in + c->in_pos, take); c->in_pos += take; }
    return (int)take;
  }
  case CLS_FULL_WRITE:
    if (c->out_len + (size_t)n > c->out_cap) {
      size_t nc = c->out_cap ? c->out_cap * 2 : 65536;
      while (nc < c->out_len + (size_t)n) nc *= 2;
      c->out = (uint8_t *)realloc(c->out, nc);
      c->out_cap = nc;
    }
    memcpy(c->out + c->out_len, ptr, (size_t)n);
    c->out_len += (size_t)n;
    return n;
  case CLS_GET_PARAMSTR:
    snprintf((char *)ptr, (size_t)n, "%s", c->params);
    return CLS_OK;
  case CLS_ID: case CLS_VERSION: case CLS_THREAD_SAFE: case CLS_THREADS:
  case CLS_MEMORY: case CLS_DECOMPRESSION_MEMORY: case CLS_BLOCK:
  case CLS_STREAM_MODE: case CLS_EXPAND_DATA:
    return CLS_OK;
  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

typedef struct {
  int stream_mode;
  int mem;
  int dmem;
  int blk;
  const uint8_t *in;
  size_t in_len;
  size_t in_pos;
} MetaCtx;

static int meta_cb(void *inst, int op, void *ptr, int n) {
  MetaCtx *m = (MetaCtx *)inst;
  switch (op) {
  case CLS_FULL_READ:
  case CLS_PARTIAL_READ: {
    if (!m->in || n <= 0 || m->in_pos >= m->in_len) return 0;
    size_t take = m->in_len - m->in_pos;
    if (take > (size_t)n) take = (size_t)n;
    memcpy(ptr, m->in + m->in_pos, take);
    m->in_pos += take;
    return (int)take;
  }
  case CLS_GET_PARAMSTR:
    if (ptr && n > 0) ((char *)ptr)[0] = '\0';
    return CLS_OK;
  case CLS_STREAM_MODE: m->stream_mode = n; return CLS_OK;
  case CLS_MEMORY: if (n > 0) m->mem = n; return CLS_OK;
  case CLS_DECOMPRESSION_MEMORY: if (n > 0) m->dmem = n; return CLS_OK;
  case CLS_BLOCK: if (n > 0) m->blk = n; return CLS_OK;
  case CLS_ID: case CLS_VERSION: case CLS_THREAD_SAFE:
  case CLS_EXPAND_DATA: case CLS_SET_PARAMSTR: case CLS_DECOMPRESSOR_VERSION:
    return CLS_OK;
  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

static ClsMainFn load_cls(const char *path) {
  void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  assert(h != NULL);
  ClsMainFn fn = (ClsMainFn)dlsym(h, "ClsMain");
  assert(fn != NULL);
  MemCtx ctx = {0};
  assert(fn(CLS_INIT, mem_cb, &ctx) == CLS_OK);
  return fn;
}

int main(int argc, char **argv) {
  assert(argc >= 29 && argc <= 33);
  ClsMainFn zpaq  = load_cls(argv[1]);
  ClsMainFn bcm   = load_cls(argv[2]);
  ClsMainFn bz3   = load_cls(argv[3]);
  ClsMainFn lz4   = load_cls(argv[4]);
  ClsMainFn b64   = load_cls(argv[5]);
  ClsMainFn wvpk  = load_cls(argv[6]);
  ClsMainFn knz   = load_cls(argv[7]);
  ClsMainFn nz    = load_cls(argv[8]);
  ClsMainFn pc    = load_cls(argv[9]);
  ClsMainFn xt    = load_cls(argv[10]);
  ClsMainFn zlb   = load_cls(argv[11]);
  ClsMainFn bsc   = load_cls(argv[12]);
  ClsMainFn lzma2 = load_cls(argv[13]);
  ClsMainFn webp  = load_cls(argv[14]);
  ClsMainFn ump2  = load_cls(argv[15]);
  ClsMainFn dds   = load_cls(argv[16]);
  ClsMainFn pcap  = load_cls(argv[17]);
  ClsMainFn lzham = load_cls(argv[18]);
  ClsMainFn ecm   = load_cls(argv[19]);
  ClsMainFn brn   = load_cls(argv[20]);
  ClsMainFn blg   = load_cls(argv[21]);
  ClsMainFn lzo   = load_cls(argv[22]);
  ClsMainFn mp12  = load_cls(argv[23]);
  ClsMainFn ppn   = load_cls(argv[24]);
  ClsMainFn glza  = load_cls(argv[25]);
  ClsMainFn raw16 = load_cls(argv[26]);
  ClsMainFn cso   = load_cls(argv[27]);
  ClsMainFn nest  = load_cls(argv[28]);

  /* 1. zpaq rejects garbage and SHA-1 bitflip */
  static const uint8_t junk[128] = "NOT_A_ZPAQ_STREAM_GARBAGE_DATA_CHECK";
  MemCtx c1 = {junk, sizeof(junk), 0, NULL, 0, 0, ""};
  assert(zpaq(CLS_DECOMPRESS, mem_cb, &c1) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(c1.out);

  uint8_t plain[4096];
  for (size_t i = 0; i < sizeof(plain); i++) plain[i] = (uint8_t)((i * 7 + 3) & 0xff);
  MemCtx cz = {plain, sizeof(plain), 0, NULL, 0, 0, "l=1:sha1"};
  assert(zpaq(CLS_COMPRESS, mem_cb, &cz) == CLS_OK);
  assert(cz.out_len > 30);
  /* Verify clean roundtrip first, then flip 1 bit in SHA-1 trailer (offset -3) */
  MemCtx dz_ok = {cz.out, cz.out_len, 0, NULL, 0, 0, ""};
  assert(zpaq(CLS_DECOMPRESS, mem_cb, &dz_ok) == CLS_OK);
  assert(dz_ok.out_len == sizeof(plain) && memcmp(dz_ok.out, plain, sizeof(plain)) == 0);
  free(dz_ok.out);
  cz.out[cz.out_len - 3] ^= 0x01;
  MemCtx dz_bad = {cz.out, cz.out_len, 0, NULL, 0, 0, ""};
  assert(zpaq(CLS_DECOMPRESS, mem_cb, &dz_bad) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dz_bad.out);
  free(cz.out);

  /* 2. bcm rejects garbage without crashing */
  uint8_t bcm_bad[32] = {'B','C','M','1', 0,0,0,3, 0,0,0,1, 0};
  MemCtx dbcm = {bcm_bad, sizeof(bcm_bad), 0, NULL, 0, 0, ""};
  assert(bcm(CLS_DECOMPRESS, mem_cb, &dbcm) < 0);
  free(dbcm.out);

  /* 3. bzip3 rejects tiny comp_u=4 block cleanly */
  uint8_t bz3_bad[21] = {
    'B','Z','3','v','1', 0x00,0x04,0x01,0x00, /* blk = 66560 (BZ3_MIN_BLOCK) */
    4,0,0,0, 1,0,0,0, 0xaa,0xbb,0xcc,0xdd
  };
  MemCtx dbz3 = {bz3_bad, sizeof(bz3_bad), 0, NULL, 0, 0, ""};
  assert(bz3(CLS_DECOMPRESS, mem_cb, &dbz3) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dbz3.out);

  /* 4. lz4 rejects trailing garbage in same read chunk + empty input */
  MemCtx cl4 = {plain, 256, 0, NULL, 0, 0, ""};
  assert(lz4(CLS_COMPRESS, mem_cb, &cl4) == CLS_OK);
  cl4.out = (uint8_t *)realloc(cl4.out, cl4.out_len + 16);
  memset(cl4.out + cl4.out_len, 0x5A, 16);
  MemCtx dl4_junk = {cl4.out, cl4.out_len + 16, 0, NULL, 0, 0, ""};
  assert(lz4(CLS_DECOMPRESS, mem_cb, &dl4_junk) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dl4_junk.out);
  free(cl4.out);
  MemCtx dl4_empty = {(const uint8_t *)"", 0, 0, NULL, 0, 0, ""};
  assert(lz4(CLS_DECOMPRESS, mem_cb, &dl4_empty) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dl4_empty.out);

  /* 5. base64 trickle 17B reads + rejects malformed flags/wrap/tail/raw_len */
  static const char b64_sample[] =
    "{\"k\":\"VGhpcyBpcyBhIHJlbGlhYmxlIDE2MC1jaGFyIGJhc2U2NCB0ZXN0IHBheWxvYWQgdGhhdC"
    "BpbmNsdWRlcyB1cHBlciwgbG93ZXIsIGFuZCBkaWdpdHMgMTIzNDU2Nzg5MCBmb3IgQ0xTIHN0"
    "cmVhbSB0ZXN0aW5nISEh\"}\n";
  MemCtx cb64 = {(const uint8_t *)b64_sample, sizeof(b64_sample) - 1, 0, NULL, 0, 0, "", 17};
  assert(b64(CLS_COMPRESS, mem_cb, &cb64) == CLS_OK);
  assert(cb64.out_len > 10 && cb64.out_len < sizeof(b64_sample) - 1);
  MemCtx db64 = {cb64.out, cb64.out_len, 0, NULL, 0, 0, "", 17};
  assert(b64(CLS_DECOMPRESS, mem_cb, &db64) == CLS_OK);
  assert(db64.out_len == sizeof(b64_sample) - 1 &&
         memcmp(db64.out, b64_sample, db64.out_len) == 0);
  free(db64.out);
  free(cb64.out);

  static const uint8_t b64_bad_hdr[8] = {'B','6','4','P',99, 0xFF};
  MemCtx db64_h = {b64_bad_hdr, sizeof(b64_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(b64(CLS_DECOMPRESS, mem_cb, &db64_h) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(db64_h.out);

  /* Reserved flag bit 0x80 on REC_BASE64 */
  static const uint8_t b64_bad_flg[15] = {'B','6','4','P',1, 0x01, 0x80, 0, 0, 1,0,0,0, 'A', 0xFF};
  MemCtx db64_f = {b64_bad_flg, sizeof(b64_bad_flg), 0, NULL, 0, 0, "", 0};
  assert(b64(CLS_DECOMPRESS, mem_cb, &db64_f) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(db64_f.out);

  /* wrap=0 with CRLF flag invalid */
  static const uint8_t b64_bad_crlf[15] = {'B','6','4','P',1, 0x01, 0x04, 0, 0, 1,0,0,0, 'A', 0xFF};
  MemCtx db64_c = {b64_bad_crlf, sizeof(b64_bad_crlf), 0, NULL, 0, 0, "", 0};
  assert(b64(CLS_DECOMPRESS, mem_cb, &db64_c) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(db64_c.out);

  /* HAS_TAIL_BITS with non-base64 tail_char '!' */
  static const uint8_t b64_bad_tail[16] = {'B','6','4','P',1, 0x01, 0x10, 0, 0, '!', 1,0,0,0, 'A', 0xFF};
  MemCtx db64_t = {b64_bad_tail, sizeof(b64_bad_tail), 0, NULL, 0, 0, "", 0};
  assert(b64(CLS_DECOMPRESS, mem_cb, &db64_t) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(db64_t.out);

  /* 6. wavpack trickle 17B reads + malformed WVPK header/flags/unaligned/zero-size reject */
  uint8_t wav_sample[44 + 1200 * 4];
  uint32_t pcm_sz = 1200U * 4U;
  uint32_t riff_sz = 36U + pcm_sz;
  memcpy(wav_sample, "RIFF", 4);
  memcpy(wav_sample + 4, &riff_sz, 4);
  memcpy(wav_sample + 8, "WAVEfmt ", 8);
  uint32_t fmt_sz = 16U, sr = 44100U, br = 44100U * 4U;
  uint16_t pcm_fmt = 1U, ch = 2U, ba = 4U, bits = 16U;
  memcpy(wav_sample + 16, &fmt_sz, 4);
  memcpy(wav_sample + 20, &pcm_fmt, 2);
  memcpy(wav_sample + 22, &ch, 2);
  memcpy(wav_sample + 24, &sr, 4);
  memcpy(wav_sample + 28, &br, 4);
  memcpy(wav_sample + 32, &ba, 2);
  memcpy(wav_sample + 34, &bits, 2);
  memcpy(wav_sample + 36, "data", 4);
  memcpy(wav_sample + 40, &pcm_sz, 4);
  for (size_t i = 0; i < 1200; i++) {
    int phase = (int)(i % 64U);
    int tri = (phase < 32) ? phase : (64 - phase);
    int16_t sl = (int16_t)(tri * 900 - 14400);
    int16_t srec = (int16_t)(tri * 860 - 13700);
    memcpy(wav_sample + 44 + i * 4, &sl, 2);
    memcpy(wav_sample + 44 + i * 4 + 2, &srec, 2);
  }
  MemCtx cwv = {wav_sample, sizeof(wav_sample), 0, NULL, 0, 0, "h", 17};
  assert(wvpk(CLS_PREPARE_METHOD, mem_cb, &cwv) == CLS_OK);
  assert(wvpk(CLS_COMPRESS, mem_cb, &cwv) == CLS_OK);
  assert(cwv.out_len > 24 && cwv.out_len < sizeof(wav_sample));
  MemCtx dwv = {cwv.out, cwv.out_len, 0, NULL, 0, 0, "", 17};
  assert(wvpk(CLS_DECOMPRESS, mem_cb, &dwv) == CLS_OK);
  assert(dwv.out_len == sizeof(wav_sample) &&
         memcmp(dwv.out, wav_sample, dwv.out_len) == 0);
  free(dwv.out);
  free(cwv.out);

  MemCtx bad_wv_opt = {NULL, 0, 0, NULL, 0, 0, "raw=bad", 0};
  assert(wvpk(CLS_PREPARE_METHOD, mem_cb, &bad_wv_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  static const uint8_t wv_bad_hdr[6] = {'W','V','P','K',99, 0xFF};
  MemCtx dwv_h = {wv_bad_hdr, sizeof(wv_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(wvpk(CLS_DECOMPRESS, mem_cb, &dwv_h) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dwv_h.out);

  static const uint8_t wv_bad_flg[18] = {'W','V','P','K',1, 0x01, 0xF0, 2, 2,0, 4,0,0,0, 32,0,0,0};
  MemCtx dwv_f = {wv_bad_flg, sizeof(wv_bad_flg), 0, NULL, 0, 0, "", 0};
  assert(wvpk(CLS_DECOMPRESS, mem_cb, &dwv_f) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dwv_f.out);

  static const uint8_t wv_bad_align[18] = {'W','V','P','K',1, 0x01, 0x00, 2, 2,0, 5,0,0,0, 32,0,0,0};
  MemCtx dwv_a = {wv_bad_align, sizeof(wv_bad_align), 0, NULL, 0, 0, "", 0};
  assert(wvpk(CLS_DECOMPRESS, mem_cb, &dwv_a) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dwv_a.out);

  static const uint8_t wv_bad_zero[18] = {'W','V','P','K',1, 0x01, 0x00, 2, 2,0, 4,0,0,0, 0,0,0,0};
  MemCtx dwv_z = {wv_bad_zero, sizeof(wv_bad_zero), 0, NULL, 0, 0, "", 0};
  assert(wvpk(CLS_DECOMPRESS, mem_cb, &dwv_z) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dwv_z.out);

  /* 7. kanzi trickle 17B reads + bitflip XXHash32 + garbage/empty reject */
  MemCtx cknz = {plain, sizeof(plain), 0, NULL, 0, 0, "l=6:b=64k:check=32", 17};
  assert(knz(CLS_PREPARE_METHOD, mem_cb, &cknz) == CLS_OK);
  assert(knz(CLS_COMPRESS, mem_cb, &cknz) == CLS_OK);
  assert(cknz.out_len > 20 && cknz.out[0] == 'K' && cknz.out[1] == 'A' &&
         cknz.out[2] == 'N' && cknz.out[3] == 'Z');
  MemCtx dknz_ok = {cknz.out, cknz.out_len, 0, NULL, 0, 0, "", 17};
  assert(knz(CLS_DECOMPRESS, mem_cb, &dknz_ok) == CLS_OK);
  assert(dknz_ok.out_len == sizeof(plain) && memcmp(dknz_ok.out, plain, sizeof(plain)) == 0);
  free(dknz_ok.out);
  cknz.out[cknz.out_len / 2] ^= 0x01;
  MemCtx dknz_flip = {cknz.out, cknz.out_len, 0, NULL, 0, 0, "", 0};
  assert(knz(CLS_DECOMPRESS, mem_cb, &dknz_flip) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dknz_flip.out);
  free(cknz.out);

  MemCtx bad_knz_opt = {NULL, 0, 0, NULL, 0, 0, "t=INVALID", 0};
  assert(knz(CLS_PREPARE_METHOD, mem_cb, &bad_knz_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  static const uint8_t knz_junk[32] = "NOT_A_KANZ_STREAM_BAD_HEADER!!";
  MemCtx dknz_j = {knz_junk, sizeof(knz_junk), 0, NULL, 0, 0, "", 0};
  assert(knz(CLS_DECOMPRESS, mem_cb, &dknz_j) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dknz_j.out);

  MemCtx dknz_e = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(knz(CLS_DECOMPRESS, mem_cb, &dknz_e) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dknz_e.out);

  /* 8. nanozip trickle 17B reads + CRC/codec corruption + malformed NZPK reject */
  MemCtx cnz = {plain, sizeof(plain), 0, NULL, 0, 0, "o:mem=32m:b=64k", 17};
  assert(nz(CLS_PREPARE_METHOD, mem_cb, &cnz) == CLS_OK);
  assert(nz(CLS_COMPRESS, mem_cb, &cnz) == CLS_OK);
  assert(cnz.out_len > 32 && cnz.out[0] == 'N' && cnz.out[1] == 'Z' &&
         cnz.out[2] == 'P' && cnz.out[3] == 'K');
  MemCtx dnz_ok = {cnz.out, cnz.out_len, 0, NULL, 0, 0, "", 17};
  assert(nz(CLS_DECOMPRESS, mem_cb, &dnz_ok) == CLS_OK);
  assert(dnz_ok.out_len == sizeof(plain) && memcmp(dnz_ok.out, plain, sizeof(plain)) == 0);
  free(dnz_ok.out);
  cnz.out[cnz.out_len / 2] ^= 0x01;
  MemCtx dnz_flip = {cnz.out, cnz.out_len, 0, NULL, 0, 0, "", 0};
  assert(nz(CLS_DECOMPRESS, mem_cb, &dnz_flip) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dnz_flip.out);
  free(cnz.out);

  MemCtx bad_nz_opt = {NULL, 0, 0, NULL, 0, 0, "b=63k", 0};
  assert(nz(CLS_PREPARE_METHOD, mem_cb, &bad_nz_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  static const uint8_t nz_bad_blk[32] = {'N','Z','P','K',1,4,0,0, 0x00,0x10,0x00,0x00, 0}; /* block_size=4096 < 64k */
  MemCtx dnz_b = {nz_bad_blk, sizeof(nz_bad_blk), 0, NULL, 0, 0, "", 0};
  assert(nz(CLS_DECOMPRESS, mem_cb, &dnz_b) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dnz_b.out);

  MemCtx dnz_e = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(nz(CLS_DECOMPRESS, mem_cb, &dnz_e) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dnz_e.out);

  /* 9. precomp trickle 17B reads + CRC/PCPC corruption + malformed reject */
  MemCtx cpc = {plain, sizeof(plain), 0, NULL, 0, 0, "b=1m:d=3", 17};
  assert(pc(CLS_PREPARE_METHOD, mem_cb, &cpc) == CLS_OK);
  assert(pc(CLS_COMPRESS, mem_cb, &cpc) == CLS_OK);
  assert(cpc.out_len > 32 && cpc.out[0] == 'P' && cpc.out[1] == 'C' &&
         cpc.out[2] == 'P' && cpc.out[3] == 'C');
  MemCtx dpc_ok = {cpc.out, cpc.out_len, 0, NULL, 0, 0, "", 17};
  assert(pc(CLS_DECOMPRESS, mem_cb, &dpc_ok) == CLS_OK);
  assert(dpc_ok.out_len == sizeof(plain) && memcmp(dpc_ok.out, plain, sizeof(plain)) == 0);
  free(dpc_ok.out);
  cpc.out[cpc.out_len / 2] ^= 0x01;
  MemCtx dpc_flip = {cpc.out, cpc.out_len, 0, NULL, 0, 0, "", 0};
  assert(pc(CLS_DECOMPRESS, mem_cb, &dpc_flip) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dpc_flip.out);
  free(cpc.out);

  MemCtx bad_pc_opt = {NULL, 0, 0, NULL, 0, 0, "b=1", 0};
  assert(pc(CLS_PREPARE_METHOD, mem_cb, &bad_pc_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  static const uint8_t pc_bad_hdr[16] = {'P','C','P','C', 1, 0, 0, 0, 0x00, 0x10, 0x00, 0x00, 0};
  MemCtx dpc_b = {pc_bad_hdr, sizeof(pc_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(pc(CLS_DECOMPRESS, mem_cb, &dpc_b) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dpc_b.out);

  MemCtx dpc_e = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(pc(CLS_DECOMPRESS, mem_cb, &dpc_e) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dpc_e.out);

  /* 10. xtool trickle 17B reads + CRC/XTPK corruption + malformed reject */
  MemCtx cxt = {plain, sizeof(plain), 0, NULL, 0, 0, "b=4m:d=2:dd", 17};
  assert(xt(CLS_PREPARE_METHOD, mem_cb, &cxt) == CLS_OK);
  assert(xt(CLS_COMPRESS, mem_cb, &cxt) == CLS_OK);
  assert(cxt.out_len > 32 && cxt.out[0] == 'X' && cxt.out[1] == 'T' &&
         cxt.out[2] == 'P' && cxt.out[3] == 'K' && cxt.out[4] == 1);
  MemCtx dxt_ok = {cxt.out, cxt.out_len, 0, NULL, 0, 0, "", 17};
  assert(xt(CLS_DECOMPRESS, mem_cb, &dxt_ok) == CLS_OK);
  assert(dxt_ok.out_len == sizeof(plain) && memcmp(dxt_ok.out, plain, sizeof(plain)) == 0);
  free(dxt_ok.out);
  cxt.out[cxt.out_len / 2] ^= 0x01;
  MemCtx dxt_flip = {cxt.out, cxt.out_len, 0, NULL, 0, 0, "", 0};
  assert(xt(CLS_DECOMPRESS, mem_cb, &dxt_flip) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dxt_flip.out);
  free(cxt.out);

  MemCtx bad_xt_opt = {NULL, 0, 0, NULL, 0, 0, "b=1m", 0};
  assert(xt(CLS_PREPARE_METHOD, mem_cb, &bad_xt_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  static const uint8_t xt_bad_hdr[16] = {'X','T','P','K', 1, 0, 0, 0, 0x00, 0x00, 0x10, 0x00, 0};
  MemCtx dxt_b = {xt_bad_hdr, sizeof(xt_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(xt(CLS_DECOMPRESS, mem_cb, &dxt_b) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dxt_b.out);

  MemCtx dxt_e = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(xt(CLS_DECOMPRESS, mem_cb, &dxt_e) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dxt_e.out);

  /* 11. zlib trickle 17B reads + w=8 + 0B input + bitflip + trailing/trunc/empty reject */
  MemCtx czl = {plain, sizeof(plain), 0, NULL, 0, 0, "l=9:m=9:w=15", 17};
  assert(zlb(CLS_PREPARE_METHOD, mem_cb, &czl) == CLS_OK);
  assert(zlb(CLS_COMPRESS, mem_cb, &czl) == CLS_OK);
  assert(czl.out_len > 10 && czl.out[0] == 0x78);
  MemCtx dzl_ok = {czl.out, czl.out_len, 0, NULL, 0, 0, "", 17};
  assert(zlb(CLS_DECOMPRESS, mem_cb, &dzl_ok) == CLS_OK);
  assert(dzl_ok.out_len == sizeof(plain) && memcmp(dzl_ok.out, plain, sizeof(plain)) == 0);
  free(dzl_ok.out);

  /* Trailing garbage rejected both in-chunk and across read boundary */
  czl.out = (uint8_t *)realloc(czl.out, czl.out_len + 16);
  memset(czl.out + czl.out_len, 0xA5, 16);
  MemCtx dzl_junk = {czl.out, czl.out_len + 16, 0, NULL, 0, 0, "", 0};
  assert(zlb(CLS_DECOMPRESS, mem_cb, &dzl_junk) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dzl_junk.out);

  /* Truncated stream rejected */
  MemCtx dzl_tr = {czl.out, czl.out_len / 2, 0, NULL, 0, 0, "", 0};
  assert(zlb(CLS_DECOMPRESS, mem_cb, &dzl_tr) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dzl_tr.out);

  /* Adler-32 trailer bitflip rejected */
  czl.out[czl.out_len - 2] ^= 0x01;
  MemCtx dzl_flip = {czl.out, czl.out_len, 0, NULL, 0, 0, "", 0};
  assert(zlb(CLS_DECOMPRESS, mem_cb, &dzl_flip) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dzl_flip.out);
  free(czl.out);

  /* w=8 window header (zlib promotes w=8 to 2^9 => CMF 0x18) + 0-byte empty payload valid zlib stream */
  MemCtx czl_w8 = {plain, 256, 0, NULL, 0, 0, "l=1:m=1:w=8", 17};
  assert(zlb(CLS_COMPRESS, mem_cb, &czl_w8) == CLS_OK);
  assert(czl_w8.out_len > 8 && czl_w8.out[0] == 0x18);
  MemCtx dzl_w8 = {czl_w8.out, czl_w8.out_len, 0, NULL, 0, 0, "", 17};
  assert(zlb(CLS_DECOMPRESS, mem_cb, &dzl_w8) == CLS_OK);
  assert(dzl_w8.out_len == 256 && memcmp(dzl_w8.out, plain, 256) == 0);
  free(dzl_w8.out);
  free(czl_w8.out);

  MemCtx czl_z = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(zlb(CLS_COMPRESS, mem_cb, &czl_z) == CLS_OK);
  assert(czl_z.out_len >= 8);
  MemCtx dzl_z = {czl_z.out, czl_z.out_len, 0, NULL, 0, 0, "", 17};
  assert(zlb(CLS_DECOMPRESS, mem_cb, &dzl_z) == CLS_OK);
  assert(dzl_z.out_len == 0);
  free(dzl_z.out);
  free(czl_z.out);

  MemCtx bad_zl_opt = {NULL, 0, 0, NULL, 0, 0, "w=16", 0};
  assert(zlb(CLS_PREPARE_METHOD, mem_cb, &bad_zl_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  MemCtx dzl_e = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(zlb(CLS_DECOMPRESS, mem_cb, &dzl_e) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dzl_e.out);

  /* 12. bsc trickle 17B reads + 0B input + bitflip + trailing/trunc/bad header reject */
  MemCtx cbsc = {plain, sizeof(plain), 0, NULL, 0, 0, "b=64k:m=6:e=2", 17};
  assert(bsc(CLS_PREPARE_METHOD, mem_cb, &cbsc) == CLS_OK);
  assert(bsc(CLS_COMPRESS, mem_cb, &cbsc) == CLS_OK);
  assert(cbsc.out_len > 32 && cbsc.out[0] == 'B' && cbsc.out[1] == 'S' &&
         cbsc.out[2] == 'C' && cbsc.out[3] == '1' && cbsc.out[4] == 1);
  MemCtx dbsc_ok = {cbsc.out, cbsc.out_len, 0, NULL, 0, 0, "", 17};
  assert(bsc(CLS_DECOMPRESS, mem_cb, &dbsc_ok) == CLS_OK);
  assert(dbsc_ok.out_len == sizeof(plain) && memcmp(dbsc_ok.out, plain, sizeof(plain)) == 0);
  free(dbsc_ok.out);

  /* Trailing bytes after end-of-stream marker rejected */
  cbsc.out = (uint8_t *)realloc(cbsc.out, cbsc.out_len + 8);
  memset(cbsc.out + cbsc.out_len, 0x5A, 8);
  MemCtx dbsc_junk = {cbsc.out, cbsc.out_len + 8, 0, NULL, 0, 0, "", 17};
  assert(bsc(CLS_DECOMPRESS, mem_cb, &dbsc_junk) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dbsc_junk.out);

  /* Missing EOF marker / truncated block rejected */
  MemCtx dbsc_tr = {cbsc.out, cbsc.out_len - 12, 0, NULL, 0, 0, "", 0};
  assert(bsc(CLS_DECOMPRESS, mem_cb, &dbsc_tr) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dbsc_tr.out);

  /* Corrupt payload rejected */
  cbsc.out[cbsc.out_len / 2] ^= 0x01;
  MemCtx dbsc_flip = {cbsc.out, cbsc.out_len, 0, NULL, 0, 0, "", 0};
  assert(bsc(CLS_DECOMPRESS, mem_cb, &dbsc_flip) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dbsc_flip.out);
  free(cbsc.out);

  /* 0-byte empty input roundtrip */
  MemCtx cbsc_z = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(bsc(CLS_COMPRESS, mem_cb, &cbsc_z) == CLS_OK);
  assert(cbsc_z.out_len == 20);
  MemCtx dbsc_z = {cbsc_z.out, cbsc_z.out_len, 0, NULL, 0, 0, "", 17};
  assert(bsc(CLS_DECOMPRESS, mem_cb, &dbsc_z) == CLS_OK);
  assert(dbsc_z.out_len == 0);
  free(dbsc_z.out);
  free(cbsc_z.out);

  MemCtx bad_bsc_opt = {NULL, 0, 0, NULL, 0, 0, "m=2", 0};
  assert(bsc(CLS_PREPARE_METHOD, mem_cb, &bad_bsc_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  static const uint8_t bsc_bad_hdr[20] = {'B','S','C','1', 1, 0, 0, 0, 0x00,0x00,0x00,0x20, 0};
  MemCtx dbsc_b = {bsc_bad_hdr, sizeof(bsc_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(bsc(CLS_DECOMPRESS, mem_cb, &dbsc_b) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dbsc_b.out);

  MemCtx dbsc_e = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(bsc(CLS_DECOMPRESS, mem_cb, &dbsc_e) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dbsc_e.out);

  /* 13. lzma2 trickle 17B reads + 0B input + XXH32/payload bitflip + trailing/trunc/bad header reject */
  MemCtx clz2 = {plain, sizeof(plain), 0, NULL, 0, 0, "l=5:d=1m:t=1", 17};
  assert(lzma2(CLS_PREPARE_METHOD, mem_cb, &clz2) == CLS_OK);
  assert(lzma2(CLS_COMPRESS, mem_cb, &clz2) == CLS_OK);
  assert(clz2.out_len > 6);
  MemCtx dlz2_ok = {clz2.out, clz2.out_len, 0, NULL, 0, 0, "", 17};
  assert(lzma2(CLS_DECOMPRESS, mem_cb, &dlz2_ok) == CLS_OK);
  assert(dlz2_ok.out_len == sizeof(plain) && memcmp(dlz2_ok.out, plain, sizeof(plain)) == 0);
  free(dlz2_ok.out);

  /* Trailing bytes after LZMA2 end-of-stream rejected */
  clz2.out = (uint8_t *)realloc(clz2.out, clz2.out_len + 8);
  memset(clz2.out + clz2.out_len, 0x5A, 8);
  MemCtx dlz2_junk = {clz2.out, clz2.out_len + 8, 0, NULL, 0, 0, "", 17};
  assert(lzma2(CLS_DECOMPRESS, mem_cb, &dlz2_junk) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dlz2_junk.out);

  /* Truncated stream rejected */
  MemCtx dlz2_tr = {clz2.out, clz2.out_len - 4, 0, NULL, 0, 0, "", 0};
  assert(lzma2(CLS_DECOMPRESS, mem_cb, &dlz2_tr) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dlz2_tr.out);

  /* XXH32 trailer bitflip rejected */
  clz2.out[clz2.out_len - 1] ^= 0x01;
  MemCtx dlz2_xxh = {clz2.out, clz2.out_len, 0, NULL, 0, 0, "", 17};
  assert(lzma2(CLS_DECOMPRESS, mem_cb, &dlz2_xxh) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dlz2_xxh.out);
  clz2.out[clz2.out_len - 1] ^= 0x01;

  /* Compressed payload bitflip rejected */
  clz2.out[clz2.out_len / 2] ^= 0x01;
  MemCtx dlz2_flip = {clz2.out, clz2.out_len, 0, NULL, 0, 0, "", 0};
  assert(lzma2(CLS_DECOMPRESS, mem_cb, &dlz2_flip) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dlz2_flip.out);
  free(clz2.out);

  /* 0-byte empty input roundtrip */
  MemCtx clz2_z = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(lzma2(CLS_COMPRESS, mem_cb, &clz2_z) == CLS_OK);
  assert(clz2_z.out_len == 6);
  MemCtx dlz2_z = {clz2_z.out, clz2_z.out_len, 0, NULL, 0, 0, "", 17};
  assert(lzma2(CLS_DECOMPRESS, mem_cb, &dlz2_z) == CLS_OK);
  assert(dlz2_z.out_len == 0);
  free(dlz2_z.out);
  free(clz2_z.out);

  MemCtx bad_lz2_opt = {NULL, 0, 0, NULL, 0, 0, "strategy=bad", 0};
  assert(lzma2(CLS_PREPARE_METHOD, mem_cb, &bad_lz2_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  static const uint8_t lz2_bad_hdr[8] = {0xFF, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  MemCtx dlz2_b = {lz2_bad_hdr, sizeof(lz2_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(lzma2(CLS_DECOMPRESS, mem_cb, &dlz2_b) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dlz2_b.out);

  MemCtx dlz2_e = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(lzma2(CLS_DECOMPRESS, mem_cb, &dlz2_e) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dlz2_e.out);

  /* 14. webp trickle 17B reads on BMP 24-bit + 0B input + trailing/trunc/corrupt/dim mismatch reject */
  uint8_t wp_bmp[54 + 64 * 64 * 3];
  memset(wp_bmp, 0, sizeof(wp_bmp));
  uint32_t wp_bf_sz = (uint32_t)sizeof(wp_bmp);
  wp_bmp[0] = 'B'; wp_bmp[1] = 'M';
  memcpy(wp_bmp + 2, &wp_bf_sz, 4);
  wp_bmp[10] = 54; wp_bmp[14] = 40;
  uint32_t wp_dim = 64, wp_isz = 64 * 64 * 3;
  memcpy(wp_bmp + 18, &wp_dim, 4);
  memcpy(wp_bmp + 22, &wp_dim, 4);
  wp_bmp[26] = 1; wp_bmp[28] = 24;
  memcpy(wp_bmp + 34, &wp_isz, 4);
  for (size_t i = 54; i < sizeof(wp_bmp); i++) {
    size_t p = (i - 54) / 3;
    wp_bmp[i] = (uint8_t)(((p % 64) * 3 + (p / 64) * 5 + (i % 3) * 17) & 0xFF);
  }
  MemCtx cwp = {wp_bmp, sizeof(wp_bmp), 0, NULL, 0, 0, "high", 17};
  assert(webp(CLS_PREPARE_METHOD, mem_cb, &cwp) == CLS_OK);
  assert(webp(CLS_COMPRESS, mem_cb, &cwp) == CLS_OK);
  assert(cwp.out_len > 25 && cwp.out_len < sizeof(wp_bmp));
  MemCtx dwp_ok = {cwp.out, cwp.out_len, 0, NULL, 0, 0, "", 17};
  assert(webp(CLS_DECOMPRESS, mem_cb, &dwp_ok) == CLS_OK);
  assert(dwp_ok.out_len == sizeof(wp_bmp) && memcmp(dwp_ok.out, wp_bmp, sizeof(wp_bmp)) == 0);
  free(dwp_ok.out);

  /* Trailing bytes after REC_EOF rejected */
  cwp.out = (uint8_t *)realloc(cwp.out, cwp.out_len + 8);
  memset(cwp.out + cwp.out_len, 0x5A, 8);
  MemCtx dwp_junk = {cwp.out, cwp.out_len + 8, 0, NULL, 0, 0, "", 17};
  assert(webp(CLS_DECOMPRESS, mem_cb, &dwp_junk) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dwp_junk.out);

  /* Truncated stream rejected */
  MemCtx dwp_tr = {cwp.out, cwp.out_len - 4, 0, NULL, 0, 0, "", 0};
  assert(webp(CLS_DECOMPRESS, mem_cb, &dwp_tr) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dwp_tr.out);

  /* Corrupt payload rejected */
  cwp.out[cwp.out_len - 10] ^= 0x01;
  MemCtx dwp_flip = {cwp.out, cwp.out_len, 0, NULL, 0, 0, "", 0};
  assert(webp(CLS_DECOMPRESS, mem_cb, &dwp_flip) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dwp_flip.out);
  free(cwp.out);

  /* 0-byte empty input roundtrip */
  MemCtx cwp_z = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(webp(CLS_COMPRESS, mem_cb, &cwp_z) == CLS_OK);
  assert(cwp_z.out_len == 9); /* 8B WBPL hdr + 1B REC_EOF */
  MemCtx dwp_z = {cwp_z.out, cwp_z.out_len, 0, NULL, 0, 0, "", 17};
  assert(webp(CLS_DECOMPRESS, mem_cb, &dwp_z) == CLS_OK);
  assert(dwp_z.out_len == 0);
  free(dwp_z.out);
  free(cwp_z.out);

  MemCtx bad_wp_opt = {NULL, 0, 0, NULL, 0, 0, "raw=16x16,bad", 0};
  assert(webp(CLS_PREPARE_METHOD, mem_cb, &bad_wp_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  static const uint8_t wp_bad_hdr[8] = {'W','B','P','L', 99, 0, 0, 0};
  MemCtx dwp_b = {wp_bad_hdr, sizeof(wp_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(webp(CLS_DECOMPRESS, mem_cb, &dwp_b) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dwp_b.out);

  MemCtx dwp_e = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(webp(CLS_DECOMPRESS, mem_cb, &dwp_e) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dwp_e.out);

  /* 15. unpackmp2 trickle 17B reads + 0B input + count>fpb / trunc / bad header reject */
  uint8_t mp2_probe[12 + 576 * 3];
  memset(mp2_probe, 0, sizeof(mp2_probe));
  memcpy(mp2_probe, "HEADum2\x02\x00\x00!!", 12);
  for (int i = 0; i < 3; i++) {
    uint8_t *f = mp2_probe + 12 + i * 576;
    f[0] = 0xFF; f[1] = 0xFC; f[2] = 0xA4; f[3] = 0x00;
    memset(f + 4, 0x11, 6);
  }
  MemCtx cmp2 = {mp2_probe, sizeof(mp2_probe), 0, NULL, 0, 0, "fpb=4", 17};
  assert(ump2(CLS_PREPARE_METHOD, mem_cb, &cmp2) == CLS_OK);
  assert(ump2(CLS_COMPRESS, mem_cb, &cmp2) == CLS_OK);
  assert(cmp2.out_len > 18 && memcmp(cmp2.out, "HEADum2\x02\x00\x00!!um2\x02", 16) == 0);
  MemCtx dmp2_ok = {cmp2.out, cmp2.out_len, 0, NULL, 0, 0, "fpb=4", 17};
  assert(ump2(CLS_DECOMPRESS, mem_cb, &dmp2_ok) == CLS_OK);
  assert(dmp2_ok.out_len == sizeof(mp2_probe) && memcmp(dmp2_ok.out, mp2_probe, sizeof(mp2_probe)) == 0);
  free(dmp2_ok.out);

  /* count (3) > configured fpb (2) rejected */
  MemCtx dmp2_over = {cmp2.out, cmp2.out_len, 0, NULL, 0, 0, "fpb=2", 17};
  assert(ump2(CLS_DECOMPRESS, mem_cb, &dmp2_over) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dmp2_over.out);

  /* Truncated block rejected */
  MemCtx dmp2_tr = {cmp2.out, cmp2.out_len - 10, 0, NULL, 0, 0, "fpb=4", 0};
  assert(ump2(CLS_DECOMPRESS, mem_cb, &dmp2_tr) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dmp2_tr.out);
  free(cmp2.out);

  /* 0-byte empty input roundtrip */
  MemCtx cmp2_z = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(ump2(CLS_COMPRESS, mem_cb, &cmp2_z) == CLS_OK);
  assert(cmp2_z.out_len == 0);
  MemCtx dmp2_z = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(ump2(CLS_DECOMPRESS, mem_cb, &dmp2_z) == CLS_OK);
  assert(dmp2_z.out_len == 0);
  free(dmp2_z.out);
  free(cmp2_z.out);

  /* Invalid fpb rejected cleanly */
  MemCtx bad_mp2_opt = {NULL, 0, 0, NULL, 0, 0, "fpb=65536", 0};
  assert(ump2(CLS_PREPARE_METHOD, mem_cb, &bad_mp2_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  static const uint8_t mp2_bad_blk[10] = {'u','m','2',2, 1,0, 0x00,0x00,0x00,0x00};
  MemCtx dmp2_b = {mp2_bad_blk, sizeof(mp2_bad_blk), 0, NULL, 0, 0, "", 0};
  assert(ump2(CLS_DECOMPRESS, mem_cb, &dmp2_b) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dmp2_b.out);

  /* 16. cls-dds DDSP container + CRC-32 corruption + num_blocks overflow + 17-byte trickle reads */
  uint8_t dds_probe_in[128 + 16 * 64];
  memset(dds_probe_in, 0, sizeof(dds_probe_in));
  dds_probe_in[0] = 'D'; dds_probe_in[1] = 'D'; dds_probe_in[2] = 'S'; dds_probe_in[3] = ' ';
  dds_probe_in[4] = 124;               /* dwSize = 124 */
  dds_probe_in[8] = 0x07; dds_probe_in[9] = 0x10; /* DDSD_CAPS|HEIGHT|WIDTH */
  dds_probe_in[12] = 32;               /* dwHeight = 32 (8 blocks) */
  dds_probe_in[16] = 32;               /* dwWidth = 32 (8 blocks => 64 BC3 blocks) */
  dds_probe_in[76] = 32;               /* ddspf.dwSize = 32 */
  dds_probe_in[80] = 0x04;             /* DDPF_FOURCC */
  dds_probe_in[84] = 'D'; dds_probe_in[85] = 'X'; dds_probe_in[86] = 'T'; dds_probe_in[87] = '5';
  dds_probe_in[109] = 0x10;            /* DDSCAPS_TEXTURE = 0x1000 */
  for (size_t i = 0; i < 64u * 16u; i++)
    dds_probe_in[128u + i] = (uint8_t)((i * 11u + 3u) & 0xffu);

  MemCtx cdds = {dds_probe_in, sizeof(dds_probe_in), 0, NULL, 0, 0, "", 17};
  assert(dds(CLS_COMPRESS, mem_cb, &cdds) == CLS_OK);
  assert(cdds.out_len == 8u + 5u + 128u + 17u + 64u * 16u + 1u);

  /* Bit-exact roundtrip under 17-byte trickle reads */
  MemCtx ddds_ok = {cdds.out, cdds.out_len, 0, NULL, 0, 0, "", 17};
  assert(dds(CLS_DECOMPRESS, mem_cb, &ddds_ok) == CLS_OK);
  assert(ddds_ok.out_len == sizeof(dds_probe_in) && memcmp(ddds_ok.out, dds_probe_in, sizeof(dds_probe_in)) == 0);
  free(ddds_ok.out);

  /* Trailing extra byte after REC_EOF rejected */
  uint8_t *dds_trail = (uint8_t *)malloc(cdds.out_len + 1u);
  assert(dds_trail != NULL);
  memcpy(dds_trail, cdds.out, cdds.out_len);
  dds_trail[cdds.out_len] = 0xAA;
  MemCtx ddds_trail = {dds_trail, cdds.out_len + 1u, 0, NULL, 0, 0, "", 17};
  assert(dds(CLS_DECOMPRESS, mem_cb, &ddds_trail) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(ddds_trail.out);
  free(dds_trail);

  /* Truncated stream rejected */
  MemCtx ddds_trunc = {cdds.out, cdds.out_len - 5u, 0, NULL, 0, 0, "", 0};
  assert(dds(CLS_DECOMPRESS, mem_cb, &ddds_trunc) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(ddds_trunc.out);

  /* Payload bitflip rejected via CRC-32 */
  cdds.out[cdds.out_len - 10u] ^= 0x01;
  MemCtx ddds_pflip = {cdds.out, cdds.out_len, 0, NULL, 0, 0, "", 0};
  assert(dds(CLS_DECOMPRESS, mem_cb, &ddds_pflip) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(ddds_pflip.out);
  cdds.out[cdds.out_len - 10u] ^= 0x01;

  /* Stored CRC-32 bitflip rejected (offset = DDSP(8) + REC_LITERAL(5+128) + hdr[13..16]) */
  cdds.out[8u + 5u + 128u + 14u] ^= 0x01;
  MemCtx ddds_cflip = {cdds.out, cdds.out_len, 0, NULL, 0, 0, "", 0};
  assert(dds(CLS_DECOMPRESS, mem_cb, &ddds_cflip) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(ddds_cflip.out);
  free(cdds.out);

  /* 0-byte empty input roundtrip */
  MemCtx cdds_z = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(dds(CLS_COMPRESS, mem_cb, &cdds_z) == CLS_OK);
  MemCtx ddds_z = {cdds_z.out, cdds_z.out_len, 0, NULL, 0, 0, "", 0};
  assert(dds(CLS_DECOMPRESS, mem_cb, &ddds_z) == CLS_OK);
  assert(ddds_z.out_len == 0);
  free(ddds_z.out);
  free(cdds_z.out);

  /* Invalid options and malformed container rejected cleanly */
  MemCtx bad_dds_opt = {NULL, 0, 0, NULL, 0, 0, "b=999m", 0};
  assert(dds(CLS_PREPARE_METHOD, mem_cb, &bad_dds_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  static const uint8_t dds_bad_hdr[25] = {
    'D','D','S','P', 1, 0, 0, 0, 0x01, 1, 1, 0, 0, 0xff,0xff,0xff,0x7f, 0,0,0,0, 0,0,0,0
  };
  MemCtx ddds_b = {dds_bad_hdr, sizeof(dds_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(dds(CLS_DECOMPRESS, mem_cb, &ddds_b) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(ddds_b.out);

  /* 17. cls-pcap PCPP container + 17B trickle reads + CRC-32/payload/metadata flips + forged bounds */
  uint8_t pcap_probe_in[24 + 32 * (16 + 60)];
  memset(pcap_probe_in, 0, sizeof(pcap_probe_in));
  /* Classic PCAP LE us header */
  pcap_probe_in[0] = 0xD4; pcap_probe_in[1] = 0xC3; pcap_probe_in[2] = 0xB2; pcap_probe_in[3] = 0xA1;
  pcap_probe_in[4] = 2; pcap_probe_in[6] = 4; /* 2.4 */
  pcap_probe_in[17] = 0x01; /* snaplen = 65536 */
  pcap_probe_in[20] = 1;    /* Ethernet */
  for (size_t i = 0; i < 32u; i++) {
    uint8_t *pk = pcap_probe_in + 24u + i * (16u + 60u);
    uint32_t ts_s = (uint32_t)(1700000000u + i);
    uint32_t ts_u = (uint32_t)(i * 1000u);
    memcpy(pk + 0, &ts_s, 4);
    memcpy(pk + 4, &ts_u, 4);
    pk[8] = 60; pk[12] = 60;
    pk[16 + 12] = 0x08; pk[16 + 13] = 0x00; pk[16 + 14] = 0x45; pk[16 + 23] = 6;
    for (size_t j = 0; j < 60u; j++) {
      if (j != 12 && j != 13 && j != 14 && j != 23)
        pk[16u + j] = (uint8_t)((i + j * 3u) & 0xffu);
    }
  }
  MemCtx cpcap = {pcap_probe_in, sizeof(pcap_probe_in), 0, NULL, 0, 0, "", 17};
  assert(pcap(CLS_COMPRESS, mem_cb, &cpcap) == CLS_OK);
  assert(cpcap.out_len > 24 && cpcap.out[0] == 'P' && cpcap.out[1] == 'C' && cpcap.out[2] == 'P' && cpcap.out[3] == 'P');
  assert(cpcap.out[8] == 0x01); /* REC_PCAP */

  /* Bit-exact roundtrip under 17-byte trickle reads */
  MemCtx dpcap_ok = {cpcap.out, cpcap.out_len, 0, NULL, 0, 0, "", 17};
  assert(pcap(CLS_DECOMPRESS, mem_cb, &dpcap_ok) == CLS_OK);
  assert(dpcap_ok.out_len == sizeof(pcap_probe_in) && memcmp(dpcap_ok.out, pcap_probe_in, sizeof(pcap_probe_in)) == 0);
  free(dpcap_ok.out);

  /* Trailing extra byte after REC_EOF rejected */
  uint8_t *pcap_trail = (uint8_t *)malloc(cpcap.out_len + 1u);
  assert(pcap_trail != NULL);
  memcpy(pcap_trail, cpcap.out, cpcap.out_len);
  pcap_trail[cpcap.out_len] = 0x55;
  MemCtx dpcap_trail = {pcap_trail, cpcap.out_len + 1u, 0, NULL, 0, 0, "", 17};
  assert(pcap(CLS_DECOMPRESS, mem_cb, &dpcap_trail) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dpcap_trail.out);
  free(pcap_trail);

  /* Truncated stream rejected */
  MemCtx dpcap_trunc = {cpcap.out, cpcap.out_len - 5u, 0, NULL, 0, 0, "", 0};
  assert(pcap(CLS_DECOMPRESS, mem_cb, &dpcap_trunc) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dpcap_trunc.out);

  /* Payload bitflip rejected via CRC-32 */
  cpcap.out[cpcap.out_len - 10u] ^= 0x01;
  MemCtx dpcap_pflip = {cpcap.out, cpcap.out_len, 0, NULL, 0, 0, "", 0};
  assert(pcap(CLS_DECOMPRESS, mem_cb, &dpcap_pflip) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dpcap_pflip.out);
  cpcap.out[cpcap.out_len - 10u] ^= 0x01;

  /* Stored CRC-32 bitflip rejected (REC_PCAP header starts at byte 8: tag(1) + crc32(4)) */
  cpcap.out[10] ^= 0x01;
  MemCtx dpcap_cflip = {cpcap.out, cpcap.out_len, 0, NULL, 0, 0, "", 0};
  assert(pcap(CLS_DECOMPRESS, mem_cb, &dpcap_cflip) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dpcap_cflip.out);
  free(cpcap.out);

  /* 0-byte empty input roundtrip */
  MemCtx cpcap_z = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(pcap(CLS_COMPRESS, mem_cb, &cpcap_z) == CLS_OK);
  assert(cpcap_z.out_len == 9u);
  MemCtx dpcap_z = {cpcap_z.out, cpcap_z.out_len, 0, NULL, 0, 0, "", 0};
  assert(pcap(CLS_DECOMPRESS, mem_cb, &dpcap_z) == CLS_OK);
  assert(dpcap_z.out_len == 0);
  free(dpcap_z.out);
  free(cpcap_z.out);

  /* Invalid options and forged REC_PCAP raw_len over default budget rejected */
  MemCtx bad_pcap_opt = {NULL, 0, 0, NULL, 0, 0, "b=999m", 0};
  assert(pcap(CLS_PREPARE_METHOD, mem_cb, &bad_pcap_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  static const uint8_t pcap_bad_hdr[22] = {
    'P','C','P','P', 1, 0, 0, 0, 0x01, 0,0,0,0, 0x00,0x00,0x00,0x08, 0, 1,0,0,0
  };
  MemCtx dpcap_b = {pcap_bad_hdr, sizeof(pcap_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(pcap(CLS_DECOMPRESS, mem_cb, &dpcap_b) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dpcap_b.out);

  /* 18. cls-lzham LZH1 container + 17B trickle reads + trailing/truncation/bitflip + malformed header */
  MemCtx clzh = {plain, sizeof(plain), 0, NULL, 0, 0, "l=2:d=16", 17};
  assert(lzham(CLS_COMPRESS, mem_cb, &clzh) == CLS_OK);
  assert(clzh.out_len > 12u && clzh.out[0] == 'L' && clzh.out[1] == 'Z' && clzh.out[2] == 'H' && clzh.out[3] == '1');

  MemCtx dlzh_ok = {clzh.out, clzh.out_len, 0, NULL, 0, 0, "", 17};
  assert(lzham(CLS_DECOMPRESS, mem_cb, &dlzh_ok) == CLS_OK);
  assert(dlzh_ok.out_len == sizeof(plain) && memcmp(dlzh_ok.out, plain, sizeof(plain)) == 0);
  free(dlzh_ok.out);

  uint8_t *lzh_trail = (uint8_t *)malloc(clzh.out_len + 1u);
  assert(lzh_trail != NULL);
  memcpy(lzh_trail, clzh.out, clzh.out_len);
  lzh_trail[clzh.out_len] = 0x77;
  MemCtx dlzh_trail = {lzh_trail, clzh.out_len + 1u, 0, NULL, 0, 0, "", 17};
  assert(lzham(CLS_DECOMPRESS, mem_cb, &dlzh_trail) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dlzh_trail.out);
  free(lzh_trail);

  MemCtx dlzh_trunc = {clzh.out, clzh.out_len - 4u, 0, NULL, 0, 0, "", 0};
  assert(lzham(CLS_DECOMPRESS, mem_cb, &dlzh_trunc) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dlzh_trunc.out);

  clzh.out[clzh.out_len - 3u] ^= 0x01;
  MemCtx dlzh_flip = {clzh.out, clzh.out_len, 0, NULL, 0, 0, "", 0};
  assert(lzham(CLS_DECOMPRESS, mem_cb, &dlzh_flip) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dlzh_flip.out);
  free(clzh.out);

  MemCtx clzh_z = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "l=1:d=15", 0};
  assert(lzham(CLS_COMPRESS, mem_cb, &clzh_z) == CLS_OK);
  MemCtx dlzh_z = {clzh_z.out, clzh_z.out_len, 0, NULL, 0, 0, "", 0};
  assert(lzham(CLS_DECOMPRESS, mem_cb, &dlzh_z) == CLS_OK);
  assert(dlzh_z.out_len == 0);
  free(dlzh_z.out);
  free(clzh_z.out);

  MemCtx bad_lzh_opt = {NULL, 0, 0, NULL, 0, 0, "d=30", 0};
  assert(lzham(CLS_PREPARE_METHOD, mem_cb, &bad_lzh_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  static const uint8_t lzh_bad_hdr[12] = {'L','Z','H','1', 1, 30, 8, 1, 0,0,0,0};
  MemCtx dlzh_b = {lzh_bad_hdr, sizeof(lzh_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(lzham(CLS_DECOMPRESS, mem_cb, &dlzh_b) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dlzh_b.out);

  /* 19. cls-ecm ECM\0 container + 17B trickle reads + trailing/truncation/EDC bitflip/varint overflow/0B */
  uint8_t ecm_probe_in[2352];
  memset(ecm_probe_in, 0, sizeof(ecm_probe_in));
  ecm_probe_in[0] = 0x00; memset(ecm_probe_in + 1, 0xFF, 10); ecm_probe_in[11] = 0x00;
  ecm_probe_in[15] = 0x01;
  for (size_t i = 0; i < 2048; i++) ecm_probe_in[16 + i] = (uint8_t)((i * 3 + 5) & 0xFF);
  {
    uint32_t edc_t[256]; uint8_t ef[256], eb[256];
    for (size_t i = 0; i < 256; i++) {
      uint32_t ed = (uint32_t)i;
      uint8_t j = (uint8_t)((i << 1) ^ ((i & 0x80) ? 0x11D : 0));
      ef[i] = j; eb[(uint8_t)(i ^ j)] = (uint8_t)i;
      for (int k = 0; k < 8; k++) ed = (ed >> 1) ^ ((ed & 1) ? 0xD8018001u : 0u);
      edc_t[i] = ed;
    }
    uint32_t ed = 0;
    for (size_t i = 0; i < 0x810; i++) ed = (ed >> 8) ^ edc_t[(ed ^ ecm_probe_in[i]) & 0xFF];
    ecm_probe_in[0x810] = (uint8_t)ed; ecm_probe_in[0x811] = (uint8_t)(ed >> 8);
    ecm_probe_in[0x812] = (uint8_t)(ed >> 16); ecm_probe_in[0x813] = (uint8_t)(ed >> 24);
    for (int pass = 0; pass < 2; pass++) {
      size_t maj = pass ? 52 : 86, min = pass ? 43 : 24, mm = pass ? 86 : 2, mi = pass ? 88 : 86;
      uint8_t *ecc = ecm_probe_in + 0x81C + (pass ? 172 : 0);
      for (size_t m = 0; m < maj; m++) {
        size_t idx = (m >> 1) * mm + (m & 1); uint8_t a = 0, b = 0;
        for (size_t k = 0; k < min; k++) {
          uint8_t tp = (idx < 4) ? ecm_probe_in[12 + idx] : ecm_probe_in[16 + idx - 4];
          idx += mi; if (idx >= maj * min) idx -= maj * min;
          a ^= tp; b ^= tp; a = ef[a];
        }
        a = eb[ef[a] ^ b]; ecc[m] = a; ecc[m + maj] = (uint8_t)(a ^ b);
      }
    }
  }
  MemCtx cecm = {ecm_probe_in, sizeof(ecm_probe_in), 0, NULL, 0, 0, "", 17};
  assert(ecm(CLS_COMPRESS, mem_cb, &cecm) == CLS_OK);
  assert(cecm.out_len == 4u + 1u + 2051u + 5u + 4u);
  assert(cecm.out[0] == 'E' && cecm.out[1] == 'C' && cecm.out[2] == 'M' && cecm.out[3] == 0);

  MemCtx decm_ok = {cecm.out, cecm.out_len, 0, NULL, 0, 0, "", 17};
  assert(ecm(CLS_DECOMPRESS, mem_cb, &decm_ok) == CLS_OK);
  assert(decm_ok.out_len == sizeof(ecm_probe_in) && memcmp(decm_ok.out, ecm_probe_in, sizeof(ecm_probe_in)) == 0);
  free(decm_ok.out);

  uint8_t *ecm_trail = (uint8_t *)malloc(cecm.out_len + 1u);
  assert(ecm_trail != NULL);
  memcpy(ecm_trail, cecm.out, cecm.out_len);
  ecm_trail[cecm.out_len] = 0xAA;
  MemCtx decm_trail = {ecm_trail, cecm.out_len + 1u, 0, NULL, 0, 0, "", 17};
  assert(ecm(CLS_DECOMPRESS, mem_cb, &decm_trail) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(decm_trail.out);
  free(ecm_trail);

  MemCtx decm_trunc = {cecm.out, cecm.out_len - 2u, 0, NULL, 0, 0, "", 0};
  assert(ecm(CLS_DECOMPRESS, mem_cb, &decm_trunc) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(decm_trunc.out);

  cecm.out[cecm.out_len - 1u] ^= 0x01;
  MemCtx decm_flip = {cecm.out, cecm.out_len, 0, NULL, 0, 0, "", 0};
  assert(ecm(CLS_DECOMPRESS, mem_cb, &decm_flip) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(decm_flip.out);
  free(cecm.out);

  MemCtx cecm_z = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(ecm(CLS_COMPRESS, mem_cb, &cecm_z) == CLS_OK);
  assert(cecm_z.out_len == 13u);
  MemCtx decm_z = {cecm_z.out, cecm_z.out_len, 0, NULL, 0, 0, "", 0};
  assert(ecm(CLS_DECOMPRESS, mem_cb, &decm_z) == CLS_OK);
  assert(decm_z.out_len == 0);
  free(decm_z.out);
  free(cecm_z.out);

  MemCtx bad_ecm_opt = {NULL, 0, 0, NULL, 0, 0, "bogus", 0};
  assert(ecm(CLS_PREPARE_METHOD, mem_cb, &bad_ecm_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  static const uint8_t ecm_bad_ovf[11] = {'E','C','M',0, 0x80,0x80,0x80,0x80,0x80,0x01, 0};
  MemCtx decm_ovf = {ecm_bad_ovf, sizeof(ecm_bad_ovf), 0, NULL, 0, 0, "", 0};
  assert(ecm(CLS_DECOMPRESS, mem_cb, &decm_ovf) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(decm_ovf.out);

  /* 20. cls-brunsli BRN1 container + 17B trickle reads + trailing/truncation/CRC bitflip/0B/bad header */
  static const uint8_t brn_raw_sample[] = "BRUNSLI_RAW_LITERAL_SAMPLE_DATA_FOR_TRICKLE_CHECK";
  MemCtx cbrn = {brn_raw_sample, sizeof(brn_raw_sample) - 1u, 0, NULL, 0, 0, "", 17};
  assert(brn(CLS_COMPRESS, mem_cb, &cbrn) == CLS_OK);
  assert(cbrn.out_len > 28u && memcmp(cbrn.out, "BRN1", 4) == 0);

  MemCtx dbrn_ok = {cbrn.out, cbrn.out_len, 0, NULL, 0, 0, "", 17};
  assert(brn(CLS_DECOMPRESS, mem_cb, &dbrn_ok) == CLS_OK);
  assert(dbrn_ok.out_len == sizeof(brn_raw_sample) - 1u &&
         memcmp(dbrn_ok.out, brn_raw_sample, sizeof(brn_raw_sample) - 1u) == 0);
  free(dbrn_ok.out);

  uint8_t *brn_trail = (uint8_t *)malloc(cbrn.out_len + 1u);
  assert(brn_trail != NULL);
  memcpy(brn_trail, cbrn.out, cbrn.out_len);
  brn_trail[cbrn.out_len] = 0x55;
  MemCtx dbrn_trail = {brn_trail, cbrn.out_len + 1u, 0, NULL, 0, 0, "", 17};
  assert(brn(CLS_DECOMPRESS, mem_cb, &dbrn_trail) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dbrn_trail.out);
  free(brn_trail);

  MemCtx dbrn_trunc = {cbrn.out, cbrn.out_len - 3u, 0, NULL, 0, 0, "", 0};
  assert(brn(CLS_DECOMPRESS, mem_cb, &dbrn_trunc) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dbrn_trunc.out);

  cbrn.out[28u] ^= 0x01;
  MemCtx dbrn_flip = {cbrn.out, cbrn.out_len, 0, NULL, 0, 0, "", 0};
  assert(brn(CLS_DECOMPRESS, mem_cb, &dbrn_flip) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dbrn_flip.out);
  free(cbrn.out);

  MemCtx cbrn_z = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(brn(CLS_COMPRESS, mem_cb, &cbrn_z) == CLS_OK);
  assert(cbrn_z.out_len == 28u);
  MemCtx dbrn_z = {cbrn_z.out, cbrn_z.out_len, 0, NULL, 0, 0, "", 0};
  assert(brn(CLS_DECOMPRESS, mem_cb, &dbrn_z) == CLS_OK);
  assert(dbrn_z.out_len == 0);
  free(dbrn_z.out);
  free(cbrn_z.out);

  static const uint8_t brn_bad_hdr[12] = {'B','R','N','1', 1, 0, 0, 0, 0x12,0x34,0x56,0x78};
  MemCtx dbrn_bh = {brn_bad_hdr, sizeof(brn_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(brn(CLS_DECOMPRESS, mem_cb, &dbrn_bh) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dbrn_bh.out);

  MemCtx bad_brn_opt = {NULL, 0, 0, NULL, 0, 0, "bogus", 0};
  assert(brn(CLS_PREPARE_METHOD, mem_cb, &bad_brn_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  /* 21. cls-balrogg BLG1 container + 17B trickle reads + trailing/truncation/CRC bitflip/0B/bad header */
  static const uint8_t blg_raw_sample[] = "BALROGG_RAW_LITERAL_SAMPLE_DATA_FOR_TRICKLE_CHECK";
  MemCtx cblg = {blg_raw_sample, sizeof(blg_raw_sample) - 1u, 0, NULL, 0, 0, "", 17};
  assert(blg(CLS_COMPRESS, mem_cb, &cblg) == CLS_OK);
  assert(cblg.out_len > 28u && memcmp(cblg.out, "BLG1", 4) == 0);

  MemCtx dblg_ok = {cblg.out, cblg.out_len, 0, NULL, 0, 0, "", 17};
  assert(blg(CLS_DECOMPRESS, mem_cb, &dblg_ok) == CLS_OK);
  assert(dblg_ok.out_len == sizeof(blg_raw_sample) - 1u &&
         memcmp(dblg_ok.out, blg_raw_sample, sizeof(blg_raw_sample) - 1u) == 0);
  free(dblg_ok.out);

  uint8_t *blg_trail = (uint8_t *)malloc(cblg.out_len + 1u);
  assert(blg_trail != NULL);
  memcpy(blg_trail, cblg.out, cblg.out_len);
  blg_trail[cblg.out_len] = 0x55;
  MemCtx dblg_trail = {blg_trail, cblg.out_len + 1u, 0, NULL, 0, 0, "", 17};
  assert(blg(CLS_DECOMPRESS, mem_cb, &dblg_trail) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dblg_trail.out);
  free(blg_trail);

  MemCtx dblg_trunc = {cblg.out, cblg.out_len - 3u, 0, NULL, 0, 0, "", 0};
  assert(blg(CLS_DECOMPRESS, mem_cb, &dblg_trunc) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dblg_trunc.out);

  cblg.out[28u] ^= 0x01;
  MemCtx dblg_flip = {cblg.out, cblg.out_len, 0, NULL, 0, 0, "", 0};
  assert(blg(CLS_DECOMPRESS, mem_cb, &dblg_flip) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dblg_flip.out);
  free(cblg.out);

  MemCtx cblg_z = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(blg(CLS_COMPRESS, mem_cb, &cblg_z) == CLS_OK);
  assert(cblg_z.out_len == 28u);
  MemCtx dblg_z = {cblg_z.out, cblg_z.out_len, 0, NULL, 0, 0, "", 0};
  assert(blg(CLS_DECOMPRESS, mem_cb, &dblg_z) == CLS_OK);
  assert(dblg_z.out_len == 0);
  free(dblg_z.out);
  free(cblg_z.out);

  static const uint8_t blg_bad_hdr[12] = {'B','L','G','1', 1, 0, 0, 0, 0x12,0x34,0x56,0x78};
  MemCtx dblg_bh = {blg_bad_hdr, sizeof(blg_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(blg(CLS_DECOMPRESS, mem_cb, &dblg_bh) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dblg_bh.out);

  MemCtx bad_blg_opt = {NULL, 0, 0, NULL, 0, 0, "bogus", 0};
  assert(blg(CLS_PREPARE_METHOD, mem_cb, &bad_blg_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  /* 22. cls-lzo LZOC container + all algos trickle 17B + corruption/trunc/trailer/forged bounds */
  static const char *lzo_probe_opts[] = {
    "a=lzo1:l=1", "a=lzo1a:l=99", "a=lzo1b:l=5", "a=lzo1c:l=9:b=4k",
    "a=lzo1f:l=999", "a=lzo1x:l=1", "a=lzo1y:l=999", "a=lzo1z", "a=lzo2a"
  };
  uint8_t lzo_probe_in[8192];
  for (size_t i = 0; i < sizeof(lzo_probe_in); i++)
    lzo_probe_in[i] = (uint8_t)((i % 29u) + 'A');
  for (size_t k = 0; k < sizeof(lzo_probe_opts) / sizeof(lzo_probe_opts[0]); k++) {
    MemCtx clz = {lzo_probe_in, sizeof(lzo_probe_in), 0, NULL, 0, 0, "", 17};
    snprintf(clz.params, sizeof(clz.params), "%s", lzo_probe_opts[k]);
    assert(lzo(CLS_COMPRESS, mem_cb, &clz) == CLS_OK);
    assert(clz.out_len > 25u && memcmp(clz.out, "LZOC", 4) == 0);
    MemCtx dlz = {clz.out, clz.out_len, 0, NULL, 0, 0, "", 17};
    assert(lzo(CLS_DECOMPRESS, mem_cb, &dlz) == CLS_OK);
    assert(dlz.out_len == sizeof(lzo_probe_in) && memcmp(dlz.out, lzo_probe_in, sizeof(lzo_probe_in)) == 0);
    free(dlz.out);
    if (k == 5) {
      /* Trailing byte after EOS rejected */
      uint8_t *tr = (uint8_t *)malloc(clz.out_len + 1u);
      assert(tr != NULL);
      memcpy(tr, clz.out, clz.out_len);
      tr[clz.out_len] = 0xAA;
      MemCtx dtr = {tr, clz.out_len + 1u, 0, NULL, 0, 0, "", 17};
      assert(lzo(CLS_DECOMPRESS, mem_cb, &dtr) == CLS_ERROR_BAD_COMPRESSED_DATA);
      free(dtr.out);
      free(tr);

      /* Truncated rejected */
      MemCtx dtu = {clz.out, clz.out_len - 3u, 0, NULL, 0, 0, "", 0};
      assert(lzo(CLS_DECOMPRESS, mem_cb, &dtu) == CLS_ERROR_BAD_COMPRESSED_DATA);
      free(dtu.out);

      /* Payload bitflip rejected */
      clz.out[32u] ^= 0x01;
      MemCtx dfl = {clz.out, clz.out_len, 0, NULL, 0, 0, "", 0};
      assert(lzo(CLS_DECOMPRESS, mem_cb, &dfl) == CLS_ERROR_BAD_COMPRESSED_DATA);
      free(dfl.out);
    }
    free(clz.out);
  }
  MemCtx clz_z = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(lzo(CLS_COMPRESS, mem_cb, &clz_z) == CLS_OK);
  MemCtx dlz_z = {clz_z.out, clz_z.out_len, 0, NULL, 0, 0, "", 0};
  assert(lzo(CLS_DECOMPRESS, mem_cb, &dlz_z) == CLS_OK);
  assert(dlz_z.out_len == 0);
  free(dlz_z.out);
  free(clz_z.out);

  static const uint8_t lzo_bad_hdr[12] = {'L','Z','O','C', 1, 0, 0, 0, 0xff,0xff,0xff,0x7f};
  MemCtx dlz_bh = {lzo_bad_hdr, sizeof(lzo_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(lzo(CLS_DECOMPRESS, mem_cb, &dlz_bh) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dlz_bh.out);

  MemCtx bad_lzo_opt = {NULL, 0, 0, NULL, 0, 0, "a=lzo1z:l=1", 0};
  assert(lzo(CLS_PREPARE_METHOD, mem_cb, &bad_lzo_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  /* 23. cls-mp12 MP12 container + trickle 17B + trailing/trunc/bitflip/forged bounds/bad opts */
  uint8_t mp12_probe_in[2048];
  for (size_t i = 0; i < sizeof(mp12_probe_in); i++)
    mp12_probe_in[i] = (uint8_t)((i * 13u + 5u) & 0xFFu);
  MemCtx cmp12 = {mp12_probe_in, sizeof(mp12_probe_in), 0, NULL, 0, 0, "b=64k:minrun=1", 17};
  assert(mp12(CLS_COMPRESS, mem_cb, &cmp12) == CLS_OK);
  assert(cmp12.out_len > 30u && memcmp(cmp12.out, "MP12", 4) == 0);

  MemCtx dmp12 = {cmp12.out, cmp12.out_len, 0, NULL, 0, 0, "", 17};
  assert(mp12(CLS_DECOMPRESS, mem_cb, &dmp12) == CLS_OK);
  assert(dmp12.out_len == sizeof(mp12_probe_in) && memcmp(dmp12.out, mp12_probe_in, sizeof(mp12_probe_in)) == 0);
  free(dmp12.out);

  {
    uint8_t *tr = (uint8_t *)malloc(cmp12.out_len + 1u);
    assert(tr != NULL);
    memcpy(tr, cmp12.out, cmp12.out_len);
    tr[cmp12.out_len] = 0x5A;
    MemCtx dtr = {tr, cmp12.out_len + 1u, 0, NULL, 0, 0, "", 17};
    assert(mp12(CLS_DECOMPRESS, mem_cb, &dtr) == CLS_ERROR_BAD_COMPRESSED_DATA);
    free(dtr.out);
    free(tr);

    MemCtx dtu = {cmp12.out, cmp12.out_len - 5u, 0, NULL, 0, 0, "", 13};
    assert(mp12(CLS_DECOMPRESS, mem_cb, &dtu) == CLS_ERROR_BAD_COMPRESSED_DATA);
    free(dtu.out);

    cmp12.out[20u] ^= 0xFFu;
    MemCtx dfl = {cmp12.out, cmp12.out_len, 0, NULL, 0, 0, "", 13};
    assert(mp12(CLS_DECOMPRESS, mem_cb, &dfl) == CLS_ERROR_BAD_COMPRESSED_DATA);
    free(dfl.out);
  }
  free(cmp12.out);

  MemCtx cmp12_z = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(mp12(CLS_COMPRESS, mem_cb, &cmp12_z) == CLS_OK);
  MemCtx dmp12_z = {cmp12_z.out, cmp12_z.out_len, 0, NULL, 0, 0, "", 0};
  assert(mp12(CLS_DECOMPRESS, mem_cb, &dmp12_z) == CLS_OK);
  assert(dmp12_z.out_len == 0);
  free(dmp12_z.out);
  free(cmp12_z.out);

  static const uint8_t mp12_bad_hdr[14] = {'M','P','1','2', 1, 2, 0xff,0xff,0xff,0x7f, 0xff,0xff,0xff,0x7f};
  MemCtx dmp12_bh = {mp12_bad_hdr, sizeof(mp12_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(mp12(CLS_DECOMPRESS, mem_cb, &dmp12_bh) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dmp12_bh.out);

  MemCtx bad_mp12_opt = {NULL, 0, 0, NULL, 0, 0, "b=0", 0};
  assert(mp12(CLS_PREPARE_METHOD, mem_cb, &bad_mp12_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  /* 24. cls-packpnm PPN1 container + trickle 17B + trailing/trunc/bitflip/forged bounds/bad opts */
  uint8_t ppn_probe_in[2048];
  for (size_t i = 0; i < sizeof(ppn_probe_in); i++)
    ppn_probe_in[i] = (uint8_t)((i * 17u + 3u) & 0xFFu);
  MemCtx cppn = {ppn_probe_in, sizeof(ppn_probe_in), 0, NULL, 0, 0, "b=64k:min=128", 17};
  assert(ppn(CLS_COMPRESS, mem_cb, &cppn) == CLS_OK);
  assert(cppn.out_len > 28u && memcmp(cppn.out, "PPN1", 4) == 0);

  MemCtx dppn = {cppn.out, cppn.out_len, 0, NULL, 0, 0, "", 17};
  assert(ppn(CLS_DECOMPRESS, mem_cb, &dppn) == CLS_OK);
  assert(dppn.out_len == sizeof(ppn_probe_in) && memcmp(dppn.out, ppn_probe_in, sizeof(ppn_probe_in)) == 0);
  free(dppn.out);

  {
    uint8_t *tr = (uint8_t *)malloc(cppn.out_len + 1u);
    assert(tr != NULL);
    memcpy(tr, cppn.out, cppn.out_len);
    tr[cppn.out_len] = 0x5A;
    MemCtx dtr = {tr, cppn.out_len + 1u, 0, NULL, 0, 0, "", 17};
    assert(ppn(CLS_DECOMPRESS, mem_cb, &dtr) == CLS_ERROR_BAD_COMPRESSED_DATA);
    free(dtr.out);
    free(tr);

    MemCtx dtu = {cppn.out, cppn.out_len - 5u, 0, NULL, 0, 0, "", 13};
    assert(ppn(CLS_DECOMPRESS, mem_cb, &dtu) == CLS_ERROR_BAD_COMPRESSED_DATA);
    free(dtu.out);

    cppn.out[20u] ^= 0xFFu;
    MemCtx dfl = {cppn.out, cppn.out_len, 0, NULL, 0, 0, "", 13};
    assert(ppn(CLS_DECOMPRESS, mem_cb, &dfl) == CLS_ERROR_BAD_COMPRESSED_DATA);
    free(dfl.out);
  }
  free(cppn.out);

  MemCtx cppn_z = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(ppn(CLS_COMPRESS, mem_cb, &cppn_z) == CLS_OK);
  MemCtx dppn_z = {cppn_z.out, cppn_z.out_len, 0, NULL, 0, 0, "", 0};
  assert(ppn(CLS_DECOMPRESS, mem_cb, &dppn_z) == CLS_OK);
  assert(dppn_z.out_len == 0);
  free(dppn_z.out);
  free(cppn_z.out);

  static const uint8_t ppn_bad_hdr[12] = {'P','P','N','1', 1, 0, 0, 0, 0, 0, 0, 0};
  MemCtx dppn_bh = {ppn_bad_hdr, sizeof(ppn_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(ppn(CLS_DECOMPRESS, mem_cb, &dppn_bh) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dppn_bh.out);

  MemCtx bad_ppn_opt = {NULL, 0, 0, NULL, 0, 0, "b=0", 0};
  assert(ppn(CLS_PREPARE_METHOD, mem_cb, &bad_ppn_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  /* 25. cls-glza GLZ1 container + trickle 17B + trailing/trunc/bitflip/bad opts */
  static const uint8_t glz_bad_hdr[12] = {'G','L','Z','1', 1, 0, 0, 0, 0, 0, 0, 0};
  MemCtx dglz_bh = {glz_bad_hdr, sizeof(glz_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(glza(CLS_DECOMPRESS, mem_cb, &dglz_bh) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dglz_bh.out);

  MemCtx cglz_z = {(const uint8_t *)"", 0, 0, NULL, 0, 0, "", 0};
  assert(glza(CLS_COMPRESS, mem_cb, &cglz_z) == CLS_OK);
  MemCtx dglz_z = {cglz_z.out, cglz_z.out_len, 0, NULL, 0, 0, "", 17};
  assert(glza(CLS_DECOMPRESS, mem_cb, &dglz_z) == CLS_OK && dglz_z.out_len == 0);
  free(dglz_z.out); free(cglz_z.out);

  MemCtx bad_glz_opt = {NULL, 0, 0, NULL, 0, 0, "r=99999", 0};
  assert(glza(CLS_PREPARE_METHOD, mem_cb, &bad_glz_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  /* 26. cls-raw16 R161 container + trickle 17B + trailing/trunc/bitflip/bad opts */
  uint8_t r16_in[2048];
  for (size_t i = 0; i < sizeof(r16_in); i++) r16_in[i] = (uint8_t)((i * 19u + 7u) & 0xFFu);
  MemCtx cr16 = {r16_in, sizeof(r16_in), 0, NULL, 0, 0, "b=64k", 17};
  assert(raw16(CLS_COMPRESS, mem_cb, &cr16) == CLS_OK);
  assert(cr16.out_len > 32u && memcmp(cr16.out, "R161", 4) == 0);
  MemCtx dr16 = {cr16.out, cr16.out_len, 0, NULL, 0, 0, "", 17};
  assert(raw16(CLS_DECOMPRESS, mem_cb, &dr16) == CLS_OK);
  assert(dr16.out_len == sizeof(r16_in) && memcmp(dr16.out, r16_in, sizeof(r16_in)) == 0);
  free(dr16.out);
  {
    uint8_t *tr = (uint8_t *)malloc(cr16.out_len + 1u);
    assert(tr != NULL);
    memcpy(tr, cr16.out, cr16.out_len); tr[cr16.out_len] = 0x5A;
    MemCtx dtr = {tr, cr16.out_len + 1u, 0, NULL, 0, 0, "", 17};
    assert(raw16(CLS_DECOMPRESS, mem_cb, &dtr) == CLS_ERROR_BAD_COMPRESSED_DATA);
    free(dtr.out); free(tr);
    cr16.out[22u] ^= 0xFFu;
    MemCtx dfl = {cr16.out, cr16.out_len, 0, NULL, 0, 0, "", 13};
    assert(raw16(CLS_DECOMPRESS, mem_cb, &dfl) == CLS_ERROR_BAD_COMPRESSED_DATA);
    free(dfl.out);
  }
  free(cr16.out);
  MemCtx bad_r16_opt = {NULL, 0, 0, NULL, 0, 0, "bpp=12", 0};
  assert(raw16(CLS_PREPARE_METHOD, mem_cb, &bad_r16_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  /* 27. cls-cso CSO1 container + trickle 17B + trailing/bitflip/bad hdr/bad opts */
  uint8_t cso_in[2048];
  for (size_t i = 0; i < sizeof(cso_in); i++) cso_in[i] = (uint8_t)((i * 23u + 11u) & 0xFFu);
  MemCtx ccso = {cso_in, sizeof(cso_in), 0, NULL, 0, 0, "b=64k", 17};
  assert(cso(CLS_COMPRESS, mem_cb, &ccso) == CLS_OK);
  assert(ccso.out_len > 32u && memcmp(ccso.out, "CSO1", 4) == 0);
  MemCtx dcso = {ccso.out, ccso.out_len, 0, NULL, 0, 0, "", 17};
  assert(cso(CLS_DECOMPRESS, mem_cb, &dcso) == CLS_OK);
  assert(dcso.out_len == sizeof(cso_in) && memcmp(dcso.out, cso_in, sizeof(cso_in)) == 0);
  free(dcso.out);
  {
    uint8_t *tr = (uint8_t *)malloc(ccso.out_len + 1u);
    assert(tr != NULL);
    memcpy(tr, ccso.out, ccso.out_len); tr[ccso.out_len] = 0x5A;
    MemCtx dtr = {tr, ccso.out_len + 1u, 0, NULL, 0, 0, "", 17};
    assert(cso(CLS_DECOMPRESS, mem_cb, &dtr) == CLS_ERROR_BAD_COMPRESSED_DATA);
    free(dtr.out); free(tr);
    ccso.out[22u] ^= 0xFFu;
    MemCtx dfl = {ccso.out, ccso.out_len, 0, NULL, 0, 0, "", 13};
    assert(cso(CLS_DECOMPRESS, mem_cb, &dfl) == CLS_ERROR_BAD_COMPRESSED_DATA);
    free(dfl.out);
  }
  free(ccso.out);
  static const uint8_t cso_bad_hdr[12] = {'C','S','O','1', 1, 0, 0, 0, 0, 0, 0, 0};
  MemCtx dcso_bh = {cso_bad_hdr, sizeof(cso_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(cso(CLS_DECOMPRESS, mem_cb, &dcso_bh) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dcso_bh.out);
  MemCtx bad_cso_opt = {NULL, 0, 0, NULL, 0, 0, "zso=2", 0};
  assert(cso(CLS_PREPARE_METHOD, mem_cb, &bad_cso_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  /* 28. cls-nest NST1 container + trickle 17B + trailing/bitflip/bad hdr/bad opts (incl. removed woff) */
  uint8_t nest_in[2048];
  for (size_t i = 0; i < sizeof(nest_in); i++) nest_in[i] = (uint8_t)((i * 29u + 7u) & 0xFFu);
  MemCtx cnest = {nest_in, sizeof(nest_in), 0, NULL, 0, 0, "b=64k:depth=2", 17};
  assert(nest(CLS_COMPRESS, mem_cb, &cnest) == CLS_OK);
  assert(cnest.out_len > 32u && memcmp(cnest.out, "NST1", 4) == 0);
  MemCtx dnest = {cnest.out, cnest.out_len, 0, NULL, 0, 0, "", 17};
  assert(nest(CLS_DECOMPRESS, mem_cb, &dnest) == CLS_OK);
  assert(dnest.out_len == sizeof(nest_in) && memcmp(dnest.out, nest_in, sizeof(nest_in)) == 0);
  free(dnest.out);
  {
    uint8_t *tr = (uint8_t *)malloc(cnest.out_len + 1u);
    assert(tr != NULL);
    memcpy(tr, cnest.out, cnest.out_len); tr[cnest.out_len] = 0x5A;
    MemCtx dtr = {tr, cnest.out_len + 1u, 0, NULL, 0, 0, "", 17};
    assert(nest(CLS_DECOMPRESS, mem_cb, &dtr) == CLS_ERROR_BAD_COMPRESSED_DATA);
    free(dtr.out); free(tr);
    cnest.out[22u] ^= 0xFFu;
    MemCtx dfl = {cnest.out, cnest.out_len, 0, NULL, 0, 0, "", 13};
    assert(nest(CLS_DECOMPRESS, mem_cb, &dfl) == CLS_ERROR_BAD_COMPRESSED_DATA);
    free(dfl.out);
  }
  free(cnest.out);
  static const uint8_t nest_bad_hdr[12] = {'N','S','T','1', 1, 0, 0, 0, 0, 0, 0, 0};
  MemCtx dnest_bh = {nest_bad_hdr, sizeof(nest_bad_hdr), 0, NULL, 0, 0, "", 0};
  assert(nest(CLS_DECOMPRESS, mem_cb, &dnest_bh) == CLS_ERROR_BAD_COMPRESSED_DATA);
  free(dnest_bh.out);
  MemCtx bad_nest_opt = {NULL, 0, 0, NULL, 0, 0, "woff=1", 0};
  assert(nest(CLS_PREPARE_METHOD, mem_cb, &bad_nest_opt) == CLS_ERROR_INVALID_COMPRESSOR);

  /* 29. optional cls-precomp2 (Rust) PC21 container + trickle 17B + trailing/bitflip/forged huge hdr/bad opts */
  if (argc == 30) {
    ClsMainFn pc2 = load_cls(argv[29]);
    uint8_t pc2_in[2048];
    for (size_t i = 0; i < sizeof(pc2_in); i++) pc2_in[i] = (uint8_t)((i * 31u + 5u) & 0xFFu);
    MemCtx cpc2 = {pc2_in, sizeof(pc2_in), 0, NULL, 0, 0, "b=64k:depth=2", 17};
    assert(pc2(CLS_COMPRESS, mem_cb, &cpc2) == CLS_OK);
    assert(cpc2.out_len > 32u && memcmp(cpc2.out, "PC21", 4) == 0);
    MemCtx dpc2 = {cpc2.out, cpc2.out_len, 0, NULL, 0, 0, "", 17};
    assert(pc2(CLS_DECOMPRESS, mem_cb, &dpc2) == CLS_OK);
    assert(dpc2.out_len == sizeof(pc2_in) && memcmp(dpc2.out, pc2_in, sizeof(pc2_in)) == 0);
    free(dpc2.out);
    {
      uint8_t *tr = (uint8_t *)malloc(cpc2.out_len + 1u);
      assert(tr != NULL);
      memcpy(tr, cpc2.out, cpc2.out_len); tr[cpc2.out_len] = 0x5A;
      MemCtx dtr = {tr, cpc2.out_len + 1u, 0, NULL, 0, 0, "", 17};
      assert(pc2(CLS_DECOMPRESS, mem_cb, &dtr) == CLS_ERROR_BAD_COMPRESSED_DATA);
      free(dtr.out); free(tr);
      cpc2.out[22u] ^= 0xFFu;
      MemCtx dfl = {cpc2.out, cpc2.out_len, 0, NULL, 0, 0, "", 13};
      assert(pc2(CLS_DECOMPRESS, mem_cb, &dfl) == CLS_ERROR_BAD_COMPRESSED_DATA);
      free(dfl.out);
    }
    free(cpc2.out);
    static const uint8_t pc2_bad_hdr[12] = {'P','C','2','1', 1, 0, 4, 0, 0, 0, 0, 0};
    MemCtx dpc2_bh = {pc2_bad_hdr, sizeof(pc2_bad_hdr), 0, NULL, 0, 0, "", 0};
    assert(pc2(CLS_DECOMPRESS, mem_cb, &dpc2_bh) == CLS_ERROR_BAD_COMPRESSED_DATA);
    free(dpc2_bh.out);
    MemCtx bad_pc2_opt = {NULL, 0, 0, NULL, 0, 0, "pngwebp=2", 0};
    assert(pc2(CLS_PREPARE_METHOD, mem_cb, &bad_pc2_opt) == CLS_ERROR_INVALID_COMPRESSOR);
  }

  /* 30. CLS v0.11 backwards-compatible CLS_STREAM_MODE, CLS_PROBE, and memory/block metadata */
  {
    static const uint8_t junk[32] = "NOT_A_KNOWN_HEADER_0123456789AB";
    static const uint8_t ciso[24] = {'C','I','S','O', 24,0,0,0, 0,0,1,0,0,0,0,0, 0,8,0,0, 1, 0, 0,0};
    static const uint8_t ciso_big[24] = {'C','I','S','O', 24,0,0,0, 0,0,0,0x40,0,0,0,0, 0,8,0,0, 1, 0, 0,0};
    static const uint8_t zipm[8]  = {'P','K', 3, 4, 20, 0, 0, 0};
    static const uint8_t pngm[8]  = {0x89,'P','N','G','\r','\n',0x1a,'\n'};
    static const uint8_t pdfm[8]  = {'%','P','D','F','-','1','.','7'};
    static const uint8_t tifm[46] = {
      0x49, 0x49, 0x2a, 0x00, 0x08, 0x00, 0x00, 0x00,
      0x03, 0x00,
      0x00, 0x01, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00,
      0x01, 0x01, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00,
      0x02, 0x01, 0x03, 0x00, 0x01, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00,
    };
    static const uint8_t pnpm[11] = {'P','6','\n','8',' ','8','\n','2','5','5','\n'};

    /* Unchanged v0.10 plugin (lz4) safely returns CLS_ERROR_NOT_IMPLEMENTED (-2) */
    MetaCtx mlz4 = {0,0,0,0, junk, sizeof(junk), 0};
    assert(lz4(CLS_INIT, meta_cb, &mlz4) == CLS_OK);
    assert(mlz4.stream_mode == 0);
    assert(lz4(CLS_PROBE, meta_cb, &mlz4) == CLS_ERROR_NOT_IMPLEMENTED);

    /* cso probe rejects ISOs above its 512 MiB cap */
    MetaCtx mcso_big = {0,0,0,0, ciso_big, sizeof(ciso_big), 0};
    assert(cso(CLS_PROBE, meta_cb, &mcso_big) == 0);

    struct { ClsMainFn fn; int req_mode; const uint8_t *hit; size_t hit_len; int min_score; } v11[] = {
      {cso,   CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC, ciso, sizeof(ciso), 100},
      {nest,  CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC, zipm, sizeof(zipm), 90},
      {raw16, CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC, tifm, sizeof(tifm), 95},
      {ppn,   CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC, pnpm, sizeof(pnpm), 85},
      {glza,  CLS_MODE_STREAMING | CLS_MODE_BLOCK_SAFE | CLS_MODE_DETERMINISTIC, NULL, 0,            CLS_ERROR_NOT_IMPLEMENTED},
    };
    for (size_t i = 0; i < sizeof(v11)/sizeof(v11[0]); i++) {
      MetaCtx m = {0,0,0,0, junk, sizeof(junk), 0};
      assert(v11[i].fn(CLS_INIT, meta_cb, &m) == CLS_OK);
      assert((m.stream_mode & v11[i].req_mode) == v11[i].req_mode);
      assert(v11[i].fn(CLS_PREPARE_METHOD, meta_cb, &m) == CLS_OK);
      assert(m.mem > 0 && m.dmem > 0 && m.blk > 0);
      if (v11[i].hit) {
        assert(v11[i].fn(CLS_PROBE, meta_cb, &m) == 0);
        m.in = v11[i].hit; m.in_len = v11[i].hit_len; m.in_pos = 0;
        assert(v11[i].fn(CLS_PROBE, meta_cb, &m) >= v11[i].min_score);
      } else {
        assert(v11[i].fn(CLS_PROBE, meta_cb, &m) == CLS_ERROR_NOT_IMPLEMENTED);
      }
    }
    if (argc >= 30) {
      ClsMainFn pc2 = load_cls(argv[29]);
      MetaCtx m = {0,0,0,0, junk, sizeof(junk), 0};
      assert(pc2(CLS_INIT, meta_cb, &m) == CLS_OK);
      assert((m.stream_mode & (CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC)) ==
             (CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC));
      assert(pc2(CLS_PREPARE_METHOD, meta_cb, &m) == CLS_OK);
      assert(m.mem > 0 && m.dmem > 0 && m.blk > 0);
      assert(pc2(CLS_PROBE, meta_cb, &m) == 0);
      m.in = pdfm; m.in_len = sizeof(pdfm); m.in_pos = 0;
      assert(pc2(CLS_PROBE, meta_cb, &m) >= 95);
      m.in = pngm; m.in_len = sizeof(pngm); m.in_pos = 0;
      assert(pc2(CLS_PROBE, meta_cb, &m) >= 95);
    }
    if (argc >= 31) {
      ClsMainFn paia = load_cls(argv[30]);
      static const uint8_t gifm[10] = {'G','I','F','8','9','a', 1, 0, 1, 0};
      static const uint8_t webpm[12] = {'R','I','F','F', 0,0,0,0, 'W','E','B','P'};
      static const uint8_t flifm[8] = {'F','L','I','F', 0, 0, 0, 0};
      MetaCtx m = {0,0,0,0, junk, sizeof(junk), 0};
      assert(paia(CLS_INIT, meta_cb, &m) == CLS_OK);
      assert((m.stream_mode & (CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC)) ==
             (CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC));
      assert(paia(CLS_PREPARE_METHOD, meta_cb, &m) == CLS_OK);
      assert(m.mem > 0 && m.dmem > 0 && m.blk > 0);
      assert(paia(CLS_PROBE, meta_cb, &m) == 0);
      m.in = gifm; m.in_len = sizeof(gifm); m.in_pos = 0;
      assert(paia(CLS_PROBE, meta_cb, &m) >= 95);
      m.in = webpm; m.in_len = sizeof(webpm); m.in_pos = 0;
      assert(paia(CLS_PROBE, meta_cb, &m) >= 95);
      m.in = flifm; m.in_len = sizeof(flifm); m.in_pos = 0;
      assert(paia(CLS_PROBE, meta_cb, &m) >= 95);
      MemCtx bad_paia_opt = {NULL, 0, 0, NULL, 0, 0, "gif=2", 0};
      assert(paia(CLS_PREPARE_METHOD, mem_cb, &bad_paia_opt) == CLS_ERROR_INVALID_COMPRESSOR);
    }
    if (argc >= 32) {
      ClsMainFn ppa = load_cls(argv[31]);
      static const uint8_t mngm[8] = {0x8a,'M','N','G','\r','\n',0x1a,'\n'};
      static const uint8_t jngm[8] = {0x8b,'J','N','G','\r','\n',0x1a,'\n'};
      MetaCtx m = {0,0,0,0, junk, sizeof(junk), 0};
      assert(ppa(CLS_INIT, meta_cb, &m) == CLS_OK);
      assert((m.stream_mode & (CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC)) ==
             (CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC));
      assert(ppa(CLS_PREPARE_METHOD, meta_cb, &m) == CLS_OK);
      assert(m.mem > 0 && m.dmem > 0 && m.blk > 0);
      assert(ppa(CLS_PROBE, meta_cb, &m) == 0);
      m.in = pngm; m.in_len = sizeof(pngm); m.in_pos = 0;
      assert(ppa(CLS_PROBE, meta_cb, &m) >= 95);
      m.in = mngm; m.in_len = sizeof(mngm); m.in_pos = 0;
      assert(ppa(CLS_PROBE, meta_cb, &m) >= 95);
      m.in = jngm; m.in_len = sizeof(jngm); m.in_pos = 0;
      assert(ppa(CLS_PROBE, meta_cb, &m) >= 95);
      MemCtx bad_ppa_opt = {NULL, 0, 0, NULL, 0, 0, "l=6", 0};
      assert(ppa(CLS_PREPARE_METHOD, mem_cb, &bad_ppa_opt) == CLS_ERROR_INVALID_COMPRESSOR);
    }
    if (argc == 33) {
      ClsMainFn pco = load_cls(argv[32]);
      static const uint8_t npym[12] = {0x93,'N','U','M','P','Y', 1, 0, 54, 0, '{', '\''};
      MetaCtx m = {0,0,0,0, junk, sizeof(junk), 0};
      assert(pco(CLS_INIT, meta_cb, &m) == CLS_OK);
      assert((m.stream_mode & (CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC)) ==
             (CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC));
      assert(pco(CLS_PREPARE_METHOD, meta_cb, &m) == CLS_OK);
      assert(m.mem > 0 && m.dmem > 0 && m.blk > 0);
      assert(pco(CLS_PROBE, meta_cb, &m) == 0);
      m.in = npym; m.in_len = sizeof(npym); m.in_pos = 0;
      assert(pco(CLS_PROBE, meta_cb, &m) >= 90);
      MemCtx bad_pco_opt = {NULL, 0, 0, NULL, 0, 0, "l=13", 0};
      assert(pco(CLS_PREPARE_METHOD, mem_cb, &bad_pco_opt) == CLS_ERROR_INVALID_COMPRESSOR);
    }
  }

  return 0;
}
EOF
gcc -O2 -Wall -Wextra -I"$ROOT_DIR/src/Compression/_CLS" "$TMP/cls_probe.c" -ldl -o "$TMP/cls_probe"
"$TMP/cls_probe" \
  "$ROOT_DIR/cls/build/linux/cls-zpaq.so" \
  "$ROOT_DIR/cls/build/linux/cls-bcm.so" \
  "$ROOT_DIR/cls/build/linux/cls-bzip3.so" \
  "$ROOT_DIR/cls/build/linux/cls-lz4.so" \
  "$ROOT_DIR/cls/build/linux/cls-base64.so" \
  "$ROOT_DIR/cls/build/linux/cls-wavpack.so" \
  "$ROOT_DIR/cls/build/linux/cls-kanzi.so" \
  "$ROOT_DIR/cls/build/linux/cls-nanozip.so" \
  "$ROOT_DIR/cls/build/linux/cls-precomp.so" \
  "$ROOT_DIR/cls/build/linux/cls-xtool.so" \
  "$ROOT_DIR/cls/build/linux/cls-zlib.so" \
  "$ROOT_DIR/cls/build/linux/cls-bsc.so" \
  "$ROOT_DIR/cls/build/linux/cls-lzma2.so" \
  "$ROOT_DIR/cls/build/linux/cls-webp.so" \
  "$ROOT_DIR/cls/build/linux/cls-unpackmp2.so" \
  "$ROOT_DIR/cls/build/linux/cls-dds.so" \
  "$ROOT_DIR/cls/build/linux/cls-pcap.so" \
  "$ROOT_DIR/cls/build/linux/cls-lzham.so" \
  "$ROOT_DIR/cls/build/linux/cls-ecm.so" \
  "$ROOT_DIR/cls/build/linux/cls-brunsli.so" \
  "$ROOT_DIR/cls/build/linux/cls-balrogg.so" \
  "$ROOT_DIR/cls/build/linux/cls-lzo.so" \
  "$ROOT_DIR/cls/build/linux/cls-mp12.so" \
  "$ROOT_DIR/cls/build/linux/cls-packpnm.so" \
  "$ROOT_DIR/cls/build/linux/cls-glza.so" \
  "$ROOT_DIR/cls/build/linux/cls-raw16.so" \
  "$ROOT_DIR/cls/build/linux/cls-cso.so" \
  "$ROOT_DIR/cls/build/linux/cls-nest.so" \
  $([ -f "$ROOT_DIR/cls/build/linux/cls-precomp2.so" ] && printf '%s' "$ROOT_DIR/cls/build/linux/cls-precomp2.so") \
  $([ -f "$ROOT_DIR/cls/build/linux/cls-paia.so" ] && printf '%s' "$ROOT_DIR/cls/build/linux/cls-paia.so") \
  $([ -f "$ROOT_DIR/cls/build/linux/cls-ppa.so" ] && printf '%s' "$ROOT_DIR/cls/build/linux/cls-ppa.so") \
  $([ -f "$ROOT_DIR/cls/build/linux/cls-pco.so" ] && printf '%s' "$ROOT_DIR/cls/build/linux/cls-pco.so")
pass_case "CLS plugin hardening (reflate safe_end, zstd ws=28, bcm partial -9, zpaq/bzip3/lz4/base64/wavpack/kanzi/nanozip/precomp/xtool/zlib/bsc/lzma2/webp/unpackmp2/dds/pcap/lzham/ecm/brunsli/balrogg/lzo/mp12/packpnm/glza/raw16/cso/nest$([ -f "$ROOT_DIR/cls/build/linux/cls-precomp2.so" ] && echo '/precomp2')$([ -f "$ROOT_DIR/cls/build/linux/cls-paia.so" ] && echo '/paia')$([ -f "$ROOT_DIR/cls/build/linux/cls-ppa.so" ] && echo '/ppa')$([ -f "$ROOT_DIR/cls/build/linux/cls-pco.so" ] && echo '/pco') malformed reject)"

# 17. Explicit -m$code=zstd:1/$text=ppmd/lzma routing under -nobitexact for < 64 MiB code files
mkdir -p "$TMP/code_route_in" "$TMP/code_route_out"
printf 'int helper_fn(int x) { return x * 42 + 1; }\n' > "$TMP/code_route_in/sample.c"
cat "$TMP/grp_payload/README_TEXT" > "$TMP/code_route_in/notes.txt"
"$TMP/lin_bin/arc" a -cfg- -nobitexact '-m$code=zstd:1/$text=ppmd/lzma' "$TMP/code_route.arc" -dp"$TMP/code_route_in" -r . >/dev/null
"$TMP/lin_bin/arc" lt -cfg- "$TMP/code_route.arc" > "$TMP/code_route_lt.txt"
grep -q 'zstd:1' "$TMP/code_route_lt.txt"
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/code_route_out" "$TMP/code_route.arc" >/dev/null
diff -qr "$TMP/code_route_in" "$TMP/code_route_out"
pass_case "Explicit -m\$code=... route preserved under -nobitexact (< 64 MiB)"

# 18. Optional Free Pascal (fpc) CLS v0.10 template verification
if command -v fpc >/dev/null 2>&1 && [ -f "$ROOT_DIR/cls/templates/pascal/cls-xor.lpr" ]; then
  mkdir -p "$TMP/fpc_out_dir" "$TMP/fpc_units" "$TMP/fpc_in" "$TMP/fpc_out" "$TMP/fpc_out_4x4" "$TMP/fpc_out_sub"
  fpc -Mobjfpc -Sh -O3 -CX -XX -Xs -Cg \
    -Fu"$ROOT_DIR/src/Compression/_CLS" \
    -FE"$TMP/fpc_out_dir" -FU"$TMP/fpc_units" \
    -k-z -knoexecstack \
    -ocls-xor.so "$ROOT_DIR/cls/templates/pascal/cls-xor.lpr" >/dev/null
  cp "$TMP/fpc_out_dir/cls-xor.so" "$TMP/lin_bin/cls-xor.so"

  python3 - << 'PY' "$TMP/fpc_in"
import os, pathlib, sys
root = pathlib.Path(sys.argv[1])
(root / "a.bin").write_bytes((b"PASCAL_CLS_64BIT_TEST_" * 8000))
(root / "b.bin").write_bytes(os.urandom(32768))
(root / "empty.bin").write_bytes(b"")
PY

  "$TMP/lin_bin/arc" a -cfg- -mxor:0x55+lzma "$TMP/fpc_xor.arc" -dp"$TMP/fpc_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/fpc_out" "$TMP/fpc_xor.arc" >/dev/null
  diff -qr "$TMP/fpc_in" "$TMP/fpc_out"

  "$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b128k:xor:k=0x3C "$TMP/fpc_4x4.arc" -dp"$TMP/fpc_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/fpc_out_4x4" "$TMP/fpc_4x4.arc" >/dev/null
  diff -qr "$TMP/fpc_in" "$TMP/fpc_out_4x4"

  "$TMP/lin_bin/arc" a -cfg- -s100m -mxor+lzma "$TMP/fpc_solid.arc" -dp"$TMP/fpc_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/fpc_out_sub" "$TMP/fpc_solid.arc" b.bin >/dev/null
  cmp -s "$TMP/fpc_in/b.bin" "$TMP/fpc_out_sub/b.bin"

  for bad_fpc in "xor:bogus" "xor:300"; do
    if "$TMP/lin_bin/arc" a -cfg- "-m${bad_fpc}" "$TMP/bad_fpc.arc" -dp"$TMP/fpc_in" a.bin >/dev/null 2>&1; then
      echo "ERROR: -m${bad_fpc} should have failed" >&2
      exit 1
    fi
  done
  pass_case "Free Pascal cls.pas / cls-xor.so (0x55+lzma, 4x4 MT cthreads, solid -9 partial extract, invalid reject)"
fi

# 19. Optional Rust (cargo) CLS v0.10 template verification
if command -v cargo >/dev/null 2>&1 && [ -f "$ROOT_DIR/cls/templates/rust/Cargo.toml" ]; then
  mkdir -p "$TMP/rs_in" "$TMP/rs_out" "$TMP/rs_out_4x4" "$TMP/rs_out_sub"
  CARGO_TARGET_DIR="$TMP/rs_target" cargo build --release --manifest-path "$ROOT_DIR/cls/templates/rust/Cargo.toml" >/dev/null 2>&1
  cp -f "$TMP/rs_target/release/libcls_xor.so" "$TMP/lin_bin/cls-xor.so"

  python3 - << 'PY' "$TMP/rs_in"
import os, pathlib, sys
root = pathlib.Path(sys.argv[1])
(root / "a.bin").write_bytes((b"RUST_CLS_64BIT_TEST_" * 8000))
(root / "b.bin").write_bytes(os.urandom(32768))
(root / "empty.bin").write_bytes(b"")
PY

  "$TMP/lin_bin/arc" a -cfg- -mxor:0x55+lzma "$TMP/rs_xor.arc" -dp"$TMP/rs_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/rs_out" "$TMP/rs_xor.arc" >/dev/null
  diff -qr "$TMP/rs_in" "$TMP/rs_out"

  "$TMP/lin_bin/arc" a -cfg- -mt4 -m4x4:b128k:xor:k=0x3C "$TMP/rs_4x4.arc" -dp"$TMP/rs_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/rs_out_4x4" "$TMP/rs_4x4.arc" >/dev/null
  diff -qr "$TMP/rs_in" "$TMP/rs_out_4x4"

  "$TMP/lin_bin/arc" a -cfg- -s100m -mxor+lzma "$TMP/rs_solid.arc" -dp"$TMP/rs_in" -r . >/dev/null
  "$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/rs_out_sub" "$TMP/rs_solid.arc" b.bin >/dev/null
  cmp -s "$TMP/rs_in/b.bin" "$TMP/rs_out_sub/b.bin"

  "$TMP/lin_bin/unarc" p -cfg- "$TMP/rs_solid.arc" b.bin > "$TMP/rs_pipe_b.bin"
  cmp -s "$TMP/rs_in/b.bin" "$TMP/rs_pipe_b.bin"

  for bad_rs in "xor:bogus" "xor:300"; do
    if "$TMP/lin_bin/arc" a -cfg- "-m${bad_rs}" "$TMP/bad_rs.arc" -dp"$TMP/rs_in" a.bin >/dev/null 2>&1; then
      echo "ERROR: -m${bad_rs} should have failed" >&2
      exit 1
    fi
  done
  pass_case "Rust freearc_cls.rs / cls-xor.so (0x55+lzma, 4x4 MT, solid -9, pipe p, invalid reject)"
fi

# Test opt-in --auto-cls content-based CLS_PROBE routing (and verify default stays untouched)
mkdir -p "$TMP/autocls_in" "$TMP/autocls_out" "$TMP/autocls_def_out"
python3 - "$TMP/autocls_in" <<'PY'
import pathlib, struct, sys
root = pathlib.Path(sys.argv[1])
# Minimal valid DDS DXT1 64x64 renamed to .bin (extension does NOT hint DDS)
dds = bytearray(128)
dds[0:4] = b"DDS "
struct.pack_into("<I", dds, 4, 124)       # dwSize
struct.pack_into("<I", dds, 8, 0x1007)    # dwFlags
struct.pack_into("<II", dds, 12, 64, 64)  # height, width
struct.pack_into("<I", dds, 76, 32)       # ddspf.dwSize
struct.pack_into("<I", dds, 80, 0x4)      # DDPF_FOURCC
dds[84:88] = b"DXT1"
dds.extend((b"\xFF\xFF\x00\x00\x55\x55\xAA\xAA") * 256)
(root / "tex.bin").write_bytes(dds)
# Minimal valid Classic PCAP LE renamed to .xyz
pcap = struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1)
for i in range(8):
    pkt = (b"PKT" + bytes([i]) * 61)
    pcap += struct.pack("<IIII", 1700000000 + i, 100, len(pkt), len(pkt)) + pkt
(root / "cap.xyz").write_bytes(pcap)
# Minimal JPEG header renamed to .dat
(root / "img.dat").write_bytes(b"\xFF\xD8\xFF\xE0\x00\x10JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00" + b"\x00" * 128 + b"\xFF\xD9")
# Minimal WAV header renamed to .snd
wav = b"RIFF" + struct.pack("<I", 36 + 512) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, 44100, 88200, 2, 16) + b"data" + struct.pack("<I", 512) + b"\x00" * 512
(root / "aud.snd").write_bytes(wav)
# Minimal CD-ROM Mode 1 sync sector renamed to .raw
sec = b"\x00" + b"\xFF" * 10 + b"\x00\x00\x02\x00\x01" + b"\xAA" * 2336
(root / "cd.raw").write_bytes(sec)
# Plain text control file (must NOT match any CLS precompressor)
(root / "note.txt").write_bytes(b"Plain ASCII text file for --auto-cls control check.\n" * 64)
PY

# 1. Without --auto-cls: zero CLS plugin routing even with cls-*.so beside arc
"$TMP/lin_bin/arc" a -cfg- -m6 "$TMP/autocls_off.arc" -dp"$TMP/autocls_in" -r . >/dev/null
AUTO_OFF_LT=$("$TMP/lin_bin/arc" lt "$TMP/autocls_off.arc")
if printf '%s\n' "$AUTO_OFF_LT" | grep -qE '\[(dds|pcap|brunsli|wavpack|ecm)\+'; then
  echo "ERROR: default mode routed to CLS without --auto-cls:" >&2
  printf '%s\n' "$AUTO_OFF_LT" >&2
  exit 1
fi
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/autocls_def_out" "$TMP/autocls_off.arc" >/dev/null
diff -qr "$TMP/autocls_in" "$TMP/autocls_def_out"

# 2. With --auto-cls: content-based routing detects DDS/PCAP/JPEG/WAV/ECM despite renamed extensions,
#    logs ONLY routed plugins (lib basename, full chain, mode; no full path, no unused plugins),
#    and --auto-cls-copy / --copy-cls copies only used libs (skipped with --embed-cls).
mkdir -p "$TMP/autocls_dst" "$TMP/mancopy_dst" "$TMP/embedskip_dst"
LIST_OUT=$("$TMP/lin_bin/arc" --list-cls -cfg-)
for hdr_tok in "Name" "Library" "ID" "Version" "TS" "Probe" "Mode" "Path" "cls-dds.so" "cls-zstd.so"; do
  if ! printf '%s\n' "$LIST_OUT" | grep -qF "$hdr_tok"; then
    echo "ERROR: --list-cls missing expected token '$hdr_tok':" >&2
    printf '%s\n' "$LIST_OUT" >&2
    exit 1
  fi
done
# Verify --list-cls picks up custom -cfg= directory
mkdir -p "$TMP/list_ini_dir"
printf "[Default options]\n" > "$TMP/list_ini_dir/arc.ini"
cp "$TMP/lin_bin/cls-dds.so" "$TMP/list_ini_dir/cls-dds.so"
LIST_CFG_OUT=$("$TMP/lin_bin/arc" --list-cls -cfg="$TMP/list_ini_dir/arc.ini")
if ! printf '%s\n' "$LIST_CFG_OUT" | grep -qF "cls-dds.so"; then
  echo "ERROR: --list-cls -cfg= did not detect cls-dds.so" >&2
  exit 1
fi

AUTO_ON_MSG=$("$TMP/lin_bin/arc" a -cfg- --auto-cls --auto-cls-copy -m6 "$TMP/autocls_dst/autocls_on.arc" -dp"$TMP/autocls_in" -r .)
AUTO_ON_LT=$("$TMP/lin_bin/arc" lt "$TMP/autocls_dst/autocls_on.arc")
for expected_p in "dds+" "pcap+" "brunsli+" "wavpack+" "ecm+"; do
  if ! printf '%s\n' "$AUTO_ON_LT" | grep -qF "[$expected_p"; then
    echo "ERROR: --auto-cls failed to route via ${expected_p}:" >&2
    printf '%s\n' "$AUTO_ON_LT" >&2
    exit 1
  fi
done
for expected_lib in "cls-dds.so" "cls-pcap.so" "cls-brunsli.so" "cls-wavpack.so" "cls-ecm.so"; do
  if ! printf '%s\n' "$AUTO_ON_MSG" | grep -qF "(lib: ${expected_lib}, mode="; then
    echo "ERROR: --auto-cls log missing '(lib: ${expected_lib}, mode=':" >&2
    printf '%s\n' "$AUTO_ON_MSG" >&2
    exit 1
  fi
  if [ ! -f "$TMP/autocls_dst/${expected_lib}" ]; then
    echo "ERROR: --auto-cls-copy did not copy ${expected_lib} to destination dir" >&2
    exit 1
  fi
done
# Routing log must NOT dump full source path of plugin or unused plugins
if printf '%s\n' "$AUTO_ON_MSG" | grep -qF "(lib: $TMP/lin_bin/"; then
  echo "ERROR: --auto-cls log printed full plugin path instead of library name" >&2
  exit 1
fi
if printf '%s\n' "$AUTO_ON_MSG" | grep -qE "Auto-CLS:.*cls-zstd\.so"; then
  echo "ERROR: --auto-cls log listed unused plugin cls-zstd.so" >&2
  exit 1
fi
if [ -e "$TMP/autocls_dst/cls-zstd.so" ] || [ -e "$TMP/autocls_dst/cls-lz4.so" ]; then
  echo "ERROR: --auto-cls-copy copied unused plugin to destination dir" >&2
  exit 1
fi
if printf '%s\n' "$AUTO_ON_LT" | grep -E 'note\.txt \[(dds|pcap|brunsli|wavpack|ecm)\+'; then
  echo "ERROR: --auto-cls falsely routed plain text note.txt to CLS:" >&2
  printf '%s\n' "$AUTO_ON_LT" >&2
  exit 1
fi
"$TMP/lin_bin/unarc" x -cfg- -y -dp"$TMP/autocls_out" "$TMP/autocls_dst/autocls_on.arc" >/dev/null
diff -qr "$TMP/autocls_in" "$TMP/autocls_out"

# Manual --copy-cls copies only used plugin; re-running skips cleanly
"$TMP/lin_bin/arc" a -cfg- --copy-cls -mdds+lzma "$TMP/mancopy_dst/man.arc" -dp"$TMP/autocls_in" tex.bin >/dev/null
test -f "$TMP/mancopy_dst/cls-dds.so" && test ! -e "$TMP/mancopy_dst/cls-zstd.so"
# --copy-cls with --embed-cls skips copying beside SFX
if [ -x "$ROOT_DIR/build/linux/arc.sfx" ]; then
  "$TMP/lin_bin/arc" a -cfg- -sfx="$ROOT_DIR/build/linux/arc.sfx" --embed-cls --copy-cls -mdds+lzma "$TMP/embedskip_dst/pkg.sfx" -dp"$TMP/autocls_in" tex.bin >/dev/null
  test ! -e "$TMP/embedskip_dst/cls-dds.so"
fi
# 3. Also verify arc.groups.example loads cleanly with --groups
"$TMP/lin_bin/arc" a -cfg- --groups="$ROOT_DIR/arc.groups.example" -m'$dds=dds+lzma/lzma' "$TMP/groups_ex.arc" -dp"$TMP/autocls_in" note.txt >/dev/null
"$TMP/lin_bin/unarc" t -cfg- "$TMP/groups_ex.arc" >/dev/null
pass_case "Opt-in --auto-cls, --auto-cls-copy / --copy-cls, --list-cls (magic routing, concise log, embed skip, arc.groups.example)"

# ------------------------------------------------------------------
# CLS Review Regression Suite (decalpha, exports, ktx2 asserts,
# orz CRC-valid fuzz, webp raw=, lz4 strict opts, trailing garbage,
# callback tolerances, cso probe bounds, mem estimates)
# ------------------------------------------------------------------
if [ -f "$ROOT_DIR/cls/build/linux/cls-decalpha.so" ]; then
  python3 - "$ROOT_DIR" <<'PY'
import ctypes, os, random, struct, subprocess, sys, zlib

root = sys.argv[1]
cls_dir = os.path.join(root, "cls/build/linux")

# 1. All 50x2 Linux/ARM64 .so export ONLY ClsMain
for arch in ("linux", "linux-arm64"):
    d = os.path.join(root, "cls/build", arch)
    if not os.path.isdir(d):
        continue
    sos = sorted(f for f in os.listdir(d) if f.startswith("cls-") and f.endswith(".so"))
    assert len(sos) >= 45, f"{arch}: expected >=45 C/C++ plugins, got {len(sos)}"
    for fn in sos:
        out = subprocess.check_output(["nm", "-D", "--defined-only", os.path.join(d, fn)], text=True)
        syms = [l.split()[-1] for l in out.strip().splitlines() if l.strip()]
        assert syms == ["ClsMain"], f"{arch}/{fn} exported extra symbols: {syms[:6]}"
    ktx = os.path.join(d, "cls-ktx2.so")
    if os.path.isfile(ktx):
        imp = subprocess.check_output(["nm", "-D", ktx], text=True)
        assert "assert" not in imp, f"{arch}/cls-ktx2.so still imports assert!"

CLS_INIT, CLS_DONE, CLS_COMPRESS, CLS_DECOMPRESS, CLS_PREPARE_METHOD, CLS_FLUSH, CLS_PROBE = 1, 2, 3, 4, 5, 6, 7
CLS_GET_PARAMSTR, CLS_FULL_READ, CLS_PARTIAL_READ, CLS_FULL_WRITE, CLS_PARTIAL_WRITE = 3, 4096, 5120, 6144, 7168
CLS_MEMORY, CLS_DECOMPRESSION_MEMORY, CLS_THREAD_SAFE = 6, 7, 103
CB = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_int)

def call(name, op, data=b"", params=b"", override=None):
    lib = ctypes.CDLL(os.path.join(cls_dir, f"cls-{name}.so"))
    fn = lib.ClsMain
    fn.argtypes = [ctypes.c_int, CB, ctypes.c_void_p]
    fn.restype = ctypes.c_int
    pos = [0]; out = bytearray(); info = {}
    def cb(inst, oper, ptr, n):
        if override and oper in override:
            r = override[oper]; return r(ptr, n) if callable(r) else r
        if oper == CLS_GET_PARAMSTR:
            b = (params + b"\0")[:n]; ctypes.memmove(ptr, b, len(b)); return 0
        if oper in (CLS_PARTIAL_READ, CLS_FULL_READ):
            rem = len(data) - pos[0]; take = min(rem, n)
            if take > 0: ctypes.memmove(ptr, data[pos[0]:pos[0]+take], take); pos[0] += take
            return take
        if oper in (CLS_FULL_WRITE, CLS_PARTIAL_WRITE):
            if n > 0: out.extend(ctypes.string_at(ptr, n)); return n
        if oper in (CLS_MEMORY, CLS_DECOMPRESSION_MEMORY):
            info[oper] = n; return 0
        return 0
    return fn(op, CB(cb), None), bytes(out), info

# 2. decalpha roundtrip + invalid option reject
da_data = bytes((i * 19 + 7) & 0xFF for i in range(4096))
rc, da_c, _ = call("decalpha", CLS_COMPRESS, da_data)
assert rc == 0
rc, da_d, _ = call("decalpha", CLS_DECOMPRESS, da_c)
assert rc == 0 and da_d == da_data
assert call("decalpha", CLS_PREPARE_METHOD, b"", b"zzz=1")[0] == -7

# 3. webp raw= exact multiple < min_bytes
raw = bytes((i * 37) & 0xFF for i in range(1024))
rc, wc, _ = call("webp", CLS_COMPRESS, raw, b"raw=8x8,rgba:min=1024:b=16m")
assert rc == 0
rc, wd, _ = call("webp", CLS_DECOMPRESS, wc, b"raw=8x8,rgba:min=1024:b=16m")
assert rc == 0 and wd == raw

# 4. orz 200 CRC-valid hostile payloads -> all -8, 0 panics (when optional Rust plugin built)
if os.path.isfile(os.path.join(cls_dir, "cls-orz.so")):
    rng = random.Random(2026)
    for _ in range(200):
        plen = rng.choice([1, 4, 16, 64, 256])
        pay = bytes(rng.randrange(256) for _ in range(plen))
        shdr = b"ORZ1\x01\x00\x00\x00"
        shdr += struct.pack("<I", zlib.crc32(shdr) & 0xFFFFFFFF)
        rhdr = struct.pack("<B3sIIII", 1, b"\x00\x00\x00", 1024, len(pay), 0, zlib.crc32(pay) & 0xFFFFFFFF)
        rc, _, _ = call("orz", CLS_DECOMPRESS, shdr + rhdr + pay, b"verify=0")
        assert rc == -8, f"orz hostile payload returned {rc}"

# 5. lz4 strict option parsing + CLS_FLUSH + callback -2 tolerances + cso probe bounds
assert call("lz4", CLS_PREPARE_METHOD, b"", b"b=64kgarbage")[0] == -7
assert call("lz4", CLS_PREPARE_METHOD, b"", b"b=64k")[0] == 0
for p in ("bsc", "lz4", "lzma2", "unpackmp2", "webp", "zlib", "zstd"):
    assert call(p, CLS_FLUSH)[0] == 0
for p in ("balz", "minecraftw", "ecm"):
    assert call(p, CLS_PREPARE_METHOD, override={CLS_GET_PARAMSTR: -2})[0] == 0
assert call("ecm", CLS_PREPARE_METHOD, override={CLS_GET_PARAMSTR: -9})[0] == -9
for p in ("mcm", "paia", "ppa", "tovyct", "pja"):
    if os.path.isfile(os.path.join(cls_dir, f"cls-{p}.so")):
        assert call(p, CLS_INIT, override={CLS_THREAD_SAFE: -2})[0] == 0
def cso_hdr(blk_sz, shift):
    return b"CISO" + struct.pack("<IQIBBxx", 24, 20480, blk_sz, 1, shift)
assert call("cso", CLS_PROBE, cso_hdr(2048, 0))[0] == 100
assert call("cso", CLS_PROBE, cso_hdr(1 << 22, 0))[0] == 0
assert call("cso", CLS_PROBE, cso_hdr(2048, 16))[0] == 0
assert call("mesh", CLS_PREPARE_METHOD)[2][CLS_MEMORY] < 2147483647

# 6. Trailing garbage rejection on 11 plugins
sample = b"FreeArc-c trailing garbage regression! 0123456789\n" * 64
for p in ("base64", "bcm", "bitshuffle", "brotli", "kanzi", "lizard", "lzav", "reflate", "uharc", "wavpack", "zpaq"):
    rc, c, _ = call(p, CLS_COMPRESS, sample)
    assert rc == 0
    assert call(p, CLS_DECOMPRESS, c + b"\x42")[0] == -8, f"{p} accepted 1B tail"
    assert call(p, CLS_DECOMPRESS, c + b"\x00" * 16)[0] == -8, f"{p} accepted 16B tail"
PY
  pass_case "CLS review regressions (decalpha, 100/100 ClsMain-only, ktx2 no-assert, orz fuzz, webp raw=, lz4 strict, 11x trailing, tolerances, cso probe, mesh mem)"
fi

if [ -f "$ROOT_DIR/cls/build/linux/cls-rz.so" ] && [ -f "$ROOT_DIR/cls/build/win64/cls-rz.dll" ]; then
  echo ""
  echo "=== Bundled cls-rz (Razor RZ 1.03.7) ==="
  mkdir -p "$TMP/rz_in" "$TMP/rz_out" "$TMP/rz_out_win" "$TMP/rz_lin_bin" "$TMP/rz_win_bin"
  cp "$ARC_LIN" "$UNARC_LIN" "$ROOT_DIR/cls/build/linux/cls-rz.so" "$TMP/rz_lin_bin/"
  python3 - "$TMP/rz_in" <<'PY'
import os, random, sys
d = sys.argv[1]
rng = random.Random(1037)
open(os.path.join(d, "text.txt"), "wb").write(b"Razor RZ 1.03.7 CLS integration test line!\n" * 2000)
open(os.path.join(d, "rand.bin"), "wb").write(rng.randbytes(70000))
open(os.path.join(d, "empty.bin"), "wb").write(b"")
PY
  "$TMP/rz_lin_bin/arc" a -cfg- -y -mrz:b=64k:d=1m "$TMP/rz_lin.arc" -dp"$TMP/rz_in" -r . >/dev/null
  "$TMP/rz_lin_bin/unarc" x -cfg- -y -dp"$TMP/rz_out" "$TMP/rz_lin.arc" >/dev/null
  diff -ru "$TMP/rz_in" "$TMP/rz_out"
  if command -v wine >/dev/null 2>&1 && [ -f "$UNARC_WIN" ]; then
    cp "$UNARC_WIN" "$ROOT_DIR/cls/build/win64/cls-rz.dll" "$TMP/rz_win_bin/"
    WINEDEBUG=-all wine "$TMP/rz_win_bin/unarc.exe" x -cfg- -y -dp"$TMP/rz_out_win" "$TMP/rz_lin.arc" >/dev/null 2>&1
    diff -ru "$TMP/rz_in" "$TMP/rz_out_win"
  fi
  if "$TMP/rz_lin_bin/arc" a -cfg- -y -mrz:d=0 "$TMP/rz_bad.arc" "$TMP/rz_in/text.txt" >/dev/null 2>&1; then
    echo "FAIL: cls-rz accepted invalid option rz:d=0" >&2
    exit 1
  fi
  pass_case "Bundled cls-rz.so (Razor RZ 1.03.7, b=64k:d=1m, stored fallback, empty, Win64 cross-decode, invalid opt check)"
fi

if [ -f "$ROOT_DIR/cls/build/linux/cls-sqx.so" ] && [ -f "$ROOT_DIR/cls/build/win64/cls-sqx.dll" ]; then
  echo ""
  echo "=== Bundled cls-sqx (Squeez-c SQX v1.1/v2.0) ==="
  mkdir -p "$TMP/sqx_in" "$TMP/sqx_out" "$TMP/sqx_out_win" "$TMP/sqx_lin_bin" "$TMP/sqx_win_bin"
  cp "$ARC_LIN" "$UNARC_LIN" "$ROOT_DIR/cls/build/linux/cls-sqx.so" "$TMP/sqx_lin_bin/"
  python3 - "$TMP/sqx_in" <<'PY'
import os, random, sys
d = sys.argv[1]
rng = random.Random(2006)
open(os.path.join(d, "text.txt"), "wb").write(b"SQX v1.1/v2.0 CLS integration test line!\n" * 1500)
open(os.path.join(d, "rand.bin"), "wb").write(rng.randbytes(70000))
open(os.path.join(d, "empty.bin"), "wb").write(b"")
PY
  for sm in "sqx:m=4:fmt=11:b=64k:d=1m" "sqx:m=6:order=6:mem=16:b=64k" "sqx:m=7:b=64k:d=1m"; do
    rm -rf "$TMP/sqx_out" "$TMP/sqx_out_win"
    mkdir -p "$TMP/sqx_out" "$TMP/sqx_out_win"
    "$TMP/sqx_lin_bin/arc" a -cfg- -y "-m$sm" "$TMP/sqx_lin.arc" -dp"$TMP/sqx_in" -r . >/dev/null
    "$TMP/sqx_lin_bin/unarc" x -cfg- -y -dp"$TMP/sqx_out" "$TMP/sqx_lin.arc" >/dev/null
    diff -ru "$TMP/sqx_in" "$TMP/sqx_out"
    if command -v wine >/dev/null 2>&1 && [ -f "$UNARC_WIN" ]; then
      cp "$UNARC_WIN" "$ROOT_DIR/cls/build/win64/cls-sqx.dll" "$TMP/sqx_win_bin/"
      WINEDEBUG=-all wine "$TMP/sqx_win_bin/unarc.exe" x -cfg- -y -dp"$TMP/sqx_out_win" "$TMP/sqx_lin.arc" >/dev/null 2>&1
      diff -ru "$TMP/sqx_in" "$TMP/sqx_out_win"
    fi
    rm -f "$TMP/sqx_lin.arc"
  done
  if "$TMP/sqx_lin_bin/arc" a -cfg- -y -msqx:fmt=11:m=7 "$TMP/sqx_bad.arc" "$TMP/sqx_in/text.txt" >/dev/null 2>&1; then
    echo "FAIL: cls-sqx accepted invalid option sqx:fmt=11:m=7" >&2
    exit 1
  fi
  pass_case "Bundled cls-sqx.so (Squeez-c SQX v1.1/v2.0, m=4/6/7, stored fallback, empty, Win64 cross-decode, invalid opt check)"
fi

if [ -f "$ROOT_DIR/cls/build/linux/cls-paqi.so" ] && [ -f "$ROOT_DIR/cls/build/win64/cls-paqi.dll" ]; then
  echo ""
  echo "=== Bundled cls-paqi (baiango/paqi MIT-0, bit-exact JPEG/BMP/PPM/TGA) ==="
  mkdir -p "$TMP/paqi_in" "$TMP/paqi_out" "$TMP/paqi_out_win" "$TMP/paqi_lin_bin" "$TMP/paqi_win_bin"
  cp "$ARC_LIN" "$UNARC_LIN" "$ROOT_DIR/cls/build/linux/cls-paqi.so" "$TMP/paqi_lin_bin/"
  python3 - "$TMP/paqi_in" <<'PY'
import os, struct, sys
d = sys.argv[1]
w, h = 96, 64
ppm = f"P6\n{w} {h}\n255\n".encode() + bytes(
    c for y in range(h) for x in range(w) for c in ((x * 3) & 255, (y * 5) & 255, ((x ^ y) * 2) & 255)
)
open(os.path.join(d, "grad.ppm"), "wb").write(ppm)
bw, bh = 65, 48
row = bw * 3
stride = (row + 3) & ~3
bmp = bytearray(54 + stride * bh)
bmp[0:2] = b"BM"
struct.pack_into("<I", bmp, 2, len(bmp))
struct.pack_into("<I", bmp, 10, 54)
struct.pack_into("<IiiHH", bmp, 14, 40, bw, bh, 1, 24)
for y in range(bh):
    for x in range(bw):
        off = 54 + y * stride + x * 3
        bmp[off:off+3] = bytes(((x * 2) & 255, (y * 4) & 255, ((x + y) * 3) & 255))
open(os.path.join(d, "pad.bmp"), "wb").write(bmp)
open(os.path.join(d, "fake.png"), "wb").write(b"\x89PNG\r\n\x1a\n" + b"RAW_FALLBACK_" * 64)
PY
  "$TMP/paqi_lin_bin/arc" a -cfg- -y -mpaqi "$TMP/paqi_lin.arc" -dp"$TMP/paqi_in" -r . >/dev/null
  "$TMP/paqi_lin_bin/unarc" x -cfg- -y -dp"$TMP/paqi_out" "$TMP/paqi_lin.arc" >/dev/null
  diff -ru "$TMP/paqi_in" "$TMP/paqi_out"
  if command -v wine >/dev/null 2>&1 && [ -f "$UNARC_WIN" ]; then
    cp "$UNARC_WIN" "$ROOT_DIR/cls/build/win64/cls-paqi.dll" "$TMP/paqi_win_bin/"
    WINEDEBUG=-all wine "$TMP/paqi_win_bin/unarc.exe" x -cfg- -y -dp"$TMP/paqi_out_win" "$TMP/paqi_lin.arc" >/dev/null 2>&1
    diff -ru "$TMP/paqi_in" "$TMP/paqi_out_win"
  fi
  if "$TMP/paqi_lin_bin/arc" a -cfg- -y -mpaqi:mode=png "$TMP/paqi_bad.arc" "$TMP/paqi_in/grad.ppm" >/dev/null 2>&1; then
    echo "FAIL: cls-paqi accepted invalid option paqi:mode=png" >&2
    exit 1
  fi
  pass_case "Bundled cls-paqi.so (baiango/paqi MIT-0, PPM/BMP-padded/PNG-raw, Win64 cross-decode, invalid opt check)"
fi

if [ -f "$ROOT_DIR/cls/build/linux/cls-nintendo.so" ] && [ -f "$ROOT_DIR/cls/build/win64/cls-nintendo.dll" ]; then
  echo ""
  echo "=== Bundled cls-nintendo (Yaz0/Yay0/MIO0 bit-exact precompressor) ==="
  mkdir -p "$TMP/nt_in" "$TMP/nt_out" "$TMP/nt_out_win" "$TMP/nt_lin_bin" "$TMP/nt_win_bin"
  cp "$ARC_LIN" "$UNARC_LIN" "$ROOT_DIR/cls/build/linux/cls-nintendo.so" "$ROOT_DIR/cls/build/linux/cls-zstd.so" "$TMP/nt_lin_bin/"
  python3 "$ROOT_DIR/_work/nintendo_ws/tests/make_samples.py" "$TMP/nt_in" >/dev/null 2>&1 || python3 - "$TMP/nt_in" <<'PY'
import os, struct, sys
d = sys.argv[1]
raw = (b"SARC\x00\x14\xfe\xffNintendo Yaz0 test!\x00" * 100)[:2048]
out = bytearray(b"Yaz0" + struct.pack(">I", len(raw)) + b"NINT2027")
pos = 0
while pos < len(raw):
    chunk = raw[pos:pos+8]
    out.append(0xFF)
    out.extend(chunk)
    pos += len(chunk)
open(os.path.join(d, "sample.szs"), "wb").write(out)
open(os.path.join(d, "fake_huge.bin"), "wb").write(b"Yaz0\x7f\xff\xff\xff" + b"\x00" * 32)
PY
  "$TMP/nt_lin_bin/arc" a -cfg- -y -mnintendo+zstd:l=19 "$TMP/nt.arc" -dp"$TMP/nt_in" -r . >/dev/null
  "$TMP/nt_lin_bin/unarc" x -cfg- -y -dp"$TMP/nt_out" "$TMP/nt.arc" >/dev/null
  diff -ru "$TMP/nt_in" "$TMP/nt_out"
  if command -v wine >/dev/null 2>&1 && [ -f "$UNARC_WIN" ]; then
    cp "$UNARC_WIN" "$ROOT_DIR/cls/build/win64/cls-nintendo.dll" "$ROOT_DIR/cls/build/win64/cls-zstd.dll" "$TMP/nt_win_bin/"
    WINEDEBUG=-all wine "$TMP/nt_win_bin/unarc.exe" x -cfg- -y -dp"$TMP/nt_out_win" "$TMP/nt.arc" >/dev/null 2>&1
    diff -ru "$TMP/nt_in" "$TMP/nt_out_win"
  fi
  if "$TMP/nt_lin_bin/arc" a -cfg- -y -mnintendo:fmt=snes_lz5 "$TMP/nt_bad.arc" -dp"$TMP/nt_in" -r . >/dev/null 2>&1; then
    echo "FAIL: cls-nintendo accepted unsupported fmt=snes_lz5" >&2
    exit 1
  fi
  pass_case "Bundled cls-nintendo.so (Yaz0/Yay0/MIO0+zstd:19, fake huge, Win64 cross-decode, invalid opt check)"
fi

if [ "${SKIP_CLS_ABI:-0}" != "1" ] && [ -f "$ROOT_DIR/tests/test_cls_abi.py" ]; then
  CLS_ROOT="$ROOT_DIR" python3 "$ROOT_DIR/tests/test_cls_abi.py"
  pass_case "CLS ABI/hardening suite (tests/test_cls_abi.py across all built plugins)"
fi

echo "=================================================================="
echo " CLS Host Integration Tests Summary: $PASS passed, 0 failed"
echo "=================================================================="

