#!/usr/bin/env bash
# Permanent regression suite for bugs fixed in CORE4 / CORE5 / CLS-FINAL.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
ARC="${ARC_BIN:-$ROOT_DIR/build/linux/arc}"
UNARC="${UNARC_BIN:-$ROOT_DIR/build/linux/unarc}"
TMP="$(mktemp -d /tmp/freearc_core_reg_XXXXXX)"
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0

ok()   { echo "  [PASS] $1"; PASS=$((PASS+1)); }
fail() { echo "  [FAIL] $1"; FAIL=$((FAIL+1)); }
check_case() {
  local name="$1"; shift
  if "$@"; then ok "$name"; else fail "$name"; fi
}

printf 'hello world\n' > "$TMP/f.txt"
printf 'alpha repeated repeated repeated\n' > "$TMP/a.txt"
printf 'bravo repeated repeated repeated\n' > "$TMP/b.txt"
printf 'charlie repeated repeated repeated\n' > "$TMP/c.txt"
head -c 300000 /dev/urandom > "$TMP/rnd.bin"
python3 - "$TMP" <<'PY'
import os, struct, sys
t = sys.argv[1]
open(os.path.join(t, 'rep.txt'), 'wb').write(b'FreeArc-c regression text! ' * 12000)
# Malformed WAV with 32-bit wraparound SubchunkSize (P1-05)
h = (b'RIFF' + struct.pack('<I', 332) + b'WAVE' + b'fmt ' +
     struct.pack('<IHHIIHH', 16, 1, 1, 44100, 88200, 2, 16) +
     b'JUNK' + struct.pack('<I', 0xFFFFFFF8) +
     b'data' + struct.pack('<I', 4) + b'\0' * 4)
open(os.path.join(t, 'wavbad.bin'), 'wb').write(h)
open(os.path.join(t, 'glza_AZ.bin'), 'wb').write(b'AAAAA')
PY

# 1. P0-01: -m9 / -mx / -max work
"$ARC" a -cfg- -mt1 -m9 -y "$TMP/m9.arc" "$TMP/f.txt" >/dev/null 2>&1 && "$UNARC" t "$TMP/m9.arc" >/dev/null 2>&1 && ok "P0-01 -m9 round-trip" || fail "P0-01 -m9"
"$ARC" a -cfg- -mt1 -mx -y "$TMP/mx.arc" "$TMP/f.txt" >/dev/null 2>&1 && "$UNARC" t "$TMP/mx.arc" >/dev/null 2>&1 && ok "P0-01 -mx round-trip" || fail "P0-01 -mx"
"$ARC" a -cfg- -max -ep -y "$TMP/max.arc" "$TMP/rnd.bin" >/dev/null 2>&1 && "$UNARC" t "$TMP/max.arc" >/dev/null 2>&1 && ok "P0-01 -max round-trip" || fail "P0-01 -max"

# 2. P0-02: -hp preserved on modify with -p / -op, and arc k keeps -hp readable
"$ARC" a -cfg- -m0 -hp secret -y "$TMP/hp.arc" "$TMP/f.txt" >/dev/null 2>&1
"$ARC" c -cfg- "$TMP/hp.arc" -p secret -z "note" >/dev/null 2>&1
! "$ARC" lt -cfg- "$TMP/hp.arc" >/dev/null 2>&1 && "$ARC" lt -cfg- -p secret "$TMP/hp.arc" >/dev/null 2>&1 && \
  "$ARC" k -cfg- "$TMP/hp.arc" -p secret >/dev/null 2>&1 && \
  "$ARC" lt -cfg- -p secret "$TMP/hp.arc" >/dev/null 2>&1 && \
  ok "P0-02 -hp preserved on c -p and k -p" || fail "P0-02 -hp preserved on c -p and k -p"

# 3. CORE4-P1-04: -m / and -m // rejected cleanly (not SIGSEGV)
set +e
"$ARC" a -cfg- -y "$TMP/sl1.arc" "$TMP/f.txt" -m / >/dev/null 2>&1; r1=$?
"$ARC" a -cfg- -y "$TMP/sl2.arc" "$TMP/f.txt" -m // >/dev/null 2>&1; r2=$?
set -e
[ "$r1" -eq 2 ] && [ "$r2" -eq 2 ] && ok "CORE4-P1-04 -m / and // rejected (rc=2)" || fail "CORE4-P1-04 r1=$r1 r2=$r2"

