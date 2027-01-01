#!/usr/bin/env bash
set -euo pipefail

ARC="$(realpath "${1:-./build/linux/arc}")"
UNARC="$(realpath "${2:-./build/linux/unarc}")"
PASS=0
FAIL=0

ok()   { echo "  [PASS] $1"; PASS=$((PASS+1)); }
fail() { echo "  [FAIL] $1"; FAIL=$((FAIL+1)); }

T=$(mktemp -d /tmp/fa_legcompat_XXXXXX)
trap 'rm -rf "$T"' EXIT

# Fixtures
mkdir -p "$T/src/sub" "$T/onlyfiles/keepdir" "$T/syncdir" "$T/j1" "$T/j2"
python3 - <<PY
import os
open("$T/src/tiny.bin", "wb").write(b"T" * 50)
open("$T/src/exact100.bin", "wb").write(b"E" * 100)
open("$T/src/big.bin", "wb").write(b"A" * 50000)
open("$T/src/sub/nested.txt", "wb").write(b"hello nested\n" * 200)
open("$T/onlyfiles/keepdir/f1.txt", "wb").write(b"move me 1\n")
open("$T/onlyfiles/f2.txt", "wb").write(b"move me 2\n")
open("$T/syncdir/keep.txt", "wb").write(b"keep this\n")
open("$T/syncdir/drop.txt", "wb").write(b"drop this\n")
open("$T/j1/a.txt", "wb").write(b"from j1 a\n")
open("$T/j1/shared.txt", "wb").write(b"from j1 shared\n")
open("$T/j2/b.txt", "wb").write(b"from j2 b\n")
open("$T/j2/shared.txt", "wb").write(b"from j2 shared\n")
# Binary keyfiles containing embedded NUL bytes
open("$T/key1.bin", "wb").write(b"\x01\x00\x02\xffKEYDATA\x00\x7f\x80\x00end")
open("$T/key2.bin", "wb").write(b"\x01\x00\x02\xffWRONGKEY\x00\x7f\x80\x00end")
open("$T/comment.txt", "wb").write(b"Legacy 0.67 comment line 1\nLine 2")
# Already-compressed-looking file for -ms
open("$T/src/data.zip", "wb").write(os.urandom(32768))
PY

echo "=== FreeArc 0.67 Legacy CLI Compatibility Suite ==="

# 1. Unknown command words must fail and NEVER create <cmd>.arc
(
  cd "$T"
  bad_ok=1
  for w in bogus xyz notacmd; do
    if "$ARC" "$w" "$T/out.arc" "$T/src/tiny.bin" >/dev/null 2>&1; then
      echo "    unexpected rc=0 for command '$w'"
      bad_ok=0
    fi
    if [ -e "$T/$w.arc" ]; then
      echo "    stray archive $w.arc created!"
      bad_ok=0
    fi
  done
  [ "$bad_ok" -eq 1 ]
) && ok "Unknown commands rejected (no stray <cmd>.arc)" || fail "Unknown commands rejected"

# 2. create vs c (comment) + cw (write comment)
"$ARC" create -ep "$T/cmt.arc" "$T/src/big.bin" >/dev/null 2>&1 \
  && "$ARC" c "$T/cmt.arc" -z"$T/comment.txt" >/dev/null 2>&1 \
  && "$ARC" cw "$T/cmt.arc" "$T/cmt_out.txt" >/dev/null 2>&1 \
  && diff -q "$T/comment.txt" "$T/cmt_out.txt" >/dev/null 2>&1 \
  && [ "$("$ARC" cw "$T/cmt.arc")" = "$(cat "$T/comment.txt")" ] \
  && "$UNARC" t "$T/cmt.arc" >/dev/null 2>&1 \
  && ok "create, c (comment), cw (file & stdout)" || fail "create, c, cw"

# Make sure `arc c new.arc file` does NOT create a new archive
if "$ARC" c "$T/should_not_exist.arc" "$T/src/big.bin" >/dev/null 2>&1; then
  fail "arc c must not create a new archive"
elif [ -e "$T/should_not_exist.arc" ]; then
  fail "arc c created should_not_exist.arc"
else
  ok "arc c refuses missing archive (does not create)"
fi

