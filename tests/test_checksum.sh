#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ARC="$ROOT/build/linux/arc"
UNARC="$ROOT/build/linux/unarc"
LIBSO="$ROOT/build/linux/libunarc.so"
INC="$ROOT/src"

if [ ! -x "$ARC" ] || [ ! -x "$UNARC" ] || [ ! -f "$LIBSO" ]; then
  echo "ERROR: build binaries first (make -C src all lib)"
  exit 1
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

PASS=0
ok()   { echo "  PASS: $1"; PASS=$((PASS + 1)); }
fail() { echo "  FAIL: $1"; exit 1; }

mkdir -p "$TMP/payload" "$TMP/out"
python3 - <<'PY' "$TMP/payload"
import os, sys
d = sys.argv[1]
with open(os.path.join(d, "alpha.txt"), "wb") as f:
    f.write(b"FreeArc checksum test line\n" * 400)
with open(os.path.join(d, "binary.bin"), "wb") as f:
    f.write(bytes((i * 37 + 13) & 0xFF for i in range(180000)))
PY

echo "=== 1. Default behavior stays unchanged (no sidecars created or checked) ==="
"$ARC" a -q "$TMP/plain.arc" -dp"$TMP" payload >/dev/null
[ ! -f "$TMP/plain.arc.sha256" ] && [ ! -f "$TMP/plain.arc.md5" ] && \
[ ! -f "$TMP/plain.sha256" ] && [ ! -f "$TMP/plain.md5" ] || fail "default run wrote unexpected sidecar"
"$UNARC" t -s1 "$TMP/plain.arc" >/dev/null || fail "default unarc test failed"
ok "default opt-in behavior (no sidecar emitted or required)"

echo "=== 2. Missing sidecar errors explicitly before unpacking ==="
mkdir -p "$TMP/out_missing"
set +e
OUT_MISS=$("$UNARC" x -o+ -dp"$TMP/out_missing" --verify-checksum "$TMP/plain.arc" 2>&1)
RC_MISS=$?
set -e
[ "$RC_MISS" -ne 0 ] || fail "expected error when --verify-checksum missing sidecar"
echo "$OUT_MISS" | grep -qi "checksum file not found" || fail "missing error diagnostic: $OUT_MISS"
[ -z "$(ls -A "$TMP/out_missing")" ] || fail "extracted files despite missing sidecar!"
ok "missing sidecar aborts cleanly before unpack"

echo "=== 3. SHA-256 & MD5 creation + system sha256sum/md5sum parity ==="
"$ARC" a -q --checksum=both "$TMP/both.arc" -dp"$TMP" payload >/dev/null
[ -f "$TMP/both.arc.sha256" ] && [ -f "$TMP/both.arc.md5" ] || fail "sidecars not created"
(cd "$TMP" && sha256sum -c both.arc.sha256 >/dev/null && md5sum -c both.arc.md5 >/dev/null) || fail "sha256sum/md5sum -c failed"
"$UNARC" t --verify-checksum "$TMP/both.arc" >/dev/null || fail "unarc t --verify-checksum failed"
"$ARC" t --verify-sha256 "$TMP/both.arc" >/dev/null || fail "arc t --verify-sha256 failed"
"$UNARC" t --verify-md5 "$TMP/both.arc" >/dev/null || fail "unarc t --verify-md5 failed"
ok "SHA-256 & MD5 creation, system parity, and unarc/arc verification"

echo "=== 4. --checksum-stem naming (<stem>.sha256 / <stem>.md5) ==="
"$ARC" a -q --sha256 --md5 --checksum-stem "$TMP/stemmed.arc" -dp"$TMP" payload >/dev/null
[ -f "$TMP/stemmed.sha256" ] && [ -f "$TMP/stemmed.md5" ] || fail "stem sidecars not created"
[ ! -f "$TMP/stemmed.arc.sha256" ] || fail "unexpected .arc.sha256 alongside --checksum-stem"
"$UNARC" x -o+ -dp"$TMP/out_stem" --verify-checksum "$TMP/stemmed.arc" >/dev/null || fail "stem verify extract failed"
cmp -s "$TMP/payload/binary.bin" "$TMP/out_stem/payload/binary.bin" || fail "extracted payload mismatch"
ok "--checksum-stem creation & verification"