# 4. CORE4-P2-19 & CORE5-P1-01/P1-02 & fuzz: parameter crashes/hangs rejected cleanly
set +e
timeout 3 "$ARC" a -cfg- -ep -y -m'tor:u0' "$TMP/tu0.arc" "$TMP/f.txt" >/dev/null 2>&1; rt0=$?
"$ARC" a -cfg- -y "$TMP/lmc.arc" "$TMP/rnd.bin" -m'lzma:mc50000' >/dev/null 2>&1; rmc=$?
"$ARC" a -cfg- -y "$TMP/lmc2.arc" "$TMP/rnd.bin" -m'lzma:mc50000' -nobitexact >/dev/null 2>&1; rmc2=$?
"$ARC" a -cfg- -y "$TMP/th1.arc" "$TMP/rnd.bin" -m'tor:7:l256:h1kb' >/dev/null 2>&1; rt1=$?
"$ARC" a -cfg- -y "$TMP/th2.arc" "$TMP/rnd.bin" -m'tor:7:l256:h2kb' >/dev/null 2>&1; rt2=$?
"$ARC" a -cfg- -y "$TMP/lz0.arc" "$TMP/f.txt" -m'lzma:0' >/dev/null 2>&1; rlz0=$?
"$ARC" a -cfg- -y "$TMP/lzf.arc" "$TMP/f.txt" -m'lzma:fb1' >/dev/null 2>&1; rlzf=$?
timeout 3 "$ARC" a -cfg- -y "$TMP/rb0.arc" "$TMP/f.txt" -m'rep:b0' >/dev/null 2>&1; rrb0=$?
"$ARC" a -cfg- -y "$TMP/4l0.arc" "$TMP/f.txt" -m'4x4:lzma:0' >/dev/null 2>&1; r4l0=$?
timeout 3 "$ARC" a -cfg- -y "$TMP/4b0.arc" "$TMP/rnd.bin" -m'4x4:b0:lzma:1m' >/dev/null 2>&1; r4b0=$?
set -e
[ "$rt0" -eq 2 ] && [ "$rmc" -eq 2 ] && [ "$rmc2" -eq 2 ] && [ "$rt1" -eq 2 ] && [ "$rt2" -lt 128 ] && \
  [ "$rlz0" -eq 2 ] && [ "$rlzf" -eq 2 ] && [ "$rrb0" -eq 2 ] && [ "$r4l0" -eq 2 ] && [ "$r4b0" -eq 2 ] && \
  ok "Param bounds (tor:u0, lzma:mc50000/0/fb1, tor:h1kb/h2kb, rep:b0, 4x4:b0)" || \
  fail "Param bounds rt0=$rt0 rmc=$rmc rmc2=$rmc2 rt1=$rt1 rt2=$rt2 rlz0=$rlz0 rlzf=$rlzf rrb0=$rrb0 r4l0=$r4l0 r4b0=$r4b0"

# 5. CORE4-P1-06: GRZip matrix
grz_ok=1
for p in 'grzip:8k' 'grzip:16k' 'grzip:32k:h16' 'grzip:512k:h24'; do
  "$ARC" a -cfg- -y "$TMP/g.arc" "$TMP/rep.txt" -m "$p" >/dev/null 2>&1 && "$UNARC" t "$TMP/g.arc" >/dev/null 2>&1 || grz_ok=0
done
set +e; "$ARC" a -cfg- -y "$TMP/gl.arc" "$TMP/rep.txt" -m'grzip:8m:l32767' >/dev/null 2>&1; rgl=$?; set -e
[ "$grz_ok" -eq 1 ] && [ "$rgl" -eq 2 ] && ok "CORE4-P1-06 GRZip param matrix" || fail "CORE4-P1-06 grz_ok=$grz_ok rgl=$rgl"

# 6. CORE4-P2-24: mm:1000*100 rejected; P1-05: malformed WAV does not hang
set +e
"$ARC" a -cfg- -y "$TMP/mm.arc" "$TMP/f.txt" -m'mm:1000*100' >/dev/null 2>&1; rmm=$?
timeout 3 "$ARC" a -cfg- -mmm -y "$TMP/w1.arc" "$TMP/wavbad.bin" >/dev/null 2>&1; rw1=$?
timeout 3 "$ARC" a -cfg- -mtta -y "$TMP/w2.arc" "$TMP/wavbad.bin" >/dev/null 2>&1; rw2=$?
set -e
[ "$rmm" -eq 2 ] && [ "$rw1" -eq 0 ] && [ "$rw2" -eq 0 ] && ok "MM/TTA bounds + malformed WAV (<3s)" || fail "MM/TTA rmm=$rmm rw1=$rw1 rw2=$rw2"

# 7. CORE4-P2-02: -p "" rejected, -p- accepted
set +e
"$ARC" a -cfg- -y -p "" "$TMP/pe.arc" "$TMP/f.txt" >/dev/null 2>&1; rpe=$?
"$ARC" a -cfg- -y -p- "$TMP/pd.arc" "$TMP/f.txt" >/dev/null 2>&1; rpd=$?
set -e
[ "$rpe" -eq 2 ] && [ "$rpd" -eq 0 ] && ok "CORE4-P2-02 -p '' rejected / -p- accepted" || fail "CORE4-P2-02 rpe=$rpe rpd=$rpd"

