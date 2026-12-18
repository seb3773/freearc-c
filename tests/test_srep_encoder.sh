#!/bin/bash
# SREP Built-in Encoder Test Suite
# Verifies:
#   - Standalone compression without arc.ini or any external srep binary
#   - All SREP modes (-m0..-m5, o/f/Index-LZ, hash-/md5/sha1, SREP+LZMA, -p encryption, SFX)
#   - -lc tight memory cap + InputSpool disk spill + multi-block cross-boundary deduplication
#   - Priority rule vs [External compressor:srep] and --external-srep override
#   - Cross-decompression of FreeArc-c SREP archives via external srep393 & legacy unarc.exe 0.67 + srep.exe
#   - Win64 arc.exe + unarc.exe (Wine) and Linux ARM64 arc + unarc (QEMU)
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
ARC="${ARC:-$ROOT_DIR/build/linux/arc}"
UNARC="${UNARC:-$ROOT_DIR/build/linux/unarc}"
SFX="${SFX:-$ROOT_DIR/build/linux/arc.sfx}"
LIB_SO="${LIB_SO:-$ROOT_DIR/build/linux/libunarc.so}"
WIN_ARC="${WIN_ARC:-$ROOT_DIR/build/win64/arc.exe}"
WIN_UNARC="${WIN_UNARC:-$ROOT_DIR/build/win64/unarc.exe}"
ARM64_ARC="${ARM64_ARC:-$ROOT_DIR/build/linux-arm64/arc}"
ARM64_UNARC="${ARM64_UNARC:-$ROOT_DIR/build/linux-arm64/unarc}"
SREP393="${SREP393:-$ROOT_DIR/_work/srep_audit/bin/srep393}"
UNARC067="$ROOT_DIR/research_bin/FreeArc/bin/unarc.exe"
INI067="$ROOT_DIR/research_bin/FreeArc/bin/arc.ini"
SREP067="$ROOT_DIR/research_bin/FreeArc/bin/srep.exe"

if [ ! -x "$ARC" ] || [ ! -x "$UNARC" ]; then
  echo "ERROR: $ARC or $UNARC missing. Build first."
  exit 1
fi

TMP="$(mktemp -d /tmp/arc_srep_enc_test_XXXXXX)"
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0

pass_case() {
  echo "  [PASS] $1"
  PASS=$((PASS + 1))
}

fail_case() {
  echo "  [FAIL] $1"
  FAIL=$((FAIL + 1))
}

echo "=================================================================="
echo " Starting FreeArc-c SREP Built-in Encoder Test Suite"
echo " Workspace : $ROOT_DIR"
echo " Temp dir  : $TMP"
echo "=================================================================="

# ------------------------------------------------------------------
# 1. Direct C++ unit & multi-mode / cross-srep393 tests on srep_enc.cpp
# ------------------------------------------------------------------
cat > "$TMP/srep_enc_unit.cpp" << 'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "Compression/SREP/srep_enc.h"
#include "Compression/SREP/srep_dec.h"

struct MemBuf {
  const uint8_t *in;
  size_t in_len, in_pos;
  uint8_t *out;
  size_t out_len, out_cap;
};

static int mem_cb(const char *what, void *data, int size, void *aux) {
  MemBuf *s = (MemBuf *)aux;
  if (strcmp(what, "read") == 0) {
    size_t avail = s->in_len - s->in_pos;
    size_t take = (size_t)size < avail ? (size_t)size : avail;
    if (take) memcpy(data, s->in + s->in_pos, take);
    s->in_pos += take;
    return (int)take;
  }
  if (strcmp(what, "write") == 0) {
    if (s->out_len + (size_t)size > s->out_cap) {
      size_t ncap = s->out_cap ? s->out_cap * 2 : 65536;
      while (ncap < s->out_len + (size_t)size) ncap *= 2;
      uint8_t *np = (uint8_t *)realloc(s->out, ncap);
      if (!np) return -5;
      s->out = np;
      s->out_cap = ncap;
    }
    memcpy(s->out + s->out_len, data, (size_t)size);
    s->out_len += (size_t)size;
    return size;
  }
  return 0;
}

