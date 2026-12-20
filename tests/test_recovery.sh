#!/usr/bin/env bash
# Comprehensive Reed-Solomon recovery record (-rr, r, rr) test suite.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ARC="$ROOT/build/linux/arc"
UNARC="$ROOT/build/linux/unarc"
ARC_WIN="$ROOT/build/win64/arc.exe"
UNARC_WIN="$ROOT/build/win64/unarc.exe"

TMP="$(mktemp -d /tmp/fa_rr_test.XXXXXX)"
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0
ok()   { PASS=$((PASS + 1)); echo "  [PASS] $1"; }
fail() { FAIL=$((FAIL + 1)); echo "  [FAIL] $1"; exit 1; }

# Prepare test payload (~600 KB mixed compressible + pseudo-random)
mkdir -p "$TMP/src/sub"
python3 - "$TMP/src" <<'EOF'
import os, sys, hashlib
d = sys.argv[1]
# Text file (~150 KB)
with open(os.path.join(d, "readme.txt"), "wb") as f:
    for i in range(3000):
        f.write(f"FreeArc-c Reed-Solomon recovery test line {i:05d} lorem ipsum dolor sit amet\n".encode())
# Binary pseudo-random (~350 KB)
buf = bytearray()
h = b"seed-freearc-rr"
while len(buf) < 360000:
    h = hashlib.sha256(h).digest()
    buf.extend(h)
with open(os.path.join(d, "sub", "data.bin"), "wb") as f:
    f.write(buf[:360000])
# Small file
with open(os.path.join(d, "small.txt"), "wb") as f:
    f.write(b"hello small world\n")
EOF

corrupt_bytes() {
    python3 - "$1" "$2" "$3" <<'EOF'
import sys
path, off, length = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
with open(path, "r+b") as f:
    f.seek(0, 2)
    sz = f.tell()
    if off < 0:
        off = max(0, sz + off)
    f.seek(off)
    data = bytearray(f.read(length))
    for i in range(len(data)):
        data[i] ^= 0xA5
    f.seek(off)
    f.write(data)
EOF
}

echo "=== Reed-Solomon Recovery Record Tests ==="

# 1. Create archive with -rr5%;4k and verify unarc compatibility + intact check
"$ARC" a -m4 -rr5%\;4k "$TMP/t1.arc" "$TMP/src" >/dev/null
"$UNARC" t "$TMP/t1.arc" >/dev/null || fail "unarc t failed on -rr archive"
cp "$TMP/t1.arc" "$TMP/t1.orig.arc"
"$ARC" r "$TMP/t1.arc" >/dev/null || fail "arc r failed on intact archive"
[ ! -e "$TMP/fixed.t1.arc" ] || fail "arc r should not write fixed.* for intact archive"
ok "1. Create -rr5%;4k, unarc t passes, intact arc r no-op"

# 2. Scattered damage across data sectors
cp "$TMP/t1.orig.arc" "$TMP/t2.arc"
corrupt_bytes "$TMP/t2.arc" 100 64
corrupt_bytes "$TMP/t2.arc" 40000 128
corrupt_bytes "$TMP/t2.arc" 120000 500
corrupt_bytes "$TMP/t2.arc" 250000 200
if "$UNARC" t "$TMP/t2.arc" >/dev/null 2>&1; then
    fail "corrupted t2.arc unexpectedly passed unarc t"
fi
"$ARC" r "$TMP/t2.arc" >/dev/null || fail "arc r failed on scattered damage"
cmp -s "$TMP/t1.orig.arc" "$TMP/fixed.t2.arc" || fail "repaired t2.arc not byte-identical"
"$UNARC" t "$TMP/fixed.t2.arc" >/dev/null || fail "unarc t failed on repaired t2.arc"
ok "2. Scattered data corruption repaired byte-identically"

# 3. Contiguous burst damage (12 KB contiguous wipe inside payload)
cp "$TMP/t1.orig.arc" "$TMP/t3.arc"
corrupt_bytes "$TMP/t3.arc" 60000 12288
"$ARC" r "$TMP/t3.arc" >/dev/null || fail "arc r failed on 12 KB contiguous burst"
cmp -s "$TMP/t1.orig.arc" "$TMP/fixed.t3.arc" || fail "repaired t3.arc not byte-identical"
ok "3. Contiguous 12 KB burst corruption repaired byte-identically"