# 8. CORE4-P2-09 & CORE5-P1-06: -mclzma- -> storing; ch -mc-ppmd keeps method
"$ARC" a -cfg- -ep -y -m lzma:1m -mclzma- "$TMP/mclz.arc" "$TMP/rep.txt" >/dev/null 2>&1
"$ARC" a -cfg- -ep -y -m storing "$TMP/st0.arc" "$TMP/rep.txt" >/dev/null 2>&1
cmp -s "$TMP/mclz.arc" "$TMP/st0.arc" && ok "CORE4-P2-09 -m lzma:1m -mclzma- == storing" || fail "CORE4-P2-09"
"$ARC" a -cfg- -m3 -y "$TMP/m3.arc" "$TMP/rnd.bin" >/dev/null 2>&1
"$ARC" ch -cfg- "$TMP/m3.arc" -mc-ppmd >/dev/null 2>&1
"$ARC" lt -cfg- "$TMP/m3.arc" | grep -q 'tor:' && ok "CORE5-P1-06 ch -mc-ppmd keeps method" || fail "CORE5-P1-06"

# 9. CORE5-P2-07 / P3-01: -nobitexact -s0 / -s2 / -sCAB
"$ARC" a -cfg- -m3 -nobitexact -s0 -y "$TMP/s0.arc" "$TMP/a.txt" "$TMP/b.txt" "$TMP/c.txt" >/dev/null 2>&1
"$ARC" a -cfg- -m3 -nobitexact -s2 -y "$TMP/s2.arc" "$TMP/a.txt" "$TMP/b.txt" "$TMP/c.txt" >/dev/null 2>&1
"$ARC" a -cfg- -m3 -sCAB -y "$TMP/scab.arc" "$TMP/a.txt" "$TMP/b.txt" >/dev/null 2>&1
b0=$("$ARC" lt -cfg- "$TMP/s0.arc" | grep -cE '^ +[0-9]+ +[0-9]+ +[0-9]+ +[0-9]+ +[0-9]+\.[0-9]+%')
b2=$("$ARC" lt -cfg- "$TMP/s2.arc" | grep -cE '^ +[0-9]+ +[0-9]+ +[0-9]+ +[0-9]+ +[0-9]+\.[0-9]+%')
bc=$("$ARC" lt -cfg- "$TMP/scab.arc" | grep -cE '^ +[0-9]+ +[0-9]+ +[0-9]+ +[0-9]+ +[0-9]+\.[0-9]+%')
[ "$b0" -eq 3 ] && [ "$b2" -eq 2 ] && [ "$bc" -eq 1 ] && ok "CORE5-P2-07/P3-01 solid layouts (s0=3, s2=2, sCAB=1)" || fail "Solid b0=$b0 b2=$b2 bc=$bc"

# 10. CORE5-P2-10: options before cmd & option value starting with '-'
"$ARC" -p secret t "$TMP/s0.arc" >/dev/null 2>&1 && \
  "$ARC" a -cfg- -y "$TMP/ph.arc" "$TMP/f.txt" -p -h >/dev/null 2>&1 && \
  test -f "$TMP/ph.arc" && ok "CORE5-P2-10 argv pre-scans skip option values" || fail "CORE5-P2-10"

# 11. CORE4-P2-06 & -r .
mkdir -p "$TMP/ptest/sub"
echo top > "$TMP/ptest/top.txt"
(cd "$TMP/ptest/sub" && "$ARC" a -cfg- -y ../dd.arc ../top.txt >/dev/null 2>&1 && [ "$("$ARC" lb ../dd.arc)" = "top.txt" ]) && \
  "$ARC" a -cfg- -y "$TMP/dot.arc" "-dp$TMP/ptest" -r . >/dev/null 2>&1 && \
  ok "CORE4-P2-06 relative .. input and -r ." || fail "CORE4-P2-06 / -r ."

# 12. CORE4-P1-07: cls-storing.so does not shadow built-in storing
mkdir -p "$TMP/cls_shad"
if [ -f "$ROOT_DIR/cls/build/linux/cls-zlib.so" ]; then
  cp "$ROOT_DIR/cls/build/linux/cls-zlib.so" "$TMP/cls_shad/cls-storing.so"
  "$ARC" a -cfg- -y --cls-dir="$TMP/cls_shad" -m storing "$TMP/sh.arc" "$TMP/f.txt" >/dev/null 2>&1 && \
    "$UNARC" t "$TMP/sh.arc" >/dev/null 2>&1 && ok "CORE4-P1-07 cls-storing.so ignored" || fail "CORE4-P1-07"
