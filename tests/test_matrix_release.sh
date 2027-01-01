#!/usr/bin/env bash
# Pre-release exhaustive matrix, stress, cross-arch, and smoke-bench suite.
# Usage: bash tests/test_matrix_release.sh
# Env overrides:
#   ARC_BIN, UNARC_BIN, WIN_ARC, WIN_UNARC, ARM_UNARC, RV_UNARC, BENCH_OUT
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
ARC="${ARC_BIN:-$ROOT_DIR/build/linux/arc}"
UNARC="${UNARC_BIN:-$ROOT_DIR/build/linux/unarc}"
WIN_ARC="${WIN_ARC:-$ROOT_DIR/build/win64/arc.exe}"
WIN_UNARC="${WIN_UNARC:-$ROOT_DIR/build/win64/unarc.exe}"
ARM_UNARC="${ARM_UNARC:-$ROOT_DIR/build/linux-arm64/unarc}"
RV_UNARC="${RV_UNARC:-$ROOT_DIR/build/linux-riscv64/unarc}"

TMP="$(mktemp -d /tmp/freearc_matrix_XXXXXX)"
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0
SKIP=0

ok()   { echo "  [PASS] $1"; PASS=$((PASS+1)); }
fail() { echo "  [FAIL] $1"; FAIL=$((FAIL+1)); }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }

# Deterministic SHA-256 manifest of all regular files relative to dir $1
manifest() {
  python3 - "$1" <<'PY'
import hashlib, os, sys
root = sys.argv[1]
items = []
for dp, _, fns in os.walk(root):
    for fn in fns:
        p = os.path.join(dp, fn)
        rel = os.path.relpath(p, root)
        h = hashlib.sha256()
        with open(p, 'rb') as f:
            for chunk in iter(lambda: f.read(1 << 20), b''):
                h.update(chunk)
        items.append((rel, h.hexdigest(), os.path.getsize(p)))
for rel, dig, sz in sorted(items):
    print(f"{dig}  {sz}  {rel}")
PY
}

# Compare SHA-256 manifests of dir $1 and dir $2
compare_dirs() {
  local m1 m2
  m1="$(manifest "$1")"
  m2="$(manifest "$2")"
  [ "$m1" = "$m2" ]
}

# Check a single extracted file matches source bytes
cmp_file() { cmp -s "$1" "$2"; }

first_vol() {
  local dir="$1" base="$2"
  find "$dir" -maxdepth 1 -type f \( -name "${base}.part*.arc" -o -name "${base}.arc.*" \) | sort | head -n1 || true
}

second_vol() {
  local dir="$1" base="$2"
  find "$dir" -maxdepth 1 -type f \( -name "${base}.part*.arc" -o -name "${base}.arc.*" \) | sort | sed -n '2p' || true
}

# Build base corpus (~900 KiB, spans multiple 256 KiB volumes)
mkdir -p "$TMP/src/sub" "$TMP/src/empty_dir"
python3 - "$TMP/src" <<'PY'
import os, random, sys
d = sys.argv[1]
rng = random.Random(20270101)
open(os.path.join(d, "a.txt"), "wb").write(b"Alpha FreeArc-c release matrix line!\n" * 6000)
open(os.path.join(d, "b.bin"), "wb").write(rng.randbytes(350000))
open(os.path.join(d, "empty.txt"), "wb").write(b"")
open(os.path.join(d, "sub", "c.txt"), "wb").write(b"Subdir payload 0123456789abcdef\n" * 5000)
PY
# Binary keyfile containing NUL bytes
python3 -c "open('$TMP/key.bin', 'wb').write(b'K\x00E\x00Y\xff\x01\x02release_kf_secret_32bytes!')"
# Extra file for append/update tests
printf 'extra appended file content\n' > "$TMP/extra.txt"