# 4. Complete FOOTER_BLOCK wipe at EOF (last 300 bytes corrupted)
cp "$TMP/t1.orig.arc" "$TMP/t4.arc"
corrupt_bytes "$TMP/t4.arc" -300 300
if "$UNARC" t "$TMP/t4.arc" >/dev/null 2>&1; then
    fail "wiped footer unexpectedly passed unarc t"
fi
"$ARC" r "$TMP/t4.arc" >/dev/null || fail "arc r failed with wiped FOOTER_BLOCK"
cmp -s "$TMP/t1.orig.arc" "$TMP/fixed.t4.arc" || fail "repaired t4.arc not byte-identical"
"$UNARC" t "$TMP/fixed.t4.arc" >/dev/null || fail "unarc t failed on repaired footer"
ok "4. Completely wiped FOOTER_BLOCK repaired byte-identically"

# 5. Truncated archive (last 180 bytes chopped off including FOOTER_BLOCK)
cp "$TMP/t1.orig.arc" "$TMP/t5.arc"
python3 - "$TMP/t5.arc" <<'EOF'
import os, sys
sz = os.path.getsize(sys.argv[1])
os.truncate(sys.argv[1], sz - 180)
EOF
"$ARC" r "$TMP/t5.arc" "$TMP/t5_out.arc" >/dev/null || fail "arc r failed on truncated archive"
cmp -s "$TMP/t1.orig.arc" "$TMP/t5_out.arc" || fail "repaired truncated archive not byte-identical"
ok "5. Truncated archive (missing FOOTER_BLOCK) restored byte-identically with custom output path"

# 6. Damaged RECOVERY_BLOCK itself (trailing RecDesc B + StripeTable B + parity bytes + LOCAL_BLOCK_DESCRIPTOR)
cp "$TMP/t1.orig.arc" "$TMP/t6.arc"
python3 - "$TMP/t6.arc" <<'EOF'
import sys
with open(sys.argv[1], "r+b") as f:
    data = bytearray(f.read())
# Find both FArr descriptors
p1 = data.find(b"FArr")
p2 = data.rfind(b"FArr")
assert p1 > 0 and p2 > p1, (p1, p2)
# Corrupt trailing RecDesc B, its preceding StripeTable B, its following LOCAL_BLOCK_DESCRIPTOR,
# and 100 bytes inside the parity area
for off in (p2, p2 - 12, p2 + 64, p1 + 500):
    for i in range(16):
        if off + i < len(data):
            data[off + i] ^= 0xFF
with open(sys.argv[1], "wb") as f:
    f.write(data)
EOF
"$ARC" r "$TMP/t6.arc" >/dev/null || fail "arc r failed when recovery record itself was damaged"
cmp -s "$TMP/t1.orig.arc" "$TMP/fixed.t6.arc" || fail "repaired t6.arc not byte-identical"
ok "6. Damaged RECOVERY_BLOCK (RecDesc B, StripeTable B, parity, local descr) repaired byte-identically"

# 7. Header-encrypted archive (-hp + -ae aes-256-gcm) repaired WITHOUT password
"$ARC" a -m2 -hpSecretPass123 -ae aes-256-gcm -rr5%\;4k "$TMP/t7.arc" "$TMP/src" >/dev/null
cp "$TMP/t7.arc" "$TMP/t7.orig.arc"
corrupt_bytes "$TMP/t7.arc" 50000 4096
corrupt_bytes "$TMP/t7.arc" -250 250
"$ARC" r "$TMP/t7.arc" >/dev/null || fail "arc r failed on encrypted -hp archive"
cmp -s "$TMP/t7.orig.arc" "$TMP/fixed.t7.arc" || fail "repaired encrypted archive not byte-identical"
"$UNARC" t -pSecretPass123 "$TMP/fixed.t7.arc" >/dev/null || fail "unarc t failed on repaired encrypted archive"
ok "7. Header-encrypted (-hp aes-256-gcm) archive repaired byte-identically without password"