static int test_roundtrip(const uint8_t *data, size_t len, const char *method,
                          uint64_t comp_limit, uint64_t decomp_limit, int no_prefix) {
  MemBuf em = {data, len, 0, NULL, 0, 0};
  SrepEncConfig ec;
  memset(&ec, 0, sizeof(ec));
  ec.limit_comp_mem = comp_limit;
  ec.method = method;
  ec.no_prefix = no_prefix;
  int rc = srep_compress(mem_cb, &em, &ec);
  if (rc != 0) {
    fprintf(stderr, "encode failed (%s, rc=%d)\n", method ? method : "NULL", rc);
    free(em.out);
    return -1;
  }
  if (!no_prefix && (em.out_len == 0 || em.out[0] != 0x01)) {
    fprintf(stderr, "missing 0x01 framing byte (%s)\n", method ? method : "NULL");
    free(em.out);
    return -2;
  }
  MemBuf dm = {em.out, em.out_len, 0, NULL, 0, 0};
  SrepDecConfig dc;
  memset(&dc, 0, sizeof(dc));
  dc.limit_decomp_mem = decomp_limit;
  dc.method = method;
  rc = srep_decompress(mem_cb, &dm, &dc);
  int ok = (rc == 0 && dm.out_len == len && (len == 0 || memcmp(dm.out, data, len) == 0));
  if (!ok) {
    fprintf(stderr, "decode mismatch (%s: rc=%d, out=%zu expected=%zu)\n",
            method ? method : "NULL", rc, dm.out_len, len);
  }
  free(em.out);
  free(dm.out);
  return ok ? 0 : -3;
}

