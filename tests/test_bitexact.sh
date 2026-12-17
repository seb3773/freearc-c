#!/bin/bash
# ==============================================================================
# FreeArc Native C/C++ — Bit-Exact Regression Harness
# ==============================================================================
# Captures the exact binary output of `arc a` for a fixed command matrix
# (codecs, filters, encryption), then compares subsequent builds bit-for-bit
# (cmp). Any divergence indicates a regression.
#
# Usage:
#   ./tests/test_bitexact.sh --capture   # record reference archives (clean build)
#   ./tests/test_bitexact.sh --verify    # compare current build against references
#
# References live in tests/reference/. IMPORTANT: the corpus is a FIXED
# directory (tests/reference/corpus) whose mtimes are pinned on every run,
# because .arc headers embed file modification timestamps.
# ==============================================================================
set -eu

# .arc headers store local file timestamps. Pinning TZ ensures identical
# captures across machines regardless of timezone. LC_ALL=C keeps cmp/stat/sed
# output stable when inspecting failures.
export TZ=UTC
export LC_ALL=C

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
REF_DIR="$SCRIPT_DIR/reference"
CORPUS="$REF_DIR/corpus"

ARC="$ROOT_DIR/build/linux/arc"
UNARC="$ROOT_DIR/build/linux/unarc"
WORK=$(mktemp -d /tmp/arc_bitexact_XXXXXX)
trap 'rm -rf "$WORK"' EXIT

if [ ! -x "$ARC" ]; then
    echo "ERROR: arc binary not found. Run 'make' first."
    exit 1
fi

# ------------------------------------------------------------------
# Fixed corpus (mtimes normalized on every run)
# ------------------------------------------------------------------
build_corpus() {
  if [ ! -d "$CORPUS" ]; then
    mkdir -p "$CORPUS/sub"
    echo "Hello FreeArc World" > "$CORPUS/hello.txt"
    python3 - <<PYEOF
base = "$CORPUS"
import random
random.seed(20261012)                       # deterministic
open(f"{base}/zeros.bin","wb").write(b"\0"*65536)
open(f"{base}/rand.bin","wb").write(bytes(random.getrandbits(8) for _ in range(65536)))
open(f"{base}/pattern.bin","wb").write(b"FreeArc2026"*10000)
open(f"{base}/text-ish.bin","wb").write(bytes(random.getrandbits(8) | 0x20 for _ in range(262144)))
open(f"{base}/sub/mix.bin","wb").write(bytes(random.getrandbits(8) for _ in range(131072)))
PYEOF
  fi
  # Pin mtimes to 2026-01-01 12:00:00 (.arc headers record mtimes).
  # Git does not preserve mtimes: normalize on EVERY run, otherwise a fresh
  # checkout fails 20/20 checks.
  find "$CORPUS" -exec touch -d "2026-01-01 12:00:00" {} +
}

# Test case table: name:flags (-mt1 = single-thread, most deterministic)
declare -a CASES=(
  "m1:        -mt1 -m1"
  "m5:        -mt1 -m5"
  "m6:        -mt4 -m6"
  "m7:        -mt4 -m7"
  "m8:        -mt4 -m8"
  "m9:        -mt4 -m9"
  "mx:        -mt4 -mx"
  "m6x:       -mt4 -m6x"
  "m9x:       -mt4 -m9x"
  "lzma:      -mt1 -mlzma"
  "tor:       -mt1 -mtor"
  "ppmd:      -mt1 -mppmd"
  "grzip:     -mt1 -mgrzip"
  "bcj:       -mt1 -m5 -bcj"
  "delta:     -mt1 -m5 -delta"
  "dict:      -mt1 -m5 -dict"
  "lzp:       -mt1 -m5 -lzp"
  "rep:       -mt1 -m5 -rep"
  "mm:        -mt1 -m5 -mm"
  "tta:       -mt1 -m5 -tta"
  "crypto_p:  -mt1 -m5 -pSecret123 -ae aes"
  "crypto_hp: -mt1 -m5 -hpSecret123 -ae aes"
  "aes256:    -mt1 -m5 -pSecret123 -ae aes-256"
  "aes128:    -mt1 -m5 -pSecret123 -ae aes-128"
  "blowfish:  -mt1 -m5 -pSecret123 -ae blowfish"
  "twofish:   -mt1 -m5 -pSecret123 -ae twofish"
  "serpent:   -mt1 -m5 -pSecret123 -ae serpent"
)

case_list() {
  local name="${1%%:*}"
  local file_list=( "hello.txt" "zeros.bin" "rand.bin" "pattern.bin" \
                    "text-ish.bin" )
  case "$name" in
    crypto*|aes*|blowfish*|twofish*|serpent*)
      file_list+=( "sub/mix.bin" ) ;;
  esac
  echo "${file_list[@]}"
}

# Create archive from corpus using relative paths so output never depends on
# absolute workspace path or mount location.
arc_add() {
  local flags="$1" out="$2"
  shift 2
  # $flags is intentionally unquoted because each entry contains space-separated options (e.g. "-mt1 -m5").
  ( cd "$CORPUS" && "$ARC" a $flags "$out" "$@" )
}