# 8. Standalone `arc rr` command: add, replace, and remove recovery record without recompression
"$ARC" a -m4 "$TMP/t8.arc" "$TMP/src" >/dev/null
SZ_NORR=$(stat -c%s "$TMP/t8.arc")
"$ARC" rr5%\;4k "$TMP/t8.arc" >/dev/null || fail "arc rr5% failed"
SZ_RR5=$(stat -c%s "$TMP/t8.arc")
[ "$SZ_RR5" -gt "$SZ_NORR" ] || fail "arc rr5% did not grow archive"
cp "$TMP/t8.arc" "$TMP/t8.rr5.arc"
corrupt_bytes "$TMP/t8.arc" 80000 4096
"$ARC" r "$TMP/t8.arc" >/dev/null || fail "arc r failed after arc rr"
cmp -s "$TMP/t8.rr5.arc" "$TMP/fixed.t8.arc" || fail "arc r after arc rr not byte-identical"
# Replace with rr10%
cp "$TMP/t8.rr5.arc" "$TMP/t8.arc"
"$ARC" rr10%\;4k "$TMP/t8.arc" >/dev/null || fail "arc rr10% replace failed"
SZ_RR10=$(stat -c%s "$TMP/t8.arc")
[ "$SZ_RR10" -gt "$SZ_RR5" ] || fail "arc rr10% did not replace rr5%"
"$UNARC" t "$TMP/t8.arc" >/dev/null || fail "unarc t failed after arc rr10%"
# Remove with rr -rr-
"$ARC" rr -rr- "$TMP/t8.arc" >/dev/null || fail "arc rr -rr- failed"
SZ_RM=$(stat -c%s "$TMP/t8.arc")
[ "$SZ_RM" -lt "$SZ_RR5" ] || fail "arc rr -rr- did not remove recovery record"
"$UNARC" t "$TMP/t8.arc" >/dev/null || fail "unarc t failed after removing recovery record"
if "$ARC" r "$TMP/t8.arc" >/dev/null 2>&1; then
    fail "arc r should fail after recovery record removed"
fi
ok "8. arc rr add / replace / remove works without recompression"

# 9. Update preservation (arc u preserves -rr automatically; -rr- disables)
cp "$TMP/t1.orig.arc" "$TMP/t9.arc"
echo "extra file" > "$TMP/src/extra.txt"
"$ARC" u -m4 "$TMP/t9.arc" "$TMP/src" >/dev/null || fail "arc u failed"
cp "$TMP/t9.arc" "$TMP/t9.orig.arc"
corrupt_bytes "$TMP/t9.arc" 20000 2048
"$ARC" r "$TMP/t9.arc" >/dev/null || fail "arc r failed after arc u (rr not preserved)"
cmp -s "$TMP/t9.orig.arc" "$TMP/fixed.t9.arc" || fail "repaired t9.arc not byte-identical"
rm -f "$TMP/src/extra.txt"
ok "9. arc u automatically preserves -rr recovery record"

# 10. Multi-volume archive (-v200k -rr5%;4k)
"$ARC" a -m0 -v200k -rr5%\;4k "$TMP/t10.arc" "$TMP/src" >/dev/null
[ -f "$TMP/t10.arc.001" ] && [ -f "$TMP/t10.arc.002" ] || fail "multi-volume not created"
cp "$TMP/t10.arc.001" "$TMP/t10.orig.001"
cp "$TMP/t10.arc.002" "$TMP/t10.orig.002"
corrupt_bytes "$TMP/t10.arc.001" 10000 2048
corrupt_bytes "$TMP/t10.arc.002" 10000 2048
"$ARC" r "$TMP/t10.arc" >/dev/null || fail "arc r failed on multi-volume archive"
cmp -s "$TMP/t10.orig.001" "$TMP/fixed.t10.arc.001" || fail "repaired vol 001 mismatch"
cmp -s "$TMP/t10.orig.002" "$TMP/fixed.t10.arc.002" || fail "repaired vol 002 mismatch"
"$UNARC" t "$TMP/fixed.t10.arc" >/dev/null || fail "unarc t failed on repaired multi-volume"
ok "10. Multi-volume (-v200k -rr5%) corruption across volumes repaired byte-identically"