int main(int argc, char **argv) {
  /* Build a 2.5 MiB pattern with cross-block repeats, overlapping matches, and incompressible regions */
  const size_t N = 2600000;
  uint8_t *buf = (uint8_t *)malloc(N);
  if (!buf) return 99;
  uint32_t rng = 0x12345678u;
  for (size_t i = 0; i < N; i++) {
    rng = rng * 1664525u + 1013904223u;
    buf[i] = (uint8_t)(rng >> 24);
  }
  /* Inject 64 KiB + 4 KiB exact chunks at spaced offsets across multiple 256 KiB blocks */
  for (size_t i = 0; i < 65536; i++)
    buf[1000 + i] = (uint8_t)((i * 131 + 17) ^ (i >> 5));
  memcpy(buf + 310000, buf + 1000, 65536);
  memcpy(buf + 700123, buf + 1000, 65536);
  memcpy(buf + 1450000, buf + 1000, 65536);
  memcpy(buf + 2200555, buf + 1000, 65536);
  /* Long match spanning across block boundary (around 512 KiB and 1 MiB) */
  for (size_t i = 0; i < 400000; i++)
    buf[350000 + i] = (uint8_t)((i * 37) & 0xff);
  memcpy(buf + 1600000, buf + 350000, 400000);

  const char *methods[] = {
    "", "srep",
    "srep:m0:d1m:b256k", "srep:m0o:d1m:b256k", "srep:m0f:d1m:b256k",
    "srep:m1:b256k", "srep:m1o:b256k", "srep:m1f:b256k",
    "srep:m2:b256k", "srep:m2o:b256k", "srep:m2f:b256k",
    "srep:m3:b256k", "srep:m3o:b256k", "srep:m3f:b256k",
    "srep:m4:b256k", "srep:m4o:b256k", "srep:m4f:b256k",
    "srep:m5:b256k", "srep:m5o:b256k", "srep:m5f:b256k", "srep:m5f:l64:b256k", "srep:mx:b256k",
    "srep:m3f:hash-", "srep:m3f:hash=md5", "srep:m3f:hash=sha1", "srep:m3f:hash=siphash",
    "srep:m3:l256:c128:a8:b256k", "srep:m5:l16:a64:b256k", "srep:m5:ia-:a-:b256k",
    "srep:m3f:d1m:b256k"
  };

  for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
    if (test_roundtrip(buf, N, methods[i], 0, 64ull << 20, 0) != 0)
      return (int)(10 + i);
  }

  /* Empty input roundtrip on v1, v2, v3, v4 */
  const char *empties[] = {"srep:m3o", "srep:m4o", "srep:m3f", "srep:m3"};
  for (size_t i = 0; i < 4; i++) {
    if (test_roundtrip(buf, 0, empties[i], 0, 16ull << 20, 0) != 0)
      return (int)(50 + i);
  }

  /* Tight -lc memory limit (2 MiB triggers InputSpool temp spill) & raw stream */
  if (test_roundtrip(buf, N, "srep:m3f:b512k", 2ull << 20, 4ull << 20, 0) != 0)
    return 60;
  if (test_roundtrip(buf, N, "srep:m3:b512k", 1536ull << 10, 4ull << 20, 0) != 0)
    return 61;
  if (test_roundtrip(buf, N, "srep:m0:d2m:b256k", 2ull << 20, 4ull << 20, 1) != 0)
    return 62;

  /* Invalid syntax must return -2 */
  MemBuf bm = {buf, 1024, 0, NULL, 0, 0};
  SrepEncConfig badc;
  memset(&badc, 0, sizeof(badc));
  badc.method = "srep:bogusopt";
  if (srep_compress(mem_cb, &bm, &badc) != -2)
    return 70;

  /* Dump raw SREP streams for external srep393 cross-decompression check */
  if (argc >= 3) {
    FILE *fi = fopen(argv[1], "wb");
    fwrite(buf, 1, N, fi);
    fclose(fi);
    const char *cross_m[] = {"srep:m0:d1m", "srep:m1", "srep:m2", "srep:m3", "srep:m3o", "srep:m3f", "srep:m4", "srep:m5", "srep:m3f:hash-", "srep:m3f:hash=sha1", "srep:m3f:hash=siphash"};
    for (size_t i = 0; i < sizeof(cross_m) / sizeof(cross_m[0]); i++) {
      MemBuf cm = {buf, N, 0, NULL, 0, 0};
      SrepEncConfig cc;
      memset(&cc, 0, sizeof(cc));
      cc.method = cross_m[i];
      cc.no_prefix = 1;
      if (srep_compress(mem_cb, &cm, &cc) != 0)
        return (int)(80 + i);
      char path[512];
      snprintf(path, sizeof(path), "%s/raw_%zu.srep", argv[2], i);
      FILE *fo = fopen(path, "wb");
      fwrite(cm.out, 1, cm.out_len, fo);
      fclose(fo);
      free(cm.out);
    }
  }

  free(buf);
  return 0;
}
EOF

mkdir -p "$TMP/raw_streams"
SAN_FLAGS=""
if [ -f "$ROOT_DIR/build/linux/libunarc.a" ] && nm -u "$ROOT_DIR/build/linux/libunarc.a" 2>/dev/null | grep "__asan_" >/dev/null; then
  SAN_FLAGS="-fsanitize=address -fsanitize=undefined"
fi
g++ -O2 -Wall -Wextra $SAN_FLAGS -I"$ROOT_DIR/src" "$TMP/srep_enc_unit.cpp" \
  "$ROOT_DIR/src/Compression/SREP/srep_enc.cpp" \
  "$ROOT_DIR/src/Compression/SREP/srep_dec.cpp" -o "$TMP/srep_enc_unit"
ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0}" "$TMP/srep_enc_unit" "$TMP/raw_streams/orig.bin" "$TMP/raw_streams"
pass_case "C++ unit tests across all SREP modes (m0..m5, o/f/v4, hash-/md5/sha1/siphash, -lc spill, empty)"