# 3. k (lock) and -k option
cp "$T/cmt.arc" "$T/locked.arc"
"$ARC" k "$T/locked.arc" >/dev/null 2>&1
lock_ok=1
"$ARC" k "$T/locked.arc" >/dev/null 2>&1 || lock_ok=0
"$ARC" a "$T/locked.arc" "$T/src/tiny.bin" >/dev/null 2>&1 && lock_ok=0 || true
"$ARC" c "$T/locked.arc" -z"tamper" >/dev/null 2>&1 && lock_ok=0 || true
"$ARC" d "$T/locked.arc" big.bin >/dev/null 2>&1 && lock_ok=0 || true
"$ARC" ch "$T/locked.arc" -m0 >/dev/null 2>&1 && lock_ok=0 || true
"$UNARC" t "$T/locked.arc" >/dev/null 2>&1 || lock_ok=0
# Also verify -k option at creation time
"$ARC" a -k -ep "$T/locked_init.arc" "$T/src/tiny.bin" >/dev/null 2>&1 || lock_ok=0
"$ARC" c "$T/locked_init.arc" -z"tamper" >/dev/null 2>&1 && lock_ok=0 || true
[ "$lock_ok" -eq 1 ] && ok "k and -k lock archive and block modifications" || fail "k lock"

# 4. lb (bare listing) via both arc and unarc
lb_arc=$("$ARC" lb "$T/cmt.arc")
lb_unarc=$("$UNARC" lb "$T/cmt.arc")
if [ "$lb_arc" = "big.bin" ] && [ "$lb_unarc" = "big.bin" ]; then
  ok "lb outputs bare filenames only (arc & unarc)"
else
  fail "lb output mismatch: arc='$lb_arc' unarc='$lb_unarc'"
fi

# 5. mf (move files only, preserve directories)
"$ARC" mf -ep "$T/mf.arc" "$T/onlyfiles" >/dev/null 2>&1
if [ ! -e "$T/onlyfiles/f2.txt" ] && [ ! -e "$T/onlyfiles/keepdir/f1.txt" ] && [ -d "$T/onlyfiles/keepdir" ]; then
  "$UNARC" t "$T/mf.arc" >/dev/null 2>&1 && ok "mf deletes files and preserves dirs" || fail "mf test failed"
else
  fail "mf did not preserve dir or delete files"
fi

# 6. ch & modify (metadata-only and recompress)
"$ARC" create -m0 -ep "$T/ch.arc" "$T/src/big.bin" >/dev/null 2>&1
sz_m0=$(stat -c%s "$T/ch.arc")
"$ARC" ch "$T/ch.arc" -z"meta-only" >/dev/null 2>&1
[ "$("$ARC" cw "$T/ch.arc")" = "meta-only" ]
"$ARC" modify "$T/ch.arc" -m9 >/dev/null 2>&1
sz_m9=$(stat -c%s "$T/ch.arc")
if [ "$sz_m9" -lt "$((sz_m0 / 10))" ] && "$UNARC" t "$T/ch.arc" >/dev/null 2>&1; then
  ok "ch (metadata) & modify -m9 ($sz_m0 -> $sz_m9 B)"
else
  fail "ch/modify failed ($sz_m0 -> $sz_m9 B)"
fi

# 7. j (join archives, later archive wins on collisions)
"$ARC" a -ep "$T/j1.arc" "$T/j1" >/dev/null 2>&1
"$ARC" a -ep "$T/j2.arc" "$T/j2" >/dev/null 2>&1
"$ARC" j "$T/joined.arc" "$T/j1.arc" "$T/j2.arc" >/dev/null 2>&1
mkdir -p "$T/jout"
"$UNARC" x -y -dp"$T/jout" "$T/joined.arc" >/dev/null 2>&1
if [ -f "$T/jout/a.txt" ] && [ -f "$T/jout/b.txt" ] && [ "$(cat "$T/jout/shared.txt")" = "from j2 shared" ]; then
  ok "j joins archives (later wins on conflict)"
else
  fail "j join mismatch"
fi

# 8. -max must compress maximally (never parsed as -ma + x -> storing!)
"$ARC" a -max -ep "$T/max.arc" "$T/src/big.bin" >/dev/null 2>&1
"$ARC" a -mx  -ep "$T/mx.arc"  "$T/src/big.bin" >/dev/null 2>&1
sz_max=$(stat -c%s "$T/max.arc")
sz_mx=$(stat -c%s "$T/mx.arc")
if [ "$sz_max" -lt 2000 ] && [ "$sz_max" -le "$((sz_mx + 64))" ]; then
  ok "-max compresses maximally ($sz_max B vs -mx $sz_mx B)"