echo "=== 5. Corrupt archive caught BEFORE decompression (0 files written) ==="
cp "$TMP/both.arc" "$TMP/bad.arc"
cp "$TMP/both.arc.sha256" "$TMP/bad.arc.sha256"
sed -i 's/both\.arc/bad.arc/' "$TMP/bad.arc.sha256"
"$UNARC" t --verify-checksum "$TMP/bad.arc" >/dev/null || fail "renamed bad.arc baseline verify failed"
python3 - <<'PY' "$TMP/bad.arc"
import sys
with open(sys.argv[1], "r+b") as f:
    f.seek(20)
    b = f.read(1)
    f.seek(20)
    f.write(bytes([b[0] ^ 0xFF]))
PY
mkdir -p "$TMP/out_bad"
set +e
OUT_BAD=$("$UNARC" x -o+ -dp"$TMP/out_bad" --verify-checksum "$TMP/bad.arc" 2>&1)
RC_BAD=$?
set -e
[ "$RC_BAD" -ne 0 ] || fail "expected checksum mismatch failure"
echo "$OUT_BAD" | grep -qi "mismatch" || fail "expected mismatch message: $OUT_BAD"
[ -z "$(ls -A "$TMP/out_bad")" ] || fail "files were written despite checksum mismatch!"
ok "corrupted archive aborted before writing any output"

echo "=== 6. Multi-volume (-v) creation & verification ==="
"$ARC" a -q -v80k --sha256 "$TMP/mv.arc" -dp"$TMP" payload >/dev/null
[ -f "$TMP/mv.arc.001" ] && [ -f "$TMP/mv.arc.002" ] && [ -f "$TMP/mv.arc.sha256" ] || fail "mv outputs missing"
(cd "$TMP" && sha256sum -c mv.arc.sha256 >/dev/null) || fail "sha256sum -c failed on multi-volume"
"$UNARC" t --verify-checksum "$TMP/mv.arc" >/dev/null || fail "verify-checksum on mv.arc failed"
"$UNARC" x -o+ -dp"$TMP/out_mv" --verify-checksum "$TMP/mv.arc.001" >/dev/null || fail "verify-checksum on mv.arc.001 failed"
cmp -s "$TMP/payload/alpha.txt" "$TMP/out_mv/payload/alpha.txt" || fail "mv extract mismatch"
ok "multi-volume (-v) checksums via .arc and .arc.001"

echo "=== 7. Update (u), Delete (d), and SFX (s) update checksums ==="
cp "$TMP/both.arc" "$TMP/upd.arc"
echo "extra" > "$TMP/payload/added.txt"
"$ARC" u -q --sha256 "$TMP/upd.arc" -dp"$TMP" payload >/dev/null
(cd "$TMP" && sed -n 's/both\.arc/upd.arc/p' /dev/null >/dev/null; sha256sum -c upd.arc.sha256 >/dev/null) || fail "updated archive checksum invalid"
"$ARC" d -q --sha256 "$TMP/upd.arc" "*added.txt" >/dev/null
"$UNARC" t --verify-sha256 "$TMP/upd.arc" >/dev/null || fail "deleted archive checksum invalid"
"$ARC" s -q --sha256 "$TMP/upd.arc" "$TMP/upd.run" >/dev/null
[ -f "$TMP/upd.run.sha256" ] || fail "sfx sidecar missing"
(cd "$TMP" && sha256sum -c upd.run.sha256 >/dev/null) || fail "sfx sha256sum failed"
ok "u/d/s sidecar regeneration"

echo "=== 8. arc.ini [Default options] unarc = --verify-checksum + CLI override ==="
cat > "$TMP/test_arc.ini" <<'EOF'
[Default options]
unarc = --verify-checksum
EOF
set +e
"$UNARC" t -cfg"$TMP/test_arc.ini" "$TMP/plain.arc" >/dev/null 2>&1
RC_INI_MISS=$?
set -e
[ "$RC_INI_MISS" -ne 0 ] || fail "arc.ini unarc=--verify-checksum should require sidecar"
"$UNARC" t -cfg"$TMP/test_arc.ini" --verify-checksum- "$TMP/plain.arc" >/dev/null || fail "--verify-checksum- override failed"
"$UNARC" t -cfg"$TMP/test_arc.ini" "$TMP/both.arc" >/dev/null || fail "arc.ini verify on good archive failed"
ok "arc.ini default enforcement + --verify-checksum- CLI override"

echo "=== 9. libunarc.so API sidecar verification (OK=0, corrupt=-7, missing=-6) ==="
cat > "$TMP/csum_host.c" <<'EOF'
#include <stdio.h>
#include <string.h>
#include "unarc.h"