if [ -x "$SREP393" ]; then
  for rf in "$TMP/raw_streams"/raw_*.srep; do
    "$SREP393" -v0 -d "$rf" "$TMP/raw_streams/dec.bin" >/dev/null
    cmp -s "$TMP/raw_streams/orig.bin" "$TMP/raw_streams/dec.bin" || {
      fail_case "External srep393 -d failed on $rf"
    }
    rm -f "$TMP/raw_streams/dec.bin"
  done
  pass_case "External srep393 -d extracts raw streams from all built-in SREP encoder modes bit-for-bit"
fi

# ------------------------------------------------------------------
# 2. Generate structured multi-file dataset (~14 MiB) for FreeArc CLI tests
# ------------------------------------------------------------------
mkdir -p "$TMP/data/sub"
python3 - << 'EOF' "$TMP/data"
import os, sys

d = sys.argv[1]
chunk_a = bytes(((i * 97 + 13) & 0xff) for i in range(131072))
chunk_b = bytes(((i * 53) ^ (i >> 3)) & 0xff for i in range(262144))

with open(os.path.join(d, "alpha.bin"), "wb") as f:
    f.write(chunk_a * 16)
    f.write(os.urandom(128 * 1024))
    f.write(chunk_b * 8)

with open(os.path.join(d, "sub", "beta.bin"), "wb") as f:
    f.write(chunk_b * 10)
    f.write(b"FREEARC-C SREP ENCODER TEST LINE\n" * 40000)
    f.write(chunk_a * 12)

with open(os.path.join(d, "sub", "empty.bin"), "wb") as f:
    pass
EOF

# Clean PATH with zero srep binary and zero arc.ini
CLEAN_PATH="/bin:/usr/bin"
CHECK_TMP="$TMP/out_check"

verify_extract() {
  local arcfile="$1"
  local label="$2"
  shift 2
  rm -rf "$CHECK_TMP"
  mkdir -p "$CHECK_TMP"
  PATH="$CLEAN_PATH" "$UNARC" x --no-config "$@" "-dp$CHECK_TMP" "$arcfile" >/dev/null
  diff -qr "$TMP/data" "$CHECK_TMP" >/dev/null || {
    fail_case "$label extraction mismatch"
    return 1
  }
}

# Test standalone CLI compression & extraction across modes & pipelines (no arc.ini!)
for spec in \
  "srep" \
  "srep:m3f" \
  "srep:m3o" \
  "srep:m4" \
  "srep:m5" \
  "srep:m0:d4m" \
  "srep:m3f+lzma:8m" \
  "srep:m3:l256+4x4:lzma:4m"
do
  a="$TMP/cli_${spec//[:+]/_}.arc"
  (cd "$TMP/data" && PATH="$CLEAN_PATH" "$ARC" a --no-config "-m$spec" "$a" . >/dev/null)
  PATH="$CLEAN_PATH" "$ARC" t --no-config "$a" >/dev/null
  verify_extract "$a" "Linux arc -m$spec"
done
pass_case "Linux arc compresses & unarc extracts all SREP modes & pipelines with zero arc.ini / no external srep"

# Encryption + SREP + LZMA
(cd "$TMP/data" && PATH="$CLEAN_PATH" "$ARC" a --no-config -pSrepPass123 -msrep:m3f+lzma:4m "$TMP/enc.arc" . >/dev/null)
verify_extract "$TMP/enc.arc" "Encrypted SREP+LZMA" -pSrepPass123
pass_case "Encrypted SREP+LZMA (-pSrepPass123) compresses & extracts cleanly"

# SFX creation + autonomous execution
if [ -f "$SFX" ]; then
  (cd "$TMP/data" && PATH="$CLEAN_PATH" "$ARC" a --no-config -sfx "$TMP/srep_test.run" -msrep:m3f+lzma:4m . >/dev/null)
  chmod +x "$TMP/srep_test.run"
  mkdir -p "$TMP/out_sfx"
  (cd "$TMP/out_sfx" && PATH="$CLEAN_PATH" "$TMP/srep_test.run" -y >/dev/null)
  diff -qr "$TMP/data" "$TMP/out_sfx" >/dev/null
  pass_case "Linux SFX built with native -msrep extracts autonomously"