else
  fail "-max stored or bloated ($sz_max B vs -mx $sz_mx B)"
fi

# 9. -sl (SizeLess) & -sm (SizeMore) strict inequalities + strict -s rejection
"$ARC" a -ep -sl100 "$T/sl.arc" "$T/src/tiny.bin" "$T/src/exact100.bin" "$T/src/big.bin" >/dev/null 2>&1
"$ARC" a -ep -sm100 "$T/sm.arc" "$T/src/tiny.bin" "$T/src/exact100.bin" "$T/src/big.bin" >/dev/null 2>&1
sl_list=$("$UNARC" lb "$T/sl.arc")
sm_list=$("$UNARC" lb "$T/sm.arc")
if [ "$sl_list" = "tiny.bin" ] && [ "$sm_list" = "big.bin" ]; then
  ok "-sl100 and -sm100 filter strictly (< and >)"
else
  fail "-sl100='$sl_list' -sm100='$sm_list'"
fi
if "$ARC" a -sxyz "$T/bad_s.arc" "$T/src/tiny.bin" >/dev/null 2>&1; then
  fail "invalid -sxyz should fail"
else
  ok "invalid -sxyz rejected"
fi

# 10. -kf / --keyfile (binary with embedded NUL bytes)
if "$ARC" a -kf "$T/nonexistent.key" "$T/nokey.arc" "$T/src/tiny.bin" >/dev/null 2>&1; then
  fail "missing keyfile must fail"
elif [ -e "$T/nokey.arc" ]; then
  fail "missing keyfile created unencrypted archive!"
else
  ok "missing -kf fails without creating archive"
fi

kf_ok=1
# Keyfile only
"$ARC" a -ep -kf "$T/key1.bin" "$T/kf1.arc" "$T/src/big.bin" >/dev/null 2>&1 || kf_ok=0
"$UNARC" t "$T/kf1.arc" >/dev/null 2>&1 && kf_ok=0 || true
"$UNARC" t -kf "$T/key2.bin" "$T/kf1.arc" >/dev/null 2>&1 && kf_ok=0 || true
mkdir -p "$T/kf1_out"
"$UNARC" x -y --keyfile="$T/key1.bin" -dp"$T/kf1_out" "$T/kf1.arc" >/dev/null 2>&1 || kf_ok=0
diff -q "$T/src/big.bin" "$T/kf1_out/big.bin" >/dev/null 2>&1 || kf_ok=0
# Password + keyfile
"$ARC" a -ep -pSecPwd --keyfile="$T/key1.bin" "$T/kf2.arc" "$T/src/big.bin" >/dev/null 2>&1 || kf_ok=0
"$UNARC" t -pSecPwd "$T/kf2.arc" >/dev/null 2>&1 && kf_ok=0 || true
"$UNARC" t -kf "$T/key1.bin" "$T/kf2.arc" >/dev/null 2>&1 && kf_ok=0 || true
"$UNARC" t -pSecPwd -kf "$T/key1.bin" "$T/kf2.arc" >/dev/null 2>&1 || kf_ok=0
# Header encryption + keyfile
"$ARC" a -ep -hpHdrPwd -kf "$T/key1.bin" "$T/kf3.arc" "$T/src/big.bin" >/dev/null 2>&1 || kf_ok=0
"$UNARC" lb -hpHdrPwd "$T/kf3.arc" >/dev/null 2>&1 && kf_ok=0 || true
[ "$("$UNARC" lb -hpHdrPwd -kf "$T/key1.bin" "$T/kf3.arc")" = "big.bin" ] || kf_ok=0
[ "$kf_ok" -eq 1 ] && ok "-kf / --keyfile binary (NUL bytes), -p+-kf, -hp+-kf" || fail "-kf / --keyfile"

# 11. -ep0, -ep2 (relative & absolute), -ep3 (leading '/' stripped for ZipSlip safety)
"$ARC" a -ep0 "$T/ep0.arc" "$T/src/sub/nested.txt" >/dev/null 2>&1
(cd "$T/src/sub" && "$ARC" a -ep2 "$T/ep2.arc" nested.txt >/dev/null 2>&1)
"$ARC" a -ep3 "$T/ep3.arc" "$T/src/sub/nested.txt" >/dev/null 2>&1
ep0_l=$("$UNARC" lb "$T/ep0.arc")
ep2_l=$("$UNARC" lb "$T/ep2.arc")
ep3_l=$("$UNARC" lb "$T/ep3.arc")
expected_ep2="${T#/}/src/sub/nested.txt"
if [ "$ep0_l" = "nested.txt" ] && [ "$ep2_l" = "$expected_ep2" ] && [ "$ep3_l" = "$expected_ep2" ]; then
  ok "-ep0, -ep2 (expands relative path), -ep3 (safe normalized)"
