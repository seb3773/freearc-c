#!/bin/sh
# Two-stage profile-guided build of the extractor (unarc).
#
#   ./pgo-build.sh <archive> [<archive>...]
#
# Stage 1 builds an instrumented decoder; stage 2 rebuilds it from scratch with
# the collected profile.  Each archive is decoded twice during training: `t`
# (decode + CRC verification) and `x` (decode + extraction, the real workload).
# The profile describes the code that was compiled, so regenerate it after any
# non-trivial decoder change; untrained codecs (MTF/AAC/Bra86/...) fall back to
# GCC's heuristics and may lose a little, which is why the training set should
# cover the formats that matter for the target use.  -fprofile-use also enables
# -funroll-loops, so stage 2 disables it to keep loop layout close to the normal
# build.  The Tornado decoder is compiled without profile data entirely (see
# Makefile): GCC's PGO layout there trades 14% fewer instructions for 2.2x the
# branch misses, which is a net loss on real archives.
#
# The build runs in a copy of this directory under $TMPDIR, so the source tree
# never receives instrumented objects or .gcda files.  The result replaces
# src/unarc unless PGO_OUT is set.  Parallelism: JOBS=n (default: all CPUs).
set -eu

src=$(cd "$(dirname "$0")" && pwd)

if [ $# -eq 0 ]; then
  sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'
  exit 2
fi

for a in "$@"; do
  [ -r "$a" ] || { echo "pgo-build: cannot read archive: $a" >&2; exit 1; }
done

out=${PGO_OUT:-$src/unarc}
jobs=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}
tmp=$(mktemp -d "${TMPDIR:-/tmp}/arc-pgo.XXXXXX")
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

echo "==> copying sources to $tmp"
( cd "$src" && tar cf - --exclude=./dec --exclude=./enc \
      --exclude='./dec_*' --exclude='./enc_*' . ) | ( cd "$tmp" && tar xf - )
( cd "$tmp" && make clean >/dev/null )

echo "==> stage 1: instrumented build (-fprofile-generate)"
make -C "$tmp" -j"$jobs" unarc STRIP_CMD=true \
     PGO_FLAGS="-fprofile-generate=$tmp/pgo -fprofile-update=atomic" \
     >"$tmp/stage1.log" 2>&1 || {
  echo "pgo-build: stage 1 failed" >&2; tail -20 "$tmp/stage1.log" >&2; exit 1; }

mkdir -p "$tmp/x"
for a in "$@"; do
  echo "==> training on $a"
  "$tmp/unarc" t "$a" >/dev/null 2>&1
  ( cd "$tmp/x" && "$tmp/unarc" x -o+ "$a" >/dev/null 2>&1 )
done

echo "==> stage 2: optimized build (-fprofile-use)"
( cd "$tmp" && make clean >/dev/null )
make -C "$tmp" -j"$jobs" unarc \
     PGO_FLAGS="-fprofile-use=$tmp/pgo -fprofile-correction -Wno-missing-profile -fno-unroll-loops" \
     >"$tmp/stage2.log" 2>&1 || {
  echo "pgo-build: stage 2 failed" >&2; tail -20 "$tmp/stage2.log" >&2; exit 1; }

cp -f "$tmp/unarc" "$out"
echo "==> profile: $(find "$tmp/pgo" -name '*.gcda' | wc -l) data files, $(du -sh "$tmp/pgo" | cut -f1)"
echo "==> wrote $out ($(wc -c <"$out") bytes)"
echo "==> verifying output on $1"
"$out" t "$1" >/dev/null
echo "    All OK"