fi

# 13. CORE5-P1-03: patched footer lzma:3072m rejected by -ld 8m
"$ARC" a -cfg- -m0 -dm lzma -y "$TMP/d.arc" "$TMP/f.txt" >/dev/null 2>&1
python3 - "$TMP/d.arc" "$TMP/bigfooter.arc" <<'PY'
import sys, struct, zlib
b = open(sys.argv[1], 'rb').read()
i = b.rfind(b'ArC\x01')
if i != -1:
    nb = b[i:-4].replace(b'lzma:8mb:normal:32', b'lzma:3072m:normal:32')
    open(sys.argv[2], 'wb').write(b[:i] + nb + struct.pack('<I', zlib.crc32(nb) & 0xffffffff))
PY
if [ -f "$TMP/bigfooter.arc" ]; then
  out="$("$UNARC" -ld 8m lt "$TMP/bigfooter.arc" 2>&1 || true)"
  echo "$out" | grep -q 'exceeding -ld limit of 8 MB' && ok "CORE5-P1-03 footer -ld 8m enforced" || fail "CORE5-P1-03: $out"
fi

# 14. CLS-P0-01 (bzip3 OOM), CLS-P1-01 (glza 'AAAAA'), CLS-P1-03 (lzma2 0x27)
if [ -f "$ROOT_DIR/cls/build/linux/cls-bzip3.so" ] && [ -f "$ROOT_DIR/cls/build/linux/cls-lzma2.so" ]; then
  python3 - "$ROOT_DIR" <<'PY'
import ctypes, os, resource, struct, subprocess, sys
root = sys.argv[1]
def run_sub(code):
    p = subprocess.run([sys.executable, '-c', code], capture_output=True, text=True)
    return p.returncode, p.stdout.strip(), p.stderr.strip()

# bzip3 forged 26-byte header under 900 MB RLIMIT_AS -> must return -3/-8, never SIGSEGV (-11)
rc, out, err = run_sub(f"""
import ctypes, resource, struct
resource.setrlimit(resource.RLIMIT_AS, (900*1024*1024, 900*1024*1024))
lib = ctypes.CDLL('{root}/cls/build/linux/cls-bzip3.so')
data = b'BZ3v1' + struct.pack('<III', 511*1024*1024, 9, 1) + b'012345678'
pos = [0]
CB = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_int)
def cb(inst, op, ptr, n):
    if op == 100: return 0  # INIT
    if op in (4096, 5120):  # CLS_FULL_READ / CLS_PARTIAL_READ
        rem = len(data) - pos[0]
        take = min(rem, n)
        if take > 0: ctypes.memmove(ptr, data[pos[0]:pos[0]+take], take)
        pos[0] += take
        return take
    if op in (6144, 7168): return n  # CLS_FULL_WRITE / CLS_PARTIAL_WRITE
    return -2
c = CB(cb)
print(lib.ClsMain(4, c, None))  # CLS_DECOMPRESS
""")
assert rc == 0 and out in ('-3', '-8'), f'bzip3: rc={rc} out={out} err={err}'

# lzma2 1-byte 0x27 -> must return -8 (not 3 GiB alloc)
rc, out, err = run_sub(f"""
import ctypes
lib = ctypes.CDLL('{root}/cls/build/linux/cls-lzma2.so')
data = b'\\x27'
pos = [0]
CB = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_int)
def cb(inst, op, ptr, n):
    if op in (4096, 5120):
        rem = len(data) - pos[0]
        take = min(rem, n)
        if take > 0: ctypes.memmove(ptr, data[pos[0]:pos[0]+take], take)
        pos[0] += take
        return take
    if op in (6144, 7168): return n
    return -2
c = CB(cb)
print(lib.ClsMain(4, c, None))
""")
assert rc == 0 and out == '-8', f'lzma2: rc={rc} out={out} err={err}'
PY
  ok "CLS-P0-01 bzip3 OOM (no SIGSEGV) + CLS-P1-03 lzma2 0x27 rejected (-8)"
fi

if [ -f "$ROOT_DIR/cls/build/linux/cls-glza.so" ]; then
  "$ARC" a -cfg- -y --cls-dir="$ROOT_DIR/cls/build/linux" -m glza "$TMP/glz.arc" "$TMP/glza_AZ.bin" >/dev/null 2>&1 && \
    "$UNARC" t --cls-dir="$ROOT_DIR/cls/build/linux" "$TMP/glz.arc" >/dev/null 2>&1 && ok "CLS-P1-01 glza 'AAAAA' round-trip" || fail "CLS-P1-01 glza"
fi

echo "=== Core Regressions Summary: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