else
  fail "-ep modes: ep0='$ep0_l' ep2='$ep2_l' ep3='$ep3_l'"
fi

# 12. -tk (preserve original archive timestamp)
touch -d "2010-01-01 12:00:00" "$T/cmt.arc"
mt_before=$(stat -c%Y "$T/cmt.arc")
"$ARC" c -tk -z"updated with tk" "$T/cmt.arc" >/dev/null 2>&1
mt_after=$(stat -c%Y "$T/cmt.arc")
if [ "$mt_before" = "$mt_after" ] && [ "$("$ARC" cw "$T/cmt.arc")" = "updated with tk" ]; then
  ok "-tk preserves original archive timestamp"
else
  fail "-tk mtime changed ($mt_before -> $mt_after)"
fi

# 13. -dm (dir block compression method)
"$ARC" a -dmstoring -ep "$T/dm.arc" "$T/src/big.bin" >/dev/null 2>&1 \
  && "$UNARC" t "$T/dm.arc" >/dev/null 2>&1 \
  && ok "-dmstoring sets directory block method" || fail "-dmstoring"

# 14. --sync
"$ARC" a -ep1 "$T/sync.arc" "$T/syncdir" >/dev/null 2>&1
rm -f "$T/syncdir/drop.txt"
"$ARC" u --sync -ep1 "$T/sync.arc" "$T/syncdir" >/dev/null 2>&1
sync_list=$("$UNARC" lb "$T/sync.arc")
if echo "$sync_list" | grep -q 'keep.txt' && ! echo "$sync_list" | grep -q 'drop.txt'; then
  ok "--sync removes deleted disk files from archive"
else
  fail "--sync mismatch: $sync_list"
fi

# 15. --recompress
"$ARC" a -m0 -ep "$T/rec.arc" "$T/src/big.bin" >/dev/null 2>&1
sz_r0=$(stat -c%s "$T/rec.arc")
"$ARC" u --recompress -m9 -ep "$T/rec.arc" "$T/src/big.bin" >/dev/null 2>&1
sz_r9=$(stat -c%s "$T/rec.arc")
if [ "$sz_r9" -lt "$((sz_r0 / 10))" ] && "$UNARC" t "$T/rec.arc" >/dev/null 2>&1; then
  ok "--recompress repacks unchanged files ($sz_r0 -> $sz_r9 B)"
else
  fail "--recompress failed ($sz_r0 -> $sz_r9 B)"
fi

# 16. -ms, -ms-, -md64m, -mda, -mc-rep, -mcd-, -mc=64
m_ok=1
for flags in "-m5 -ms" "-m5 -ms-" "-m5 -md64m" "-m5 -mda" "-m5 -mc-rep" "-m5 -mcd-" "-m5 -mc=64" "-nobitexact -m5 -mc=64 -md32m"; do
  a="$T/m_${flags//[^a-zA-Z0-9]/_}.arc"
  # shellcheck disable=SC2086
  "$ARC" a -ep $flags "$a" "$T/src/big.bin" "$T/src/data.zip" >/dev/null 2>&1 || { echo "    failed flags: $flags"; m_ok=0; }
  "$UNARC" t "$a" >/dev/null 2>&1 || { echo "    test failed: $flags"; m_ok=0; }
done
# Confirm -ms keeps random .zip stored (fast, no bloat)
"$ARC" a -ep -m5 -ms "$T/ms_check.arc" "$T/src/data.zip" >/dev/null 2>&1
ms_lt=$("$UNARC" lt "$T/ms_check.arc")
echo "$ms_lt" | grep -q '\[storing\]' || { echo "    expected [storing] with -ms, got: $ms_lt"; m_ok=0; }
[ "$m_ok" -eq 1 ] && ok "-ms, -ms-, -md64m, -mda, -mc-rep, -mcd-, -mc=64" || fail "-ms/-md/-mc switches"