# 11. SFX archive (-sfx=mini -rr5%;4k)
if [ -x "$ROOT/build/linux/arc-mini.sfx" ]; then
    "$ARC" a -m2 -sfx=mini -rr5%\;4k "$TMP/t11.sfx" "$TMP/src" >/dev/null
    cp "$TMP/t11.sfx" "$TMP/t11.orig.sfx"
    corrupt_bytes "$TMP/t11.sfx" 4096 2048
    corrupt_bytes "$TMP/t11.sfx" -200 200
    "$ARC" r "$TMP/t11.sfx" >/dev/null || fail "arc r failed on SFX archive"
    cmp -s "$TMP/t11.orig.sfx" "$TMP/fixed.t11.sfx" || fail "repaired SFX not byte-identical"
    "$UNARC" t "$TMP/fixed.t11.sfx" >/dev/null || fail "unarc t failed on repaired SFX"
    ok "11. SFX (-sfx=mini -rr5%) stub + footer corruption repaired byte-identically"
fi

# 12. Checks-only (-rr0*4k) & unrecoverable damage handling
"$ARC" a -m4 -rr0\*4k "$TMP/t12.arc" "$TMP/src" >/dev/null
"$ARC" r "$TMP/t12.arc" >/dev/null || fail "intact checks-only arc r failed"
corrupt_bytes "$TMP/t12.arc" 5000 100
if "$ARC" r "$TMP/t12.arc" >/dev/null 2>&1; then
    fail "checks-only corrupted archive should exit non-zero"
fi
[ ! -e "$TMP/fixed.t12.arc" ] || fail "unrecoverable checks-only left fixed file behind"

# Unrecoverable (> parity) damage on t1
cp "$TMP/t1.orig.arc" "$TMP/t13.arc"
corrupt_bytes "$TMP/t13.arc" 1000 150000
if "$ARC" r "$TMP/t13.arc" >/dev/null 2>&1; then
    fail "massively corrupted archive should fail repair"
fi
[ ! -e "$TMP/fixed.t13.arc" ] || fail "unrecoverable repair must not leave partial fixed.* file"
ok "12. Checks-only (-rr0*4k) and unrecoverable damage fail cleanly without partial output"

# 13. Invalid -rr specs rejected
for badspec in "-rr0%" "-rr101%" "-rrabc" "-rr5%;100" "-rr5%;100m"; do
    if "$ARC" a -m0 "$badspec" "$TMP/bad.arc" "$TMP/src/small.txt" >/dev/null 2>&1; then
        fail "invalid spec $badspec was accepted"
    fi
done
ok "13. Invalid -rr specifications cleanly rejected"

# 14. Cross-platform Linux <-> Win64 (Wine)
if command -v wine >/dev/null 2>&1 && [ -f "$ARC_WIN" ] && [ -f "$UNARC_WIN" ]; then
    cp "$TMP/t1.orig.arc" "$TMP/t14.arc"
    corrupt_bytes "$TMP/t14.arc" 50000 8192
    corrupt_bytes "$TMP/t14.arc" -200 200
    WINEDEBUG=-all wine "$ARC_WIN" r "$TMP/t14.arc" >/dev/null 2>&1 || fail "Win64 arc.exe r failed on Linux archive"
    cmp -s "$TMP/t1.orig.arc" "$TMP/fixed.t14.arc" || fail "Win64 repaired archive not byte-identical"
    WINEDEBUG=-all wine "$UNARC_WIN" t "$TMP/fixed.t14.arc" >/dev/null 2>&1 || fail "Win64 unarc.exe t failed"

    WINEDEBUG=-all wine "$ARC_WIN" a -m4 -rr5%\;4k "$TMP/t15.arc" "$TMP/src/readme.txt" >/dev/null 2>&1 || fail "Win64 arc.exe -rr failed"
    cp "$TMP/t15.arc" "$TMP/t15.orig.arc"
    corrupt_bytes "$TMP/t15.arc" 4096 2048
    "$ARC" r "$TMP/t15.arc" >/dev/null || fail "Linux arc r failed on Win64 archive"
    cmp -s "$TMP/t15.orig.arc" "$TMP/fixed.t15.arc" || fail "Linux repair of Win64 archive not byte-identical"
    "$UNARC" t "$TMP/fixed.t15.arc" >/dev/null || fail "Linux unarc t failed on Win64 repaired archive"
    ok "14. Cross-platform Linux <-> Win64 (Wine) recovery round-trips byte-identical"
fi

echo "=== Recovery Tests Summary: $PASS passed, $FAIL failed ==="