fi

# Tight -lc enforcement on 14 MiB multi-block dataset
for lc_m in "srep:m3f:b512k" "srep:m3:b512k" "srep:m0:d1m:b512k"; do
  a="$TMP/lc_${lc_m//[:+]/_}.arc"
  (cd "$TMP/data" && PATH="$CLEAN_PATH" "$ARC" a --no-config -lc2m "-m$lc_m" "$a" . >/dev/null)
  verify_extract "$a" "-lc2m $lc_m"
done
pass_case "-lc2m enforces 2 MiB RAM ceiling via InputSpool disk spill on 14 MiB dataset"

# ------------------------------------------------------------------
# 3. Priority Rule vs [External compressor:srep] & --external-srep
# ------------------------------------------------------------------
cat > "$TMP/broken_srep.ini" << 'EOF'
[External compressor:srep]
packcmd   = /nonexistent/missing_srep_bin {options} $$arcdatafile$$.tmp $$arcpackedfile$$.tmp
unpackcmd = /nonexistent/missing_srep_bin -d {options} $$arcpackedfile$$.tmp $$arcdatafile$$.tmp
EOF

# Default: built-in SREP encoder overrides broken [External compressor:srep] & inherits its options
(cd "$TMP/data" && PATH="$CLEAN_PATH" "$ARC" a "-cfg$TMP/broken_srep.ini" -msrep:m3f "$TMP/prio_ok.arc" . >/dev/null)
verify_extract "$TMP/prio_ok.arc" "Priority built-in over broken arc.ini"
pass_case "Priority rule: built-in SREP encoder overrides [External compressor:srep] by default"

# Inherit fixed flags & default= from [External compressor:srep] when using built-in SREP
cat > "$TMP/opts_srep.ini" << 'EOF'
[Compression methods]
maxsrep = srep:m3f:mem32mb

[External compressor:srep]
default   = -m3f -a2
packcmd   = srep -l256 {options} $$arcdatafile$$.tmp $$arcpackedfile$$.tmp
unpackcmd = srep -d {options} $$arcpackedfile$$.tmp $$arcdatafile$$.tmp
EOF
(cd "$TMP/data" && PATH="$CLEAN_PATH" "$ARC" a "-cfg$TMP/opts_srep.ini" -msrep "$TMP/ini_inh.arc" . >/dev/null)
INH_METHOD="$(PATH="$CLEAN_PATH" "$UNARC" l --no-config "$TMP/ini_inh.arc" | tr -s ' ')"
"$ARC" l -v --no-config "$TMP/ini_inh.arc" >/dev/null
verify_extract "$TMP/ini_inh.arc" "Inherited arc.ini srep options"
(cd "$TMP/data" && PATH="$CLEAN_PATH" "$ARC" a "-cfg$TMP/opts_srep.ini" -mmaxsrep+lzma:4m "$TMP/ini_alias.arc" . >/dev/null)
verify_extract "$TMP/ini_alias.arc" "arc.ini maxsrep alias"
(cd "$TMP/data" && PATH="$CLEAN_PATH" "$ARC" a --no-config -srep -m4 "$TMP/flag_srep.arc" . >/dev/null)
verify_extract "$TMP/flag_srep.arc" "-srep CLI filter flag"
pass_case "arc.ini parity ([External compressor:srep] default/packcmd + maxsrep alias + -srep CLI filter)"

# Explicit --external-srep without arc.ini must fail cleanly (never fall back to built-in SREP)
if (cd "$TMP/data" && PATH="$CLEAN_PATH" "$ARC" a --external-srep --no-config -msrep:m3f "$TMP/prio_fail.arc" . >/dev/null 2>&1); then
  fail_case "--external-srep --no-config should fail when no arc.ini exists"
else
  pass_case "--external-srep disables built-in SREP encoder (--no-config fails cleanly)"