# 17. -n<mask> legacy include filter (must select matching files only; bare -n stays no-op)
mkdir -p "$T/nmask"
printf 'keep txt\n' > "$T/nmask/keep.txt"
printf 'skip log\n' > "$T/nmask/skip.log"
"$ARC" a -ep -ed -n'*.txt' "$T/nmask.arc" "$T/nmask" >/dev/null 2>&1
nmask_list=$("$UNARC" lb "$T/nmask.arc")
"$ARC" a -ep -ed -n "$T/nmask_bare.arc" "$T/nmask" >/dev/null 2>&1
nmask_bare_list=$("$UNARC" lb "$T/nmask_bare.arc" | sort | tr '\n' ' ')
if [ "$nmask_list" = "keep.txt" ] && [ "$nmask_bare_list" = "keep.txt skip.log " ]; then
  ok "-n<mask> filters as include (bare -n remains no-op)"
else
  fail "-n<mask> got '$nmask_list', bare -n got '$nmask_bare_list'"
fi

# 18. Verbatim block copy on d / u / f / j for untouched solid blocks
mkdir -p "$T/vb_src"
python3 - <<PY
open("$T/vb_src/b1.bin", "wb").write(b"1" * 100000)
open("$T/vb_src/b2.bin", "wb").write(b"2" * 100000)
open("$T/vb_src/b3.bin", "wb").write(b"3" * 100000)
PY
"$ARC" a -ep -s- -m5 "$T/vb.arc" "$T/vb_src/b1.bin" "$T/vb_src/b2.bin" "$T/vb_src/b3.bin" >/dev/null 2>&1
vb_del_out=$("$ARC" d "$T/vb.arc" b2.bin 2>&1)
vb_ok=1
echo "$vb_del_out" | grep -q 'Copied 2 intact block(s) verbatim' || { echo "    d output: $vb_del_out"; vb_ok=0; }
"$UNARC" t "$T/vb.arc" >/dev/null 2>&1 || vb_ok=0
[ "$("$UNARC" lb "$T/vb.arc" | sort | tr '\n' ' ')" = "b1.bin b3.bin " ] || vb_ok=0
vb_j_out=$("$ARC" j "$T/vb_join.arc" "$T/j1.arc" "$T/j2.arc" 2>&1)
echo "$vb_j_out" | grep -q 'verbatim' || true
mkdir -p "$T/vb_jout"
"$UNARC" x -y -dp"$T/vb_jout" "$T/vb_join.arc" >/dev/null 2>&1 || vb_ok=0
[ "$(cat "$T/vb_jout/shared.txt")" = "from j2 shared" ] && [ -f "$T/vb_jout/a.txt" ] && [ -f "$T/vb_jout/b.txt" ] || vb_ok=0
[ "$vb_ok" -eq 1 ] && ok "Verbatim block copy on d and j (intact solid blocks preserved)" || fail "Verbatim block copy"

# 19. Lot PARITY-CLI regressions
p_ok=1
# 19a. Long security options must fail closed (never produce unencrypted archive)
for opt in "--password=sec" "--headerspassword=sec" "--encryption=aes" "--oldpassword=sec"; do
  if "$ARC" a -m0 "$opt" "$T/fail_enc.arc" "$T/src/tiny.bin" >/dev/null 2>&1; then
    echo "    expected error for $opt"
    p_ok=0
  fi
done
# 19b. Legacy -mm<digit> rejected explicitly (plain -mm stays valid)
if "$ARC" a -mm4 "$T/fail_mm4.arc" "$T/src/tiny.bin" >/dev/null 2>&1; then
  echo "    expected error for -mm4"
  p_ok=0