echo "=== [1/4] Command x Archive-State Matrix ==="
STATES=(plain p hp kf mv rr mv_hp_rr sfx nbx s0 sCAB)
for st in "${STATES[@]}"; do
  SDIR="$TMP/st_$st"
  mkdir -p "$SDIR"
  ARC_F="$SDIR/test.arc"
  CREATE_ARGS=()
  READ_ARGS=()
  NEED_PW_FAIL=0
  IS_MV=0
  IS_RR=0
  IS_SFX=0

  case "$st" in
    plain)    CREATE_ARGS=(-m3) ;;
    p)        CREATE_ARGS=(-m3 -p secret) ; READ_ARGS=(-p secret) ;;
    hp)       CREATE_ARGS=(-m3 -hp secret) ; READ_ARGS=(-p secret) ; NEED_PW_FAIL=1 ;;
    kf)       CREATE_ARGS=(-m3 -hp secret -kf "$TMP/key.bin") ; READ_ARGS=(-p secret -kf "$TMP/key.bin") ; NEED_PW_FAIL=1 ;;
    mv)       CREATE_ARGS=(-m3 -v200k) ; IS_MV=1 ;;
    rr)       CREATE_ARGS=(-m3 -rr5%) ; IS_RR=1 ;;
    mv_hp_rr) CREATE_ARGS=(-m3 -v200k -hp secret -rr5%) ; READ_ARGS=(-p secret) ; NEED_PW_FAIL=1 ; IS_MV=1 ; IS_RR=1 ;;
    sfx)      CREATE_ARGS=(-m3 -sfx) ; ARC_F="$SDIR/test.sfx" ; IS_SFX=1 ;;
    nbx)      CREATE_ARGS=(-m3 -nobitexact -s2) ;;
    s0)       CREATE_ARGS=(-m3 -s0) ;;
    sCAB)     CREATE_ARGS=(-m3 -sCAB) ;;
  esac

  # Create + list (l, lt, lb) + test (t) + extract (x) + SHA-256 verify
  if "$ARC" a -cfg- -y "${CREATE_ARGS[@]}" "$ARC_F" "-dp$TMP/src" -r . >/dev/null 2>&1; then
    ARC_REAL="$ARC_F"
    if [ "$IS_MV" -eq 1 ] && [ ! -f "$ARC_REAL" ] && [ -f "$SDIR/test.arc.001" ]; then
      ARC_REAL="$SDIR/test.arc.001"
    elif [ "$IS_MV" -eq 1 ] && [ ! -f "$ARC_REAL" ] && [ -f "$SDIR/test.part1.arc" ]; then
      ARC_REAL="$SDIR/test.part1.arc"
    fi
    ext="$SDIR/ext"
    mkdir -p "$ext"
    if "$UNARC" l "${READ_ARGS[@]}" "$ARC_REAL" >/dev/null 2>&1 && \
       "$UNARC" lt "${READ_ARGS[@]}" "$ARC_REAL" >/dev/null 2>&1 && \
       "$UNARC" lb "${READ_ARGS[@]}" "$ARC_REAL" >/dev/null 2>&1 && \
       "$UNARC" t "${READ_ARGS[@]}" "$ARC_REAL" >/dev/null 2>&1 && \
       "$UNARC" x "${READ_ARGS[@]}" "-dp$ext" "$ARC_REAL" >/dev/null 2>&1 && \
       compare_dirs "$TMP/src" "$ext"; then
      ok "matrix[$st] a/l/lt/lb/t/x + sha256"
    else
      fail "matrix[$st] a/l/lt/lb/t/x + sha256"
    fi
    # Verify header-encrypted archives reject password-less listing
    if [ "$NEED_PW_FAIL" -eq 1 ]; then
      if ! "$UNARC" lt "$ARC_REAL" >/dev/null 2>&1; then
        ok "matrix[$st] blocks list without password/keyfile"
      else
        fail "matrix[$st] allowed list without password/keyfile"
      fi
    fi
  else
    fail "matrix[$st] create"
    continue
  fi

  # Skip mutating commands on SFX/multivolume-specific paths where not supported in-place
  if [ "$IS_SFX" -eq 0 ] && [ "$IS_MV" -eq 0 ] && [ "$st" != "kf" ]; then
    # c (comment) + cw (read comment) + verify -hp still blocks without pw
    cp "$ARC_F" "$SDIR/mut.arc"
    if "$ARC" c -cfg- "${READ_ARGS[@]}" -z "rel_note_$st" "$SDIR/mut.arc" >/dev/null 2>&1 && \
       "$ARC" cw -cfg- "${READ_ARGS[@]}" "$SDIR/mut.arc" "$SDIR/cmt.txt" >/dev/null 2>&1 && \
       [ "$(cat "$SDIR/cmt.txt")" = "rel_note_$st" ]; then
      if [ "$NEED_PW_FAIL" -eq 1 ] && "$UNARC" lt "$SDIR/mut.arc" >/dev/null 2>&1; then
        fail "matrix[$st] c lost -hp encryption"
      else
        ok "matrix[$st] c + cw comment round-trip"
      fi
    else
      fail "matrix[$st] c + cw comment round-trip"
    fi

    # k (lock) + verify readable + verify blocked from modification
    if "$ARC" k -cfg- "${READ_ARGS[@]}" "$SDIR/mut.arc" >/dev/null 2>&1 && \
       "$UNARC" t "${READ_ARGS[@]}" "$SDIR/mut.arc" >/dev/null 2>&1; then
      if ! "$ARC" c -cfg- "${READ_ARGS[@]}" -z "blocked" "$SDIR/mut.arc" >/dev/null 2>&1 && \
         ! "$ARC" a -cfg- "${READ_ARGS[@]}" "$SDIR/mut.arc" "$TMP/extra.txt" >/dev/null 2>&1; then
        ok "matrix[$st] k lock keeps readable & blocks modify"
      else
        fail "matrix[$st] k lock did not block modify"
      fi
    else
      fail "matrix[$st] k lock corrupted archive"
    fi

    # a (append) + u (update) + f (freshen) + d (delete) + ch -m0 + j (join)
    cp "$ARC_F" "$SDIR/ops.arc"
    mkdir -p "$SDIR/ops_src" "$SDIR/ops_ext"
    cp -r "$TMP/src/"* "$SDIR/ops_src/"
    cp "$TMP/extra.txt" "$SDIR/ops_src/extra.txt"
    "$ARC" a -cfg- -y -ep "${READ_ARGS[@]}" "$SDIR/ops.arc" "$SDIR/ops_src/extra.txt" >/dev/null 2>&1
    rm -f "$SDIR/ops_src/extra.txt"
    sleep 1
    printf 'updated a.txt content!\n' > "$SDIR/ops_src/a.txt"
    "$ARC" u -cfg- -y "${READ_ARGS[@]}" "$SDIR/ops.arc" "-dp$SDIR/ops_src" a.txt >/dev/null 2>&1
    "$ARC" d -cfg- -y "${READ_ARGS[@]}" "$SDIR/ops.arc" extra.txt >/dev/null 2>&1
    "$ARC" ch -cfg- -y "${READ_ARGS[@]}" -m0 "$SDIR/ops.arc" >/dev/null 2>&1
    if "$UNARC" x "${READ_ARGS[@]}" "-dp$SDIR/ops_ext" "$SDIR/ops.arc" >/dev/null 2>&1 && \
       cmp_file "$SDIR/ops_src/a.txt" "$SDIR/ops_ext/a.txt" && \
       [ ! -f "$SDIR/ops_ext/extra.txt" ]; then
      if [ "$NEED_PW_FAIL" -eq 1 ] && "$UNARC" lt "$SDIR/ops.arc" >/dev/null 2>&1; then
        fail "matrix[$st] ops lost -hp encryption"
      else
        ok "matrix[$st] a(append)/u/d/ch + sha256"
      fi
    else
      fail "matrix[$st] a(append)/u/d/ch + sha256"
    fi
  fi

  # Join two archives (plain & hp)
  if [ "$st" = "plain" ] || [ "$st" = "hp" ]; then
    "$ARC" a -cfg- -y -ep "${CREATE_ARGS[@]}" "$SDIR/j2.arc" "$TMP/extra.txt" >/dev/null 2>&1
    cp "$ARC_F" "$SDIR/joined.arc"
    mkdir -p "$SDIR/j_ext"
    if "$ARC" j -cfg- -y "${READ_ARGS[@]}" "$SDIR/joined.arc" "$SDIR/j2.arc" >/dev/null 2>&1 && \
       "$UNARC" x "${READ_ARGS[@]}" "-dp$SDIR/j_ext" "$SDIR/joined.arc" >/dev/null 2>&1 && \
       cmp_file "$TMP/extra.txt" "$SDIR/j_ext/extra.txt" && \
       cmp_file "$TMP/src/b.bin" "$SDIR/j_ext/b.bin"; then
      ok "matrix[$st] j (join) + extract"
    else
      fail "matrix[$st] j (join) + extract"
    fi
  fi

  # Recovery repair (rr & mv_hp_rr)
  if [ "$IS_RR" -eq 1 ]; then
    mkdir -p "$SDIR/rep_ext"
    CORRUPT_F="$ARC_F"
    FIXED_F="$SDIR/fixed.test.arc"
    if [ "$IS_MV" -eq 1 ]; then
      CORRUPT_F="$(first_vol "$SDIR" test)"
      [ -z "$CORRUPT_F" ] && CORRUPT_F="$ARC_F"
      FIXED_F="$SDIR/fixed.test.arc.001"
      [ -f "$SDIR/fixed.test.part1.arc" ] && FIXED_F="$SDIR/fixed.test.part1.arc"
    fi
    python3 - "$CORRUPT_F" <<'PY'
