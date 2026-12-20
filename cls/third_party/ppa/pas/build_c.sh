#!/bin/sh
# The C part of PPA as objects for FreePascal to link: layer 5's pixel loop
# (ppamodelc.c, {$L ppamodelc.o} in ppamodel.pas; ppafastc.c, the fast one) and layer 2b's
# longest_match (ppazlibc.c, in ppazlib.pas), libdeflate's compressor
# (ppaldfc.c over vendor/libdeflate, in ppalibdeflate.pas), zopfli's
# (ppazopc.c over vendor/zopfli, in ppazopfli.pas), zlib-ng's (ppazngc.c over
# vendor/zlib-ng, in ppazlibng.pas), and PJA's
# (vendor/pja, built by its own build_c.sh), found through -Fo<dir>. As PJA's pas/build_c.sh.
#
#   pas/build_c.sh <out dir> [extra C flags]
#
# CC picks the compiler (cc by default): gcc or clang, native or a cross
# compiler (x86_64-w64-mingw32-gcc, i686-w64-mingw32-gcc, "gcc -m32").
#
# The object calls no library and needs no runtime: no stack protector, no
# loop turned into memset (gcc's -fno-tree-loop-distribute-patterns, clang's
# -fno-builtin), no position-independent code where the
# executable is not (32-bit x86). -fwrapv and -ffp-contract=off keep the
# arithmetic the same everywhere.
set -eu
OUT=${1:?usage: build_c.sh <out dir> [extra C flags]}
shift
HERE=$(cd "$(dirname "$0")" && pwd)
CC=${CC:-cc}
FLAGS="-O3 -fwrapv -ffp-contract=off -fno-stack-protector"
if $CC --version 2>/dev/null | grep -qi clang; then
  FLAGS="$FLAGS -fno-builtin"
else
  FLAGS="$FLAGS -fno-tree-loop-distribute-patterns"
fi
case "$CC $*" in
  *-m32*|*i686*|*i386*) FLAGS="$FLAGS -fno-pic" ;;
esac
mkdir -p "$OUT"
for f in ppamodelc ppafastc ppastaticc ppazlibc ppapixc ppadeflatec ppacorrc ppaminizc ppasysc ppamemc; do
  # shellcheck disable=SC2086
  $CC $FLAGS "$@" -c "$HERE/$f.c" -o "$OUT/$f.o"
done
# libdeflate's compressor (vendor/libdeflate, unmodified) behind ppaldfc.c
# shellcheck disable=SC2086
$CC $FLAGS "$@" -I"$HERE/../vendor/libdeflate" -c "$HERE/ppaldfc.c" -o "$OUT/ppaldfc.o"
# zopfli's deflate (vendor/zopfli, unmodified) behind ppazopc.c: its doubles
# SSE2's on 32-bit x86 too (never x87's), so that every platform gives the
# same bits; a processor without SSE2 fails its calls cleanly
ZF=; case "$CC $*" in *-m32*|*i686*|*i386*|*i586*) ZF="-msse2 -mfpmath=sse" ;; esac
# shellcheck disable=SC2086
$CC $FLAGS "$@" $ZF -I"$HERE/../vendor/zopfli" -c "$HERE/ppazopc.c" -o "$OUT/ppazopc.o"
# zlib-ng's deflate (vendor/zlib-ng, unmodified) behind ppazngc.c: its
# generic C only (DISABLE_RUNTIME_CPU_DETECTION), each file its own object
# (zng_*.o; two of them define the same macros), every global name under
# PPA's prefix (ppazngmangle.h, included first); and the three headers
# zlib-ng's cmake writes from its templates, as it writes them with no
# symbol prefix (zng-gen/)
ZNG="$HERE/../vendor/zlib-ng"
mkdir -p "$OUT/zng-gen"
sed 's/@ZLIB_SYMBOL_PREFIX@//g' "$ZNG/zlib-ng.h.in" > "$OUT/zng-gen/zlib-ng.h"
cp "$ZNG/zconf-ng.h.in" "$OUT/zng-gen/zconf-ng.h"
cp "$ZNG/zlib_name_mangling.h.empty" "$OUT/zng-gen/zlib_name_mangling-ng.h"
ZNGF="-DDISABLE_RUNTIME_CPU_DETECTION -include $HERE/ppazngmangle.h -I$OUT/zng-gen -I$ZNG"
# x86-64 Windows: gcc reaches another object's data through a .refptr
# entry in a COMDAT section of each object, which FreePascal's internal
# linker drops as unused and then fails on (internal error 200603061);
# the small model reaches it directly (zlib-ng is the only C here that
# shares data between its objects)
case "$($CC -dumpmachine 2>/dev/null)" in x86_64-*mingw*|x86_64-*windows*) ZNGF="$ZNGF -mcmodel=small" ;; esac
for f in deflate deflate_fast deflate_huff deflate_medium deflate_quick deflate_rle deflate_slow deflate_stored \
         trees insert_string insert_string_roll adler32 zutil \
         arch/generic/adler32_c arch/generic/adler32_fold_c arch/generic/compare256_c arch/generic/slide_hash_c; do
  # shellcheck disable=SC2086
  $CC $FLAGS "$@" $ZNGF -c "$ZNG/$f.c" -o "$OUT/zng_$(basename "$f").o"
done
# shellcheck disable=SC2086
$CC $FLAGS "$@" $ZNGF -I"$HERE" -c "$HERE/ppazngc.c" -o "$OUT/ppazngc.o"
# PJA's C (vendor/pja: its version 7 model, for a JNG's JPEG), by its own script
CC=$CC sh "$HERE/../vendor/pja/pas/build_c.sh" "$OUT" "$@"