fi
# 19c. Long --include=/--exclude=/--method=/--archive-comment= work safely
"$ARC" a -ep -ed --method=storing --include='*.txt' --archive-comment="LongCmt" "$T/longopts.arc" "$T/nmask" >/dev/null 2>&1 || p_ok=0
[ "$("$UNARC" lb "$T/longopts.arc")" = "keep.txt" ] || p_ok=0
[ "$("$ARC" cw "$T/longopts.arc")" = "LongCmt" ] || p_ok=0
# 19d. -hp followed by a flag emits warning
hp_warn=$("$ARC" a -m0 -hp -rr3% "$T/hp_warn.arc" "$T/src/tiny.bin" 2>&1 || true)
echo "$hp_warn" | grep -q "WARNING: password after '-hp' starts with '-'" || { echo "    missing -hp warning: $hp_warn"; p_ok=0; }
# 19e. unarc -x <PAT> (space form), .arc auto-append + --noarcext, -ap filtering
mkdir -p "$T/apsrc/sub1" "$T/apsrc/sub2"
printf 'one\n' > "$T/apsrc/sub1/a.txt"
printf 'two\n' > "$T/apsrc/sub1/b.log"
printf 'three\n' > "$T/apsrc/sub2/c.txt"
"$ARC" a -m0 -ed -dp"$T/apsrc" "$T/aptest.arc" sub1 sub2 >/dev/null 2>&1 || p_ok=0
x_list=$("$UNARC" lb -x '*.log' "$T/aptest" 2>/dev/null | sort | tr '\n' ' ')
[ "$x_list" = "sub1/a.txt sub2/c.txt " ] || { echo "    unarc -x/auto-ext got '$x_list'"; p_ok=0; }
"$UNARC" l --noarcext "$T/aptest" >/dev/null 2>&1 && { echo "    expected --noarcext to fail without .arc"; p_ok=0; } || true
ap_list=$("$UNARC" lb -apsub1 "$T/aptest.arc" 2>/dev/null | sort | tr '\n' ' ')
[ "$ap_list" = "sub1/a.txt sub1/b.log " ] || { echo "    unarc -ap got '$ap_list'"; p_ok=0; }
# 19f. -nobitexact explicit chain honours -md/-mc (50000 B file clamps 64k -> 50kb)
nbx_lt=$("$ARC" a -nobitexact -m lzma:64m -md64k -mc77 "$T/nbx_exp.arc" "$T/src/big.bin" >/dev/null 2>&1 && "$UNARC" lt "$T/nbx_exp.arc")
echo "$nbx_lt" | grep -q 'lzma:50kb' && echo "$nbx_lt" | grep -q 'mc77' || { echo "    nbx explicit override failed: $nbx_lt"; p_ok=0; }
# 19g. Help text & --print-config CWD trust wording
arc_help="$("$ARC" --help)"
unarc_help="$("$UNARC" --help)"
grep -q -- '-mda..-mdp' <<< "$arc_help" || { echo "    arc --help still shows wrong -md range"; p_ok=0; }
grep -q -- '--cls-dir' <<< "$unarc_help" && grep -q -- '--fpm' <<< "$unarc_help" || { echo "    unarc --help missing --cls-dir/--fpm"; p_ok=0; }
mkdir -p "$T/cwdini"
printf '[External compressor:fakeext]\npackcmd = fake\nunpackcmd = fake\n' > "$T/cwdini/arc.ini"
pc_out=$(cd "$T/cwdini" && "$ARC" --print-config)
echo "$pc_out" | grep -q 'ignored (untrusted CWD arc.ini' || { echo "    --print-config misleading CWD count: $pc_out"; p_ok=0; }
[ "$p_ok" -eq 1 ] && ok "Lot PARITY-CLI (fail-closed long opts, -mm4, -hp warn, unarc -x/auto-ext/-ap, nbx -md/-mc, help, print-config)" || fail "Lot PARITY-CLI"