capture() {
  mkdir -p "$REF_DIR"
  build_corpus
  local pass=0 fail=0
  for entry in "${CASES[@]}"; do
    local name="${entry%%:*}"
    local flags="${entry#*:}"
    local arc_ref="$REF_DIR/$name.arc"
    local arc_new="$WORK/$name.arc"
    local file_list
    file_list=($(case_list "$name"))
    if arc_add "$flags" "$arc_new" "${file_list[@]}" >/dev/null 2>&1; then
      cp "$arc_new" "$arc_ref"
      pass=$((pass+1))
    else
      echo "  [FAIL-CAPTURE] generation failed for [$name]"
      fail=$((fail+1))
    fi
  done
  echo "Capture: $pass ok, $fail failed -> $REF_DIR"
  [ "$fail" -eq 0 ]
}

verify() {
  build_corpus
  local pass=0 fail=0 skip_crypto=0
  for entry in "${CASES[@]}"; do
    local name="${entry%%:*}"
    local flags="${entry#*:}"
    local arc_ref="$REF_DIR/$name.arc"
    local arc_new="$WORK/$name.arc"
    case "$name" in crypto*|aes*|blowfish*|twofish*|serpent*)
      skip_crypto=$((skip_crypto+1)); continue ;;
    esac
    if [ ! -f "$arc_ref" ]; then
      echo "  [SKIP] no reference for [$name] — re-run with --capture"
      fail=$((fail+1))
      continue
    fi
    local file_list
    file_list=($(case_list "$name"))
    if ! arc_add "$flags" "$arc_new" "${file_list[@]}" >/dev/null 2>&1; then
      echo "  [FAIL-GEN] generation failed for [$name]"
      fail=$((fail+1))
      continue
    fi
    if cmp -s "$arc_ref" "$arc_new"; then
      printf "  [OK]    %-14s bit-exact\n" "$name"
      pass=$((pass+1))
    else
      local sz_ref sz_new
      sz_ref=$(stat -c%s "$arc_ref"); sz_new=$(stat -c%s "$arc_new")
      local off
      off=$(cmp -l "$arc_ref" "$arc_new" 2>/dev/null | head -1 | awk '{print $1}')
      printf "  [FAIL]  %-14s differs — ref=%d bytes, new=%d bytes, 1st diff @ byte %s\n" \
             "$name" "$sz_ref" "$sz_new" "${off:-?}"
      fail=$((fail+1))
    fi
  done
  echo "  [SKIP]   7 crypto cases: non-deterministic by design (random IV per run) — roundtrip-verified below"
  # Current binary must also verify existing reference archives.
  # NOTE (crypto): GenerateEncryptionMethod injects a fresh random IV on EVERY
  # archive creation (intentional FreeArc behavior), so encrypted output is
  # non-deterministic by design: skip bit-exact cmp and verify roundtrip below.
  for entry in "${CASES[@]}"; do
    local name="${entry%%:*}"
    case "$name" in crypto*|aes*|blowfish*|twofish*|serpent*) continue;; esac
    local arc_ref="$REF_DIR/$name.arc"
    [ -f "$arc_ref" ] || continue
    if ! "$UNARC" t "$arc_ref" >/dev/null 2>&1; then
      echo "  [FAIL-TEST] decompression test failed for [$name]"
      fail=$((fail+1))
    fi
  done
  # Crypto roundtrip (fixed corpus): create + test
  for entry in "${CASES[@]}"; do
    local name="${entry%%:*}"
    case "$name" in crypto*|aes*|blowfish*|twofish*|serpent*) ;; *) continue;; esac
    local flags="${entry#*:}"
    local arc_new="$WORK/$name.arc"
    local file_list
    file_list=($(case_list "$name"))
    if ! arc_add "$flags" "$arc_new" "${file_list[@]}" >/dev/null 2>&1 \
       || ! "$UNARC" t -p"Secret123" "$arc_new" >/dev/null 2>&1; then
      echo "  [FAIL-CRYPTO] roundtrip failed for [$name]"
      fail=$((fail+1))
    else
      printf "  [OK-RT] %-14s roundtrip OK (non-deterministic by design: random IV)\n" "$name"
    fi
  done
  echo ""
  echo "Bit-exact verify: $pass ok, $fail failed ($skip_crypto crypto cases roundtrip-only)"
  [ "$fail" -eq 0 ]
}

case "${1:-}" in
  --capture)
    echo "=== Capturing reference archives ==="
    capture
    ;;
  --verify)
    echo "=== Verifying bit-exact parity vs reference ==="
    verify
    ;;
  *)
    cat <<'USAGE'
Usage: ./tests/test_bitexact.sh --capture | --verify

  --capture   Capture reference archives using the CURRENT BINARY.
              Only run on a validated commit (make test + test-win64).
  --verify    Recreate the same archives with the current binary and
              compare bit-for-bit. Exit 0 = zero divergence.
USAGE
    exit 1
    ;;
esac