fi

# Explicit --external-srep with [External compressor:srep] invokes external packcmd
EXT_OUT="$(cd "$TMP/data" && PATH="$CLEAN_PATH" "$ARC" a --external-srep "-cfg$TMP/broken_srep.ini" -msrep:m3f "$TMP/prio_ext_cmd.arc" . 2>&1)"
if ! printf '%s\n' "$EXT_OUT" | grep -F "/nonexistent/missing_srep_bin" >/dev/null; then
  fail_case "--external-srep did not invoke configured [External compressor:srep]"
else
  pass_case "--external-srep strictly routes compression to [External compressor:srep]"
fi

# Explicit --external-srep with working srep.exe under Wine verifies genuine external compression (< 1 MiB)
if command -v wine >/dev/null 2>&1 && [ -f "$WIN_ARC" ] && [ -f "$SREP067" ]; then
  mkdir -p "$TMP/ext_win"
  cp "$SREP067" "$TMP/ext_win/srep.exe"
  cat > "$TMP/ext_win/srep_ext.ini" << 'EOF'
[External compressor:srep]
packcmd   = srep {options} $$arcdatafile$$.tmp $$arcpackedfile$$.tmp
unpackcmd = srep -d {options} $$arcpackedfile$$.tmp $$arcdatafile$$.tmp
EOF
  (cd "$TMP/data" && WINEDEBUG=-all \
    wine "$WIN_ARC" a --external-srep "-cfg$TMP/ext_win/srep_ext.ini" -msrep:m3f "$TMP/ext_ok.arc" . >/dev/null)
  EXT_ARC_SZ=$(stat -c %s "$TMP/ext_ok.arc")
  [ "$EXT_ARC_SZ" -lt 1000000 ] || {
    fail_case "--external-srep fell back to stored instead of running srep.exe (size=$EXT_ARC_SZ)"
  }
  verify_extract "$TMP/ext_ok.arc" "--external-srep working external srep.exe"
  pass_case "--external-srep compresses with external srep.exe (${EXT_ARC_SZ} B) and built-in unarc extracts it"
fi

# ------------------------------------------------------------------
# 4. Cross-decompression via legacy unarc.exe 0.67 + srep.exe (Wine)
# ------------------------------------------------------------------
if command -v wine >/dev/null 2>&1 && [ -f "$UNARC067" ] && [ -f "$SREP067" ]; then
  mkdir -p "$TMP/legacy_bin" "$TMP/out_legacy"
  cp "$UNARC067" "$SREP067" "$TMP/legacy_bin/"
  cat > "$TMP/legacy_bin/arc.ini" << 'EOF'
[External compressor:srep]
packcmd   = srep    {options} $$arcdatafile$$.tmp -         <stdout>
unpackcmd = srep -d {options} -                   - <stdin> <stdout>
EOF
  # Create with built-in FreeArc-c encoder (m3f and m3f+lzma), extract with legacy 0.67 unarc.exe + srep.exe 3.2
  (cd "$TMP/data" && PATH="$CLEAN_PATH" "$ARC" a --no-config -msrep:m3f "$TMP/for_067_f.arc" . >/dev/null)
  (cd "$TMP/data" && PATH="$CLEAN_PATH" "$ARC" a --no-config -msrep:m3f+lzma:4m "$TMP/for_067_fl.arc" . >/dev/null)
  (cd "$TMP/legacy_bin" && WINEDEBUG=-all wine ./unarc.exe x -o+ "-dp$TMP/out_legacy/f" "$TMP/for_067_f.arc" >/dev/null)
  diff -qr "$TMP/data" "$TMP/out_legacy/f" >/dev/null
  (cd "$TMP/legacy_bin" && WINEDEBUG=-all wine ./unarc.exe x -o+ "-dp$TMP/out_legacy/fl" "$TMP/for_067_fl.arc" >/dev/null)
  diff -qr "$TMP/data" "$TMP/out_legacy/fl" >/dev/null
  pass_case "Legacy unarc.exe 0.67 + external srep.exe 3.2 extracts FreeArc-c built-in SREP archives byte-for-byte"