import sys
p = sys.argv[1]
b = bytearray(open(p, "rb").read())
off = min(4096, len(b) // 4)
for i in range(off, min(off + 128, len(b))):
    b[i] ^= 0xA5
open(p, "wb").write(b)
PY
    if "$ARC" r -cfg- "${READ_ARGS[@]}" "$ARC_F" >/dev/null 2>&1; then
      if [ "$IS_MV" -eq 1 ]; then
        FIXED_F="$(find "$SDIR" -maxdepth 1 -type f \( -name "fixed.test.arc.001" -o -name "fixed.test.part1.arc" -o -name "fixed.test.arc" \) | sort | head -n1 || true)"
      fi
      if [ -n "$FIXED_F" ] && [ -f "$FIXED_F" ] && \
         "$UNARC" x "${READ_ARGS[@]}" "-dp$SDIR/rep_ext" "$FIXED_F" >/dev/null 2>&1 && \
         compare_dirs "$TMP/src" "$SDIR/rep_ext"; then
        ok "matrix[$st] r (repair 128B damage) + sha256"
      else
        fail "matrix[$st] r repaired archive extract/sha256 (fixed=$FIXED_F)"
      fi
    else
      fail "matrix[$st] r (repair 128B damage) rc!=0"
    fi
  fi
done

# Multivolume missing/truncated volume must fail cleanly (never crash)
MVDIR="$TMP/mv_bad"
mkdir -p "$MVDIR"
"$ARC" a -cfg- -m0 -v200k -y "$MVDIR/mv.arc" "-dp$TMP/src" -r . >/dev/null 2>&1
V1="$(first_vol "$MVDIR" mv)"
V2="$(second_vol "$MVDIR" mv)"
if [ -n "$V2" ] && [ -f "$V2" ]; then
  mv "$V2" "$V2.gone"
  set +e; "$UNARC" t "$V1" >/dev/null 2>&1; r_miss=$?; set -e
  mv "$V2.gone" "$V2"
  python3 -c "p='$V2'; b=open(p,'rb').read(); open(p,'wb').write(b[:len(b)//2])"
  set +e; "$UNARC" t "$V1" >/dev/null 2>&1; r_trunc=$?; set -e
  if [ "$r_miss" -eq 2 ] && [ "$r_trunc" -eq 2 ]; then
    ok "mv missing/truncated volume rejected cleanly (rc=2/2)"
  else
    fail "mv missing/truncated rc=$r_miss/$r_trunc"
  fi
else
  fail "mv_bad expected >=2 volumes"
fi

echo "=== [2/4] Stress & Edge-Case Matrix ==="
# 2a. 5,000 small files + 50 empty dirs + deep path + Unicode + spaces + leading '-' + '%s'
MANY="$TMP/many"
mkdir -p "$MANY"
python3 - "$MANY" <<'PY'
import os, sys
root = sys.argv[1]
for i in range(5000):
    d = os.path.join(root, f"d{i // 100:02d}")
    os.makedirs(d, exist_ok=True)
    sz = (0, 1, 17, 256, 1024)[i % 5]
    open(os.path.join(d, f"f_{i:04d}.dat"), "wb").write(f"item-{i}-".encode() * (sz // 8 + 1) if sz else b"")
    if sz:
        p = os.path.join(d, f"f_{i:04d}.dat")
        with open(p, "r+b") as f:
            f.truncate(sz)
for i in range(50):
    os.makedirs(os.path.join(root, f"empty_{i:02d}"), exist_ok=True)
deep = os.path.join(root, *([f"lvl{k}" for k in range(12)]))
os.makedirs(deep, exist_ok=True)
open(os.path.join(deep, "deep.txt"), "wb").write(b"deep payload\n")
for fn in ["café_日本語_файл.txt", "file with spaces.txt", "it's_a_name.txt", "fmt_%s_%d.txt", "-dash_name.txt"]:
    open(os.path.join(root, fn), "wb").write(f"special:{fn}\n".encode())
PY
mkdir -p "$TMP/many_ext"
if "$ARC" a -cfg- -m3 -mt4 -y "$TMP/many.arc" "-dp$MANY" -r . >/dev/null 2>&1 && \
   "$UNARC" x "-dp$TMP/many_ext" "$TMP/many.arc" >/dev/null 2>&1 && \
   compare_dirs "$MANY" "$TMP/many_ext"; then
  ok "stress 5000 files + 50 empty dirs + deep + Unicode/spaces/%s/-dash"
else
  fail "stress 5000 files + Unicode/special names"
fi

# 2b. Large 72 MiB multi-block payload (compressible + random + zero + repeated 8 MiB)
BIG="$TMP/big"
mkdir -p "$BIG"
python3 - "$BIG/big72m.bin" <<'PY'
import os, random, sys
rng = random.Random(42)
with open(sys.argv[1], "wb") as f:
    # 24 MiB compressible text
    f.write((b"FreeArc-c large multi-block stress payload line 0123456789ABCDEF\n") * (24 * 1024 * 1024 // 65))
    # 16 MiB random (incompressible)
    f.write(rng.randbytes(16 * 1024 * 1024))
    # 16 MiB zeros
    f.write(b"\x00" * (16 * 1024 * 1024))
    # 16 MiB shifted repeat (good for SREP)
    blk = rng.randbytes(1024 * 1024)
    for _ in range(16):
        f.write(blk)
PY
BIG_SHA="$(sha256sum "$BIG/big72m.bin" | awk '{print $1}')"
for prof in "m3:-m3 -mt4" "4x4:-m4x4:b16m:lzma:4m -mt4" "m9:-m9 -mt2"; do
  name="${prof%%:*}"
  flags="${prof#*:}"
  mkdir -p "$TMP/big_ext_$name"
  # shellcheck disable=SC2086
  if "$ARC" a -cfg- $flags -y "$TMP/big_$name.arc" "-dp$BIG" big72m.bin >/dev/null 2>&1 && \
     "$UNARC" x "-dp$TMP/big_ext_$name" "$TMP/big_$name.arc" >/dev/null 2>&1 && \
     [ "$(sha256sum "$TMP/big_ext_$name/big72m.bin" | awk '{print $1}')" = "$BIG_SHA" ]; then
    ok "stress 72 MiB multi-block ($name) + sha256"
  else
    fail "stress 72 MiB multi-block ($name)"
  fi
done

# 2c. Real SREP spill-to-disk path (32 MiB repeated blocks decoded with -ld17m;
#     mem16m + I/O buffers exceed strict -ld16m)
SREP_IN="$TMP/srep_in"
mkdir -p "$SREP_IN"
python3 - "$SREP_IN/spill.bin" <<'PY'
import random, sys
rng = random.Random(999)
chunks = [rng.randbytes(512 * 1024) for _ in range(16)]
with open(sys.argv[1], "wb") as f:
    for r in range(64):  # 32 MiB with long-distance repeats (exceeds -ld17m RAM)
        f.write(chunks[r % 16])
        f.write(bytes([r]) * 64)
PY
SPILL_SHA="$(sha256sum "$SREP_IN/spill.bin" | awk '{print $1}')"
mkdir -p "$TMP/srep_ext" "$TMP/srep_ext8"
if "$ARC" a -cfg- -msrep:m3f:l512:c512:mem16m -y "$TMP/spill.arc" "-dp$SREP_IN" spill.bin >/dev/null 2>&1 && \
   ! "$UNARC" x -ld8m "-dp$TMP/srep_ext8" "$TMP/spill.arc" >/dev/null 2>&1 && \
   "$UNARC" x -ld17m "-dp$TMP/srep_ext" "$TMP/spill.arc" >/dev/null 2>&1 && \
   [ "$(sha256sum "$TMP/srep_ext/spill.bin" | awk '{print $1}')" = "$SPILL_SHA" ]; then
  ok "stress SREP 32 MiB + -ld17m spill decode (-ld8m rejected) + sha256"
else
  fail "stress SREP 32 MiB + -ld17m spill decode"
fi

echo "=== [3/4] Cross-Architecture Round-Trip Matrix ==="
XDIR="$TMP/xarch"
mkdir -p "$XDIR"
"$ARC" a -cfg- -m3 -y "$XDIR/m3.arc" "-dp$TMP/src" -r . >/dev/null 2>&1
"$ARC" a -cfg- -m0 -hp secret -y "$XDIR/hp.arc" "-dp$TMP/src" -r . >/dev/null 2>&1
"$ARC" a -cfg- -m3 -rr5% -y "$XDIR/rr.arc" "-dp$TMP/src" -r . >/dev/null 2>&1
"$ARC" a -cfg- -msrep:m3:l512+lzma:2m -y "$XDIR/srep.arc" "-dp$TMP/src" -r . >/dev/null 2>&1
"$ARC" a -cfg- -m3 -v200k -y "$XDIR/mv.arc" "-dp$TMP/src" -r . >/dev/null 2>&1
XMV="$(first_vol "$XDIR" mv)"

verify_xarch() {
  local label="$1"; shift
  local ok_all=1
  for pair in "m3:$XDIR/m3.arc:" "hp:$XDIR/hp.arc:-p secret" "rr:$XDIR/rr.arc:" "srep:$XDIR/srep.arc:" "mv:$XMV:"; do
    IFS=: read -r nm af pw <<< "$pair"
    out="$XDIR/out_${label}_${nm}"
    mkdir -p "$out"
    # shellcheck disable=SC2086
    if ! "$@" x $pw "-dp$out" "$af" >/dev/null 2>&1 || ! compare_dirs "$TMP/src" "$out"; then
      echo "    mismatch: $label -> $nm"
      ok_all=0
    fi
  done
  [ "$ok_all" -eq 1 ] && ok "cross-arch Linux -> $label (m3/hp/rr/srep/mv) + sha256" || fail "cross-arch Linux -> $label"
}

if command -v wine >/dev/null 2>&1 && [ -f "$WIN_UNARC" ]; then
  verify_xarch "win64" env WINEDEBUG=-all wine "$WIN_UNARC"
  # Reverse direction: Win64 -> Linux
  if [ -f "$WIN_ARC" ]; then
    rev_ok=1
    for pair in "m3:-m3:" "hp:-m3 -hp secret:-p secret" "rr:-m3 -rr5%:"; do
      IFS=: read -r nm cflags rflags <<< "$pair"
      af="$XDIR/win_${nm}.arc"
      out="$XDIR/out_win2lin_${nm}"
      mkdir -p "$out"
      # shellcheck disable=SC2086
      if ! WINEDEBUG=-all wine "$WIN_ARC" a -cfg- $cflags -y "$af" "-dp$TMP/src" -r . >/dev/null 2>&1 || \
         ! "$UNARC" x $rflags "-dp$out" "$af" >/dev/null 2>&1 || \
         ! compare_dirs "$TMP/src" "$out"; then
        echo "    mismatch: win64 -> linux ($nm)"
        rev_ok=0
      fi
    done
    [ "$rev_ok" -eq 1 ] && ok "cross-arch Win64 -> Linux (m3/hp/rr) + sha256" || fail "cross-arch Win64 -> Linux"
  fi
else
  skip "cross-arch Win64 (wine or win64/unarc.exe missing)"
fi

if command -v qemu-aarch64 >/dev/null 2>&1 && [ -f "$ARM_UNARC" ]; then
  ARM_SYSROOT=""
  [ -d /usr/aarch64-linux-gnu ] && ARM_SYSROOT="-L /usr/aarch64-linux-gnu"
  # shellcheck disable=SC2086
  verify_xarch "arm64" qemu-aarch64 $ARM_SYSROOT "$ARM_UNARC"
else
  skip "cross-arch ARM64 (qemu-aarch64 or arm64/unarc missing)"
fi

if command -v qemu-riscv64 >/dev/null 2>&1 && [ -f "$RV_UNARC" ]; then
  RV_SYSROOT=""
  [ -d /usr/riscv64-linux-gnu ] && RV_SYSROOT="-L /usr/riscv64-linux-gnu"
  # shellcheck disable=SC2086
  verify_xarch "riscv64" qemu-riscv64 $RV_SYSROOT "$RV_UNARC"
else
  skip "cross-arch RISC-V 64 (qemu-riscv64 or riscv64/unarc missing)"
fi

echo "=== [4/4] Smoke-Bench (Speed / Ratio / Peak RSS) ==="
python3 - "$ARC" "$UNARC" "$TMP" "${BENCH_OUT:-}" <<'PY'
import json, os, random, resource, subprocess, sys, time
arc, unarc, tmp, bench_out = sys.argv[1:5]
corpus = os.path.join(tmp, "bench_16m.bin")
rng = random.Random(12345)
with open(corpus, "wb") as f:
    f.write((b"Benchmark FreeArc-c text line 0123456789abcdefghijklmnopqrstuvwxyz\n") * (8 * 1024 * 1024 // 65))
    blk = rng.randbytes(512 * 1024)
    for _ in range(8):
        f.write(blk)
    f.write(rng.randbytes(4 * 1024 * 1024))
raw_sz = os.path.getsize(corpus)

profiles = [
    ("m3",       ["-m3", "-mt4"]),
    ("m9",       ["-m9", "-mt2"]),
    ("4x4_lzma", ["-m4x4:b4m:lzma:4m", "-mt4"]),
    ("srep_lz",  ["-msrep:m3:l512+lzma:2m", "-mt2"]),
    ("m3_rr5",   ["-m3", "-mt4", "-rr5%"]),
]
results = []
print(f"  {'Profile':<10} {'Enc ms':>8} {'Dec ms':>8} {'Packed':>10} {'Ratio':>7}")
for name, flags in profiles:
    af = os.path.join(tmp, f"b_{name}.arc")
    t0 = time.perf_counter()
    r1 = subprocess.run([arc, "a", "-cfg-", "-y"] + flags + [af, corpus], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    enc_ms = (time.perf_counter() - t0) * 1000.0
    if r1.returncode != 0:
        print(f"  [FAIL] smoke-bench {name} encode rc={r1.returncode}")
        sys.exit(1)
    t1 = time.perf_counter()
    r2 = subprocess.run([unarc, "t", af], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    dec_ms = (time.perf_counter() - t1) * 1000.0
    if r2.returncode != 0:
        print(f"  [FAIL] smoke-bench {name} decode rc={r2.returncode}")
        sys.exit(1)
    pk = os.path.getsize(af)
    ratio = pk / raw_sz
    print(f"  {name:<10} {enc_ms:8.1f} {dec_ms:8.1f} {pk:10d} {ratio*100:6.2f}%")
    results.append({"profile": name, "enc_ms": round(enc_ms, 1), "dec_ms": round(dec_ms, 1), "packed_bytes": pk, "raw_bytes": raw_sz, "ratio": round(ratio, 4)})
    if ratio > 1.05:
        print(f"  [FAIL] smoke-bench {name} unexpected expansion ratio={ratio:.4f}")
        sys.exit(1)
rss_mb = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss / 1024.0
print(f"  Peak child RSS: {rss_mb:.1f} MiB")
if bench_out:
    with open(bench_out, "w") as out:
        json.dump({"peak_rss_mib": round(rss_mb, 1), "profiles": results}, out, indent=2)
PY
ok "smoke-bench 16 MiB (5 profiles)"

echo "=================================================================="
echo " Release Matrix Summary: $PASS passed, $FAIL failed, $SKIP skipped"
echo "=================================================================="
[ "$FAIL" -eq 0 ]