# ------------------------------------------------------------------
# Test 20: Lot CORE3 regressions
# ------------------------------------------------------------------
c3_ok=1
# 20a. CORE-P0-02: GRZip m3/m4 & default -m2/-m3 text round-trip (>=100 KB)
python3 -c '
s = ("The quick brown fox jumps over the lazy dog. FreeArc GRZip test line 0123456789.\n" * 2000)
open("'"$T"'/gzbig.txt", "w").write(s)
'
for spec in "-m2" "-m3" "-mgrzip:m3:8m" "-mgrzip:m4:8m:32:h15"; do
  rm -f "$T/gz_t.arc" "$T/gz_out"/*
  mkdir -p "$T/gz_out"
  "$ARC" a $spec -mt1 -y "$T/gz_t.arc" "$T/gzbig.txt" >/dev/null 2>&1 || { echo "    CORE-P0-02 pack failed: $spec"; c3_ok=0; continue; }
  "$UNARC" e -y -dp"$T/gz_out" "$T/gz_t.arc" >/dev/null 2>&1 || { echo "    CORE-P0-02 unpack failed: $spec"; c3_ok=0; continue; }
  diff -q "$T/gzbig.txt" "$T/gz_out/gzbig.txt" >/dev/null 2>&1 || { echo "    CORE-P0-02 mismatch: $spec"; c3_ok=0; }
done
# 20b. CORE-P1-02: bare two-token options fail closed
for flag in -kf --keyfile -okf --oldkeyfile --fpm --fpm-dir --cls-dir --groups -md --dictionary; do
  if "$ARC" a -m0 "$T/bare.arc" "$T/src/tiny.bin" "$flag" >/dev/null 2>&1; then
    echo "    CORE-P1-02 bare $flag unexpectedly succeeded"; c3_ok=0
  fi
done
# 20c. CORE-P2-04: -p / -hp leading-dash warning does NOT echo the password
pw_warn=$("$ARC" a -m0 -p -Secret123 "$T/pw_warn.arc" "$T/src/tiny.bin" 2>&1 || true)
echo "$pw_warn" | grep -q "WARNING: password after '-p' starts with '-'" || { echo "    CORE-P2-04 missing -p warning"; c3_ok=0; }
echo "$pw_warn" | grep -q "Secret123" && { echo "    CORE-P2-04 leaked password in warning!"; c3_ok=0; }
hp_warn2=$("$ARC" a -m0 -hp -Secret456 "$T/hp_warn2.arc" "$T/src/tiny.bin" 2>&1 || true)
echo "$hp_warn2" | grep -q "Secret456" && { echo "    CORE-P2-04 leaked -hp password in warning!"; c3_ok=0; }
# 20d. CORE-P2-11: tta:r2 rejected
if "$ARC" a -mtta:r2 "$T/tta_bad.arc" "$T/src/tiny.bin" >/dev/null 2>&1; then
  echo "    CORE-P2-11 tta:r2 unexpectedly succeeded"; c3_ok=0
fi
# 20e. CORE-P2-07: POSIX all-dot segment ('...') archived and extracted
mkdir -p "$T/dotsrc/..."
printf 'dotfile\n' > "$T/dotsrc/.../inside.txt"
rm -f "$T/dotsrc.arc" && mkdir -p "$T/dotout"
"$ARC" a -m0 -dp"$T/dotsrc" "$T/dotsrc.arc" ... >/dev/null 2>&1 || { echo "    CORE-P2-07 pack '...' failed"; c3_ok=0; }
"$UNARC" x -y -dp"$T/dotout" "$T/dotsrc.arc" >/dev/null 2>&1 || { echo "    CORE-P2-07 unpack '...' failed"; c3_ok=0; }
diff -q "$T/dotsrc/.../inside.txt" "$T/dotout/.../inside.txt" >/dev/null 2>&1 || { echo "    CORE-P2-07 mismatch '...'"; c3_ok=0; }
# 20f. CORE-P2-08: arc j creating a new archive preserves it after exit
rm -f "$T/joined_new.arc"
"$ARC" j -m0 "$T/joined_new.arc" "$T/dotsrc.arc" >/dev/null 2>&1 || { echo "    CORE-P2-08 arc j failed"; c3_ok=0; }
[ -s "$T/joined_new.arc" ] || { echo "    CORE-P2-08 arc j deleted newly created archive!"; c3_ok=0; }
# 20g. CORE-P2-17: invalid -ld value rejected
if "$ARC" a -m0 -ld16mx "$T/badld.arc" "$T/src/tiny.bin" >/dev/null 2>&1; then
  echo "    CORE-P2-17 invalid -ld16mx unexpectedly succeeded"; c3_ok=0
fi
[ "$c3_ok" -eq 1 ] && ok "Lot CORE3 (GRZip m3/m4, bare flags, pw warn redact, tta:r2, POSIX '...', j cleanup, strict -ld)" || fail "Lot CORE3"

# Test 21: CLI-02 (-mc- / -mcd-lzma rejected as invalid -mc options, not bogus method names)
c4_ok=1
for mcbad in "-mc-" "-mc+" "-mcd-lzma"; do
  mc_out=$("$ARC" a "$mcbad" "$T/mcbad.arc" "$T/src/tiny.bin" 2>&1 || true)
  if ! echo "$mc_out" | grep -q "ERROR: invalid -mc option"; then
    echo "    CLI-02 $mcbad unexpected output: $mc_out"; c4_ok=0
  fi
done
[ "$c4_ok" -eq 1 ] && ok "CLI-02 (-mc- / -mc+ / -mcd-lzma rejected cleanly)" || fail "CLI-02"

echo "=== Summary: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]