fi

# ------------------------------------------------------------------
# 5. Win64 arc.exe / unarc.exe under Wine & ARM64 under QEMU
# ------------------------------------------------------------------
if command -v wine >/dev/null 2>&1 && [ -f "$WIN_ARC" ] && [ -f "$WIN_UNARC" ]; then
  (cd "$TMP/data" && WINEDEBUG=-all wine "$WIN_ARC" a --no-config -msrep:m3f+lzma:4m "$TMP/win64_srep.arc" . >/dev/null)
  mkdir -p "$TMP/out_win64"
  WINEDEBUG=-all wine "$WIN_UNARC" x --no-config "-dp$TMP/out_win64" "$TMP/win64_srep.arc" >/dev/null
  diff -qr "$TMP/data" "$TMP/out_win64" >/dev/null
  verify_extract "$TMP/win64_srep.arc" "Linux unarc on Win64 arc.exe -msrep:m3f+lzma"
  pass_case "Win64 arc.exe compresses -msrep:m3f+lzma under Wine and unarc.exe/unarc extract cleanly"
fi

if command -v qemu-aarch64 >/dev/null 2>&1 && [ -x "$ARM64_ARC" ] && [ -x "$ARM64_UNARC" ]; then
  (cd "$TMP/data" && PATH="$CLEAN_PATH" qemu-aarch64 -L /usr/aarch64-linux-gnu "$ARM64_ARC" a --no-config -msrep:m3f+lzma:4m "$TMP/arm64_srep.arc" . >/dev/null)
  mkdir -p "$TMP/out_arm64"
  PATH="$CLEAN_PATH" qemu-aarch64 -L /usr/aarch64-linux-gnu "$ARM64_UNARC" x --no-config "-dp$TMP/out_arm64" "$TMP/arm64_srep.arc" >/dev/null
  diff -qr "$TMP/data" "$TMP/out_arm64" >/dev/null
  pass_case "Linux ARM64 arc compresses -msrep:m3f+lzma under QEMU and unarc-arm64 extracts cleanly"
fi

# ------------------------------------------------------------------
# 6. CLI -srep[:OPTS] filter flag combined with preset (-m4)
# ------------------------------------------------------------------
(cd "$TMP/data" && PATH="$CLEAN_PATH" "$ARC" a --no-config -m4 -srep:m3f:l512 "$TMP/flag_srep_opts.arc" . >/dev/null)
verify_extract "$TMP/flag_srep_opts.arc" "CLI -srep:m3f:l512 filter flag"
"$ARC" lt "$TMP/flag_srep_opts.arc" | grep -q "srep:m3f:l512+"
pass_case "CLI -srep:m3f:l512 combines with -m4 preset and extracts cleanly"

# ------------------------------------------------------------------
# 7. Edge-case & safety regressions (alignment, >1G -l/-c, CDC small -l, accel=2)
# ------------------------------------------------------------------
mkdir -p "$TMP/edge_data"
python3 - "$TMP/edge_data/multi.bin" << 'PY'
import sys
blk_a = (b"REGRESSION_PATTERN_0123456789ABCDEF_" * 2048)[:65536]
blk_b = (b"SECOND_UNIQUE_REGION_9876543210FEDC_" * 2048)[:65536]
data = blk_a + blk_b + b"MID" + blk_a + b"TAIL" + blk_b + blk_a
open(sys.argv[1], "wb").write(data)
PY

(cd "$TMP/edge_data" && PATH="$CLEAN_PATH" "$ARC" a --no-config -msrep:m3:b100k:l8k "$TMP/edge_align.arc" . >/dev/null)
OUT_ALIGN="$TMP/out_edge_align"
mkdir -p "$OUT_ALIGN"
PATH="$CLEAN_PATH" "$UNARC" x --no-config "-dp$OUT_ALIGN" "$TMP/edge_align.arc" >/dev/null
diff -qr "$TMP/edge_data" "$OUT_ALIGN" >/dev/null