static int UNARC_CALL cb(const char *what, int64_t p1, int64_t p2, char *s, size_t cap, void *ud) {
  (void)what; (void)p1; (void)p2; (void)s; (void)cap; (void)ud;
  return 0;
}

int main(int argc, char **argv) {
  const char *a_ok[]   = {"t", "--verify-checksum", "--", argv[1]};
  const char *a_bad[]  = {"x", "-o+", argv[4], "--verify-checksum", "--", argv[2]};
  const char *a_miss[] = {"t", "--verify-checksum", "--", argv[3]};
  int r1 = unarc_run(4, a_ok, cb, NULL);
  int r2 = unarc_run(6, a_bad, cb, NULL);
  int r3 = unarc_run(4, a_miss, cb, NULL);
  printf("rc=%d,%d,%d\n", r1, r2, r3);
  if (r1 != UNARC_OK) return 1;
  if (r2 != UNARC_ERR_BAD_COMPRESSED_DATA) return 2;
  if (r3 != UNARC_ERR_READ) return 3;
  return 0;
}
EOF
gcc -O2 -Wall -Wextra -I"$INC" "$TMP/csum_host.c" "$LIBSO" -Wl,-rpath,"$(dirname "$LIBSO")" -o "$TMP/csum_host"
mkdir -p "$TMP/out_lib_bad"
"$TMP/csum_host" "$TMP/both.arc" "$TMP/bad.arc" "$TMP/plain.arc" "-dp$TMP/out_lib_bad" >/dev/null
[ -z "$(ls -A "$TMP/out_lib_bad")" ] || fail "libunarc wrote file despite checksum mismatch!"
ok "libunarc.so return codes (0 / -7 / -6) and pre-extract abort"

echo "=== 10. Conflicting duplicate checksum entries are rejected ==="
cp "$TMP/plain.arc" "$TMP/dup.arc"
sha_real=$(sha256sum "$TMP/dup.arc" | awk '{print $1}')
cat > "$TMP/dup.arc.sha256" <<EOF
0000000000000000000000000000000000000000000000000000000000000000  dup.arc
$sha_real  dup.arc
EOF
if "$UNARC" t -q --verify-sha256 "$TMP/dup.arc" >/dev/null 2>&1; then
  fail "conflicting duplicate SHA-256 entries should be rejected"
fi
md5_real=$(md5sum "$TMP/dup.arc" | awk '{print $1}')
cat > "$TMP/dup.arc.md5" <<EOF
00000000000000000000000000000000  dup.arc
$md5_real  dup.arc
EOF
if "$UNARC" t -q --verify-md5 "$TMP/dup.arc" >/dev/null 2>&1; then
  fail "conflicting duplicate MD5 entries should be rejected"
fi
ok "Conflicting duplicate SHA-256 and MD5 entries rejected"

if command -v wine >/dev/null 2>&1 && [ -f "$ROOT/build/win64/arc.exe" ] && [ -f "$ROOT/build/win64/unarc.exe" ]; then
  echo "=== 11. Win64 UTF-8 multi-volume checksum sidecar under Wine ==="
  mkdir -p "$TMP/utf8_win" "$TMP/utf8_win_out"
  (
    cd "$TMP/utf8_win" && \
    WINEDEBUG=-all wine "$ROOT/build/win64/arc.exe" a -q -ep -m0 -v64k --sha256 \
      "tést_archivë.arc" "$(winepath -w "$TMP/payload/binary.bin")" >/dev/null
  )
  [ -f "$TMP/utf8_win/tést_archivë.arc.001" ] || fail "Win64 UTF-8 volume .001 missing"
  [ -f "$TMP/utf8_win/tést_archivë.arc.sha256" ] || fail "Win64 UTF-8 .sha256 sidecar missing"
  (
    cd "$TMP/utf8_win" && \
    WINEDEBUG=-all wine "$ROOT/build/win64/unarc.exe" t -q --verify-sha256 "tést_archivë.arc" >/dev/null && \
    WINEDEBUG=-all wine "$ROOT/build/win64/unarc.exe" x -q -y --verify-sha256 \
      "-dp$(winepath -w "$TMP/utf8_win_out")" "tést_archivë.arc" >/dev/null
  )
  cmp -s "$TMP/payload/binary.bin" "$TMP/utf8_win_out/binary.bin"
  ok "Win64 UTF-8 multi-volume --sha256 + --verify-sha256 under Wine"
fi

echo "ALL CHECKSUM TESTS PASSED ($PASS/$PASS)"