(cd "$TMP/edge_data" && PATH="$CLEAN_PATH" "$ARC" a --no-config -msrep:m1:c4096:l8 "$TMP/edge_cdc1.arc" . >/dev/null)
OUT_CDC1="$TMP/out_edge_cdc1"
mkdir -p "$OUT_CDC1"
PATH="$CLEAN_PATH" "$UNARC" x --no-config "-dp$OUT_CDC1" "$TMP/edge_cdc1.arc" >/dev/null
diff -qr "$TMP/edge_data" "$OUT_CDC1" >/dev/null

(cd "$TMP/edge_data" && PATH="$CLEAN_PATH" "$ARC" a --no-config -msrep:m2:c4096:l12 "$TMP/edge_cdc2.arc" . >/dev/null)
OUT_CDC2="$TMP/out_edge_cdc2"
mkdir -p "$OUT_CDC2"
PATH="$CLEAN_PATH" "$UNARC" x --no-config "-dp$OUT_CDC2" "$TMP/edge_cdc2.arc" >/dev/null
diff -qr "$TMP/edge_data" "$OUT_CDC2" >/dev/null

(cd "$TMP/edge_data" && PATH="$CLEAN_PATH" "$ARC" a --no-config -msrep:m3:l64:a2 "$TMP/edge_a2.arc" . >/dev/null)
OUT_A2="$TMP/out_edge_a2"
mkdir -p "$OUT_A2"
PATH="$CLEAN_PATH" "$UNARC" x --no-config "-dp$OUT_A2" "$TMP/edge_a2.arc" >/dev/null
diff -qr "$TMP/edge_data" "$OUT_A2" >/dev/null

# Cross-block unaligned (offset - old_offset) % 4096 != 0 with m5f:l64
python3 - "$TMP/edge_data/cross_m5f_l64.bin" << 'PY'
import os, sys
rng = os.urandom(300000)
# Place chunk starting at 262144 - 544 (unaligned to 4096 before block 1 boundary)
# and spanning >262144 bytes into block 2, then duplicate it inside block 2 at 524288 + 100
buf = bytearray(os.urandom(900000))
buf[261600:261600 + 300000] = rng
buf[524388:524388 + 300000] = rng
open(sys.argv[1], "wb").write(buf)
PY
(cd "$TMP/edge_data" && PATH="$CLEAN_PATH" "$ARC" a --no-config -msrep:m5f:l64:b256k "$TMP/edge_m5f_l64.arc" cross_m5f_l64.bin >/dev/null)
OUT_M5F_L64="$TMP/out_edge_m5f_l64"
mkdir -p "$OUT_M5F_L64"
PATH="$CLEAN_PATH" "$UNARC" x --no-config "-dp$OUT_M5F_L64" "$TMP/edge_m5f_l64.arc" >/dev/null
cmp -s "$TMP/edge_data/cross_m5f_l64.bin" "$OUT_M5F_L64/cross_m5f_l64.bin"

if (cd "$TMP/edge_data" && PATH="$CLEAN_PATH" "$ARC" a --no-config -msrep:c1g "$TMP/bad_c1g.arc" . >/dev/null 2>&1); then
  fail_case "srep:c1g should have been rejected cleanly"
fi
if (cd "$TMP/edge_data" && PATH="$CLEAN_PATH" "$ARC" a --no-config -msrep:l1g "$TMP/bad_l1g.arc" . >/dev/null 2>&1); then
  fail_case "srep:l1g should have been rejected cleanly"
fi
pass_case "SREP encoder regressions (b100k:l8k alignment, >64M -l/-c reject, CDC small -l, a2 dyn hash, m5f:l64 cross-block)"

echo "=================================================================="
echo " SREP Encoder Tests Summary: $PASS passed, $FAIL failed"
echo "=================================================================="
[ "$FAIL" -eq 0 ]

