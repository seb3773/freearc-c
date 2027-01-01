#!/usr/bin/env bash
# Adversarial archive & security regression suite for FreeArc-c (unarc CLI & libunarc.so).
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
ARC="${1:-$ROOT_DIR/build/linux/arc}"
UNARC="${2:-$ROOT_DIR/build/linux/unarc}"
LIBUNARC="${3:-$ROOT_DIR/build/linux/libunarc.so}"

T="$(mktemp -d /tmp/freearc_sec_test_XXXXXX)"
trap 'rm -rf "$T"' EXIT

PASS=0
FAIL=0

run_case() {
  local label="$1"
  shift
  if "$@"; then
    echo "  [PASS] $label"
    PASS=$((PASS + 1))
  else
    echo "  [FAIL] $label"
    FAIL=$((FAIL + 1))
  fi
}

cat > "$T/craft_arc.py" <<'PY'
import struct, sys, zlib

SIG = b"ArC\x01"
DATA_BLOCK, DIR_BLOCK, FOOTER_BLOCK = 2, 3, 4

def enc_int(v: int) -> bytes:
    if v < 0:
        return b"\xff" + struct.pack("<q", v)
    if v < (1 << 7):
        return bytes([(v << 1)])
    if v < (1 << 14):
        return struct.pack("<H", (v << 2) | 1)
    if v < (1 << 21):
        return struct.pack("<I", (v << 3) | 3)[:3]
    if v < (1 << 28):
        return struct.pack("<I", (v << 4) | 7)
    return b"\xff" + struct.pack("<Q", v)

def enc_str(s: bytes) -> bytes:
    return s + b"\x00"

def write_arc(out_path: str, data_chunks: list, entries: list, footer_tamper=None, raw_dir_override=None, modes=None, crc_overrides=None, sizes_override=None, compressor=b"storing"):
    # entries: list of (dir_bytes, name_bytes, payload_bytes, isdir, symlink_target_bytes)
    buf = bytearray()
    block_offsets = []
    block_sizes = []
    # 1 block per chunk or single solid block
    cur_pos = 0
    for chunk in data_chunks:
        block_offsets.append(len(buf))
        buf.extend(chunk)
        block_sizes.append(len(chunk))

    dir_pos = len(buf)
    if raw_dir_override is not None:
        dir_raw = raw_dir_override
    else:
        db = bytearray()
        nblk = len(data_chunks)
        db.extend(enc_int(nblk))
        # files per block: put all files in block 0 unless split evenly
        if nblk == 1:
            db.extend(enc_int(len(entries)))
        else:
            for bi in range(nblk):
                db.extend(enc_int(1 if bi < nblk - 1 else len(entries) - (nblk - 1)))
        for _ in range(nblk):
            db.extend(enc_str(compressor))
        for off in block_offsets:
            db.extend(enc_int(dir_pos - off))
        for bsz in block_sizes:
            db.extend(enc_int(bsz))

        dirs_list = []
        dir_map = {}
        dir_nums = []
        for d, _, _, _, _ in entries:
            if d not in dir_map:
                dir_map[d] = len(dirs_list)
                dirs_list.append(d)
            dir_nums.append(dir_map[d])

        db.extend(enc_int(len(dirs_list)))
        for d in dirs_list:
            db.extend(enc_str(d))
        for _, n, _, _, _ in entries:
            db.extend(enc_str(n))
        for dn in dir_nums:
            db.extend(enc_int(dn))
        for idx, (_, _, pay, _, _) in enumerate(entries):
            if sizes_override and idx in sizes_override:
                db.extend(b"\xff" + struct.pack("<Q", sizes_override[idx]))
            else:
                db.extend(enc_int(len(pay)))
        for _ in entries:
            db.extend(struct.pack("<I", 0))
        for _, _, _, isdir, _ in entries:
            db.extend(bytes([1 if isdir else 0]))
        for idx, (_, _, pay, _, _) in enumerate(entries):
            crc_val = crc_overrides[idx] if (crc_overrides and idx in crc_overrides) else (zlib.crc32(pay) & 0xFFFFFFFF)
            db.extend(struct.pack("<I", crc_val))

        if modes is not None:
            db.extend(enc_int(1))  # TAG_POSIX_MODE
            db.extend(enc_int(len(entries)))
            for m in modes:
                db.extend(struct.pack("<I", m))

        has_sym = any(sym is not None for _, _, _, _, sym in entries)
        if has_sym:
            db.extend(enc_int(2))  # TAG_SYMLINK
            db.extend(enc_int(len(entries)))
            for _, _, _, _, sym in entries:
                db.extend(enc_str(sym or b""))
        dir_raw = bytes(db)

    dir_crc = zlib.crc32(dir_raw) & 0xFFFFFFFF
    buf.extend(dir_raw)

    footer_pos = len(buf)
    fb = bytearray()
    fb.extend(enc_int(1))  # 1 control block (DIR_BLOCK)
    fb.extend(enc_int(DIR_BLOCK))
    fb.extend(enc_str(b"storing"))
    fb.extend(enc_int(footer_pos - dir_pos))
    fb.extend(enc_int(len(dir_raw)))
    fb.extend(enc_int(len(dir_raw)))
    fb.extend(struct.pack("<I", dir_crc))
    fb.append(0)  # arcLocked
    fb.extend(enc_int(0) if footer_tamper != "neg_cmt" else enc_int(-5))
    footer_raw = bytes(fb)
    footer_crc = zlib.crc32(footer_raw) & 0xFFFFFFFF
    buf.extend(footer_raw)

    descr_pos = len(buf)
    dl = bytearray()
    dl.extend(SIG)
    dl.extend(enc_int(FOOTER_BLOCK))
    dl.extend(enc_str(b"storing"))
    dl.extend(enc_int(len(footer_raw)))
    dl.extend(enc_int(descr_pos - footer_pos))
    dl.extend(struct.pack("<I", footer_crc))
    dl_crc = zlib.crc32(dl) & 0xFFFFFFFF
    buf.extend(dl)
    buf.extend(struct.pack("<I", dl_crc))
    with open(out_path, "wb") as f:
        f.write(buf)

mode = sys.argv[1]
out_arc = sys.argv[2]
if mode == "dotdot":
    p = b"pwned\n"
    write_arc(out_arc, [p], [(b"..", b"outside_dotdot.txt", p, False, None)])
elif mode == "dotdot_name":
    p = b"pwned\n"
    write_arc(out_arc, [p], [(b"", b"../outside_name.txt", p, False, None)])
elif mode == "abs":
    p = b"pwned\n"
    write_arc(out_arc, [p], [(b"/tmp", b"freearc_abs_evil.txt", p, False, None)])
elif mode == "drive":
    p = b"pwned\n"
    write_arc(out_arc, [p], [(b"C:", b"evil.txt", p, False, None)])
elif mode == "symlink_escape":
    sym_target = sys.argv[3].encode()
    p = b"pwned\n"
    write_arc(
        out_arc,
        [p],
        [
            (b"", b"sub", b"", False, sym_target),
            (b"sub", b"pwned.txt", p, False, None),
        ],
    )
elif mode == "symlink_preexisting":
    p = b"pwned\n"
    write_arc(out_arc, [p], [(b"", b"trap.txt", p, False, None)])
elif mode == "long_name":
    p = b"ok\n"
    write_arc(out_arc, [p], [(b"a" * 140000, b"b" * 140000, p, False, None)])
elif mode == "huge_count":
    db = enc_int(1) + enc_int(0x7fffffff) + enc_str(b"storing") + enc_int(10) + enc_int(1)
    write_arc(out_arc, [b"x"], [], raw_dir_override=db)
elif mode == "bad_dir_idx":
    p = b"x"
    db = (
        enc_int(1) + enc_int(1) + enc_str(b"storing") + enc_int(50) + enc_int(1)
        + enc_int(1) + enc_str(b"ok")
        + enc_str(b"f.txt") + enc_int(99) + enc_int(1) + struct.pack("<I", 0) + b"\x00"
        + struct.pack("<I", zlib.crc32(p) & 0xFFFFFFFF)
    )
    write_arc(out_arc, [p], [], raw_dir_override=db)
elif mode == "neg_cmt":
    p = b"ok\n"
    write_arc(out_arc, [p], [(b"", b"ok.txt", p, False, None)], footer_tamper="neg_cmt")
elif mode == "dotdot_space":
    p = b"pwned\n"
    write_arc(out_arc, [p], [(b".. ", b"outside_space.txt", p, False, None)])
elif mode == "dotdotdot":
    p = b"pwned\n"
    write_arc(out_arc, [p], [(b"...", b"outside_dots.txt", p, False, None)])
elif mode == "win_con":
    p = b"pwned\n"
    write_arc(out_arc, [p], [(b"", b"CON", p, False, None)])
elif mode == "repack_dotdot":
    p1, p2 = b"keep\n", b"drop\n"
    write_arc(out_arc, [p1 + p2], [
        (b"../evil_repack", b"pwned.txt", p1, False, None),
        (b"", b"drop.txt", p2, False, None),
    ])
elif mode == "repack_crc_bad":
    p1, p2 = b"CORRUPT!", b"drop"
    write_arc(out_arc, [p1 + p2], [
        (b"", b"keep.txt", p1, False, None),
        (b"", b"drop.txt", p2, False, None),
    ], crc_overrides={0: zlib.crc32(b"ORIGINAL") & 0xFFFFFFFF})
elif mode == "symlink_rel_escape":
    write_arc(out_arc, [b""], [(b"sub", b"badlink", b"", False, b"../../outside.txt")])
elif mode == "symlink_rel_contained":
    p = b"inside\n"
    write_arc(out_arc, [p], [
        (b"", b"target.txt", p, False, None),
        (b"sub", b"oklink", b"", False, b"../target.txt"),
    ])
elif mode == "suid_sgid":
    p = b"#!/bin/sh\necho ok\n"
    write_arc(out_arc, [p], [(b"", b"suid_bin", p, False, None)], modes=[0o106755])
elif mode == "neg_size":
    p = b"abc"
    write_arc(out_arc, [p], [(b"", b"bad.bin", p, False, None)], sizes_override={0: (1 << 64) - 1})
elif mode == "symlink_chain_fwd":
    write_arc(out_arc, [b""], [
        (b"d", b"sub", b"", False, b".."),
        (b"d", b"link", b"", False, b"sub/../../x"),
    ])
elif mode == "symlink_chain_rev":
    write_arc(out_arc, [b""], [
        (b"d", b"link", b"", False, b"sub/../../x"),
        (b"d", b"sub", b"", False, b".."),
    ])
elif mode == "symlink_loop":
    write_arc(out_arc, [b""], [
        (b"", b"a", b"", False, b"b"),
        (b"", b"b", b"", False, b"a"),
    ])
elif mode == "symlink_chain_ok":
    p = b"okdata"
    write_arc(out_arc, [p], [
        (b"a/c", b"file", p, False, None),
        (b"a/b", b"link", b"", False, b"../c/file"),
    ])
elif mode == "overlong_pct":
    p = b"hello"
    comp = sys.argv[3].encode() + b":" + b"a" * 150 + b"%"
    write_arc(out_arc, [p], [(b"", b"f.txt", p, False, None)], compressor=comp)
PY

echo "=== Hostile Archive & Security Tests ==="

# 1. Path traversal via '..' in dir and name (commands x and e)
python3 "$T/craft_arc.py" dotdot "$T/dotdot.arc"
mkdir -p "$T/case1/in"
! "$UNARC" x -o+ -dp"$T/case1/in" "$T/dotdot.arc" >/dev/null 2>&1 || return 1
run_case "Reject '../outside_dotdot.txt' traversal on x" test ! -e "$T/case1/outside_dotdot.txt"

python3 "$T/craft_arc.py" dotdot_name "$T/dotdot_name.arc"
mkdir -p "$T/case1e/in"
! "$UNARC" e -o+ -dp"$T/case1e/in" "$T/dotdot_name.arc" >/dev/null 2>&1 || return 1
run_case "Reject '../outside_name.txt' traversal on e" test ! -e "$T/case1e/outside_name.txt"

# 2. Reject absolute paths (if not rewritten cleanly) & ensure no outside write
python3 "$T/craft_arc.py" abs "$T/abs.arc"
mkdir -p "$T/case2/in"
rm -f /tmp/freearc_abs_evil.txt
if "$UNARC" x -o+ -dp"$T/case2/in" "$T/abs.arc" >/dev/null 2>&1; then
  false
fi
run_case "Reject '/tmp/freearc_abs_evil.txt' absolute entry" test ! -e /tmp/freearc_abs_evil.txt

# 3. Symlink escape (archive lays symlink -> outside_dir, then writes inside symlink)
mkdir -p "$T/outside_target" "$T/case3/in"
python3 "$T/craft_arc.py" symlink_escape "$T/sym_escape.arc" "$T/outside_target"
if "$UNARC" x -o+ -dp"$T/case3/in" "$T/sym_escape.arc" >/dev/null 2>&1; then
  false
fi
run_case "Block symlink parent directory escape" test ! -e "$T/outside_target/pwned.txt"

# 4. Pre-existing symlink overwrite target (O_NOFOLLOW + lstat guard)
mkdir -p "$T/case4"
echo "SAFE_ORIGINAL" > "$T/outside_victim.txt"
ln -s "$T/outside_victim.txt" "$T/case4/trap.txt"
python3 "$T/craft_arc.py" symlink_preexisting "$T/sym_pre.arc"
if "$UNARC" x -o+ -dp"$T/case4" "$T/sym_pre.arc" >/dev/null 2>&1; then
  false
fi
run_case "Refuse overwrite through pre-existing symlink" test "$(cat "$T/outside_victim.txt")" = "SAFE_ORIGINAL"

# 5. Oversized entry path (> 256 KiB buffer) -> graceful non-zero error, no crash
python3 "$T/craft_arc.py" long_name "$T/long_name.arc"
mkdir -p "$T/case5"
set +e
"$UNARC" x -o+ -dp"$T/case5" "$T/long_name.arc" >/dev/null 2>&1
rc_long=$?
set -e
run_case "Reject >256 KiB path cleanly without crash (rc=$rc_long)" test "$rc_long" -gt 0 -a "$rc_long" -lt 128

# 6. Malformed containers (0/3-byte files, huge count, bad dir_index, negative cmtlen)
: > "$T/empty.arc"
printf "ArC" > "$T/tiny3.arc"
python3 "$T/craft_arc.py" huge_count "$T/huge_count.arc"
python3 "$T/craft_arc.py" bad_dir_idx "$T/bad_dir_idx.arc"
python3 "$T/craft_arc.py" neg_cmt "$T/neg_cmt.arc"

for mfile in empty.arc tiny3.arc huge_count.arc bad_dir_idx.arc neg_cmt.arc; do
  set +e
  "$UNARC" t "$T/$mfile" >/dev/null 2>&1
  mrc=$?
  set -e
  run_case "Malformed container rejected cleanly ($mfile, rc=$mrc)" test "$mrc" -gt 0 -a "$mrc" -lt 128
done

# 7. Shared library (libunarc.so) rejects traversal & malformed containers without killing host
if [ -f "$LIBUNARC" ]; then
  PY_PRELOAD=""
  ASAN_SO="$(ldd "$LIBUNARC" 2>/dev/null | awk '/libasan\.so/{print $3; exit}')"
  if [ -z "$ASAN_SO" ] && command -v readelf >/dev/null 2>&1 && readelf -d "$LIBUNARC" 2>/dev/null | grep -q "libasan"; then
    ASAN_SO="$("${CXX:-g++}" -print-file-name=libasan.so)"
  fi
  if [ -n "$ASAN_SO" ] && [ -e "$ASAN_SO" ]; then
    PY_PRELOAD="$ASAN_SO"
  fi
  ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0}" LD_PRELOAD="${PY_PRELOAD}${LD_PRELOAD:+:$LD_PRELOAD}" python3 - "$LIBUNARC" "$T/dotdot.arc" "$T/sym_escape.arc" "$T/long_name.arc" "$T/huge_count.arc" "$T/case_lib" <<'PY'
import ctypes, os, sys
lib = ctypes.CDLL(sys.argv[1])
CB = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_char_p, ctypes.c_int64, ctypes.c_int64, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p)
def cb(what, p1, p2, s, cap, ud):
    if what == b"overwrite?":
        return ord("a")
    return 0
fn = CB(cb)
out_dir = sys.argv[6]
os.makedirs(out_dir, exist_ok=True)
for arc_p in sys.argv[2:6]:
    argv = (ctypes.c_char_p * 5)(b"x", b"-o+", f"-dp{out_dir}".encode(), b"--", arc_p.encode())
    rc = lib.unarc_run(5, argv, fn, None)
    assert rc < 0, f"Expected error for {arc_p}, got rc={rc}"
print("LIBUNARC_SECURITY_OK")
PY
  run_case "libunarc.so rejects traversal, symlink escape, oversized path & huge count" true
fi

# 8. Legitimate relative symlink roundtrip still works
mkdir -p "$T/legit_src" "$T/legit_out"
echo "hello" > "$T/legit_src/target.txt"
ln -s target.txt "$T/legit_src/rel_link.txt"
"$ARC" a -r "$T/legit.arc" -dp"$T/legit_src" . >/dev/null 2>&1
"$UNARC" x -o+ -dp"$T/legit_out" "$T/legit.arc" >/dev/null 2>&1
run_case "Legitimate relative symlink extraction preserved" test -L "$T/legit_out/rel_link.txt" -a "$(readlink "$T/legit_out/rel_link.txt")" = "target.txt"

# 9. Repack (arc d) path traversal & CRC mismatch checks
python3 "$T/craft_arc.py" repack_dotdot "$T/repack_dotdot.arc"
mkdir -p "$T/repack_case/work"
if (cd "$T/repack_case/work" && "$ARC" d "$T/repack_dotdot.arc" drop.txt >/dev/null 2>&1); then false; fi
run_case "Reject repack '../evil_repack/pwned.txt' traversal" test ! -e /tmp/evil_repack/pwned.txt -a ! -e "$T/repack_case/evil_repack/pwned.txt"

python3 "$T/craft_arc.py" repack_crc_bad "$T/repack_crc_bad.arc"
cp "$T/repack_crc_bad.arc" "$T/repack_crc_bad.orig.arc"
if "$ARC" d "$T/repack_crc_bad.arc" drop.txt >/dev/null 2>&1; then false; fi
run_case "Reject repack on preserved file CRC mismatch (archive untouched)" cmp -s "$T/repack_crc_bad.arc" "$T/repack_crc_bad.orig.arc"

# 10. All-dot/trailing-space segments: valid non-escaping names on POSIX (CORE-P2-07), rejected on Win64
python3 "$T/craft_arc.py" dotdot_space "$T/dotdot_space.arc"
python3 "$T/craft_arc.py" dotdotdot "$T/dotdotdot.arc"
mkdir -p "$T/case_dots/in"
"$UNARC" x -o+ -dp"$T/case_dots/in" "$T/dotdot_space.arc" >/dev/null 2>&1 || true
"$UNARC" x -o+ -dp"$T/case_dots/in" "$T/dotdotdot.arc" >/dev/null 2>&1 || true
run_case "POSIX confines '.. ' and '...' path segments inside target dir" test ! -e "$T/case_dots/outside_space.txt" -a ! -e "$T/case_dots/outside_dots.txt"

if [ -x "$ROOT_DIR/build/win64/unarc.exe" ] && command -v wine >/dev/null 2>&1; then
  python3 "$T/craft_arc.py" win_con "$T/win_con.arc"
  mkdir -p "$T/case_win/in"
  if WINEDEBUG=-all wine "$ROOT_DIR/build/win64/unarc.exe" x -o+ -dp"$(winepath -w "$T/case_win/in")" "$(winepath -w "$T/dotdot_space.arc")" >/dev/null 2>&1; then false; fi
  if WINEDEBUG=-all wine "$ROOT_DIR/build/win64/unarc.exe" x -o+ -dp"$(winepath -w "$T/case_win/in")" "$(winepath -w "$T/dotdotdot.arc")" >/dev/null 2>&1; then false; fi
  if WINEDEBUG=-all wine "$ROOT_DIR/build/win64/unarc.exe" x -o+ -dp"$(winepath -w "$T/case_win/in")" "$(winepath -w "$T/win_con.arc")" >/dev/null 2>&1; then false; fi
  run_case "Win64 rejects '.. ', '...' & DOS device names (CON)" test ! -e "$T/case_win/outside_space.txt" -a ! -e "$T/case_win/outside_dots.txt"
fi

# 11. Symlink target confinement (escaping rejected, internal relative preserved)
python3 "$T/craft_arc.py" symlink_rel_escape "$T/sym_rel_esc.arc"
mkdir -p "$T/case_sym_esc"
if "$UNARC" x -o+ -dp"$T/case_sym_esc" "$T/sym_rel_esc.arc" >/dev/null 2>&1; then false; fi
run_case "Reject escaping relative symlink target ('../../outside.txt')" test ! -L "$T/case_sym_esc/sub/badlink"

python3 "$T/craft_arc.py" symlink_rel_contained "$T/sym_rel_ok.arc"
mkdir -p "$T/case_sym_ok"
"$UNARC" x -o+ -dp"$T/case_sym_ok" "$T/sym_rel_ok.arc" >/dev/null 2>&1
run_case "Allow confined relative symlink ('sub/oklink -> ../target.txt')" test -L "$T/case_sym_ok/sub/oklink" -a "$(readlink "$T/case_sym_ok/sub/oklink")" = "../target.txt"

# 12. Strip setuid/setgid bits on extraction by default
python3 "$T/craft_arc.py" suid_sgid "$T/suid_sgid.arc"
mkdir -p "$T/case_suid"
"$UNARC" x -o+ -dp"$T/case_suid" "$T/suid_sgid.arc" >/dev/null 2>&1
SUID_MODE=$(stat -c %a "$T/case_suid/suid_bin")
run_case "Strip setuid/setgid bits by default (got mode $SUID_MODE)" test "$SUID_MODE" = "755"

# 13. Reject parseMem() 32-bit overflow, shift UB, and zero block/dict sizes
mkdir -p "$T/pm_src"
dd if=/dev/zero of="$T/pm_src/z.bin" bs=4096 count=16 >/dev/null 2>&1
for BAD_M in grzip:4g lzp:4g dict:4g lzma:d4g tor:4g grzip:4096m grzip:8g grzip:32^ grzip:0b dict:0b lzp:0b lzma:d0b tor:0b; do
  run_case "Reject invalid method '-m$BAD_M'" bash -c "! '$ARC' a -cfg- -ep -m'$BAD_M' '$T/pm_bad.arc' '$T/pm_src/z.bin' >/dev/null 2>&1"
  rm -f "$T/pm_bad.arc"
done

# 14. P0-01: reject negative file size (uint64 2^64-1) on l/t/x without crash
python3 "$T/craft_arc.py" neg_size "$T/neg_size.arc"
for SUB in l t x; do
  mkdir -p "$T/case_neg_$SUB"
  set +e
  if [ "$SUB" = "x" ]; then
    "$UNARC" x -o+ -dp"$T/case_neg_$SUB" "$T/neg_size.arc" >"$T/neg_$SUB.log" 2>&1
  else
    "$UNARC" "$SUB" "$T/neg_size.arc" >"$T/neg_$SUB.log" 2>&1
  fi
  nrc=$?
  set -e
  run_case "P0-01: reject negative file size on unarc $SUB (rc=$nrc)" \
    bash -c "test '$nrc' -gt 0 -a '$nrc' -lt 128 && grep -qi 'negative file size' '$T/neg_$SUB.log'"
done

# 15. P0-02: reject chained symlink escapes (forward & reverse order) and loops
python3 "$T/craft_arc.py" symlink_chain_fwd "$T/sym_chain_fwd.arc"
mkdir -p "$T/case_chain_fwd"
set +e
"$UNARC" x -o+ -dp"$T/case_chain_fwd" "$T/sym_chain_fwd.arc" >/dev/null 2>&1
rc_fwd=$?
set -e
run_case "P0-02: reject forward chained symlink escape (rc=$rc_fwd)" \
  test "$rc_fwd" -gt 0 -a "$rc_fwd" -lt 128 -a ! -L "$T/case_chain_fwd/d/link"

python3 "$T/craft_arc.py" symlink_chain_rev "$T/sym_chain_rev.arc"
mkdir -p "$T/case_chain_rev"
set +e
"$UNARC" x -o+ -dp"$T/case_chain_rev" "$T/sym_chain_rev.arc" >/dev/null 2>&1
rc_rev=$?
set -e
run_case "P0-02: reject and unlink reverse chained symlink escape (rc=$rc_rev)" \
  test "$rc_rev" -gt 0 -a "$rc_rev" -lt 128 -a ! -L "$T/case_chain_rev/d/link"

python3 "$T/craft_arc.py" symlink_loop "$T/sym_loop.arc"
mkdir -p "$T/case_sym_loop"
set +e
"$UNARC" x -o+ -dp"$T/case_sym_loop" "$T/sym_loop.arc" >/dev/null 2>&1
rc_loop=$?
set -e
run_case "P0-02: reject and unlink symlink loop (rc=$rc_loop)" \
  test "$rc_loop" -gt 0 -a "$rc_loop" -lt 128 -a ! -L "$T/case_sym_loop/a"

python3 "$T/craft_arc.py" symlink_chain_ok "$T/sym_chain_ok.arc"
mkdir -p "$T/case_chain_ok"
"$UNARC" x -o+ -dp"$T/case_chain_ok" "$T/sym_chain_ok.arc" >/dev/null 2>&1
run_case "P0-02: allow confined nested relative symlink ('a/b/link -> ../c/file')" \
  test -L "$T/case_chain_ok/a/b/link" -a "$(readlink "$T/case_chain_ok/a/b/link")" = "../c/file"

# 16. P0-05: reject overlong N% parameter in lzp/dict/rep without stack overflow
PCT151="$(python3 -c 'print("a"*150 + "%")')"
PCT100="$(python3 -c 'print("0"*99 + "%")')"
PCT99="$(python3 -c 'print("0"*98 + "%")')"
for M in lzp dict rep; do
  rm -f "$T/pct_bad.arc"
  set +e
  "$ARC" a -cfg- -y -ep -m"$M:$PCT151" "$T/pct_bad.arc" "$T/pm_src/z.bin" >/dev/null 2>&1
  prc1=$?
  rm -f "$T/pct_bad.arc"
  "$ARC" a -cfg- -y -ep -m"$M:$PCT100" "$T/pct_bad.arc" "$T/pm_src/z.bin" >/dev/null 2>&1
  prc2=$?
  set -e
  run_case "P0-05: reject overlong CLI '$M:' 151/100-char '%' param (rc=$prc1/$prc2)" \
    test "$prc1" -gt 0 -a "$prc1" -lt 128 -a "$prc2" -gt 0 -a "$prc2" -lt 128

  python3 "$T/craft_arc.py" overlong_pct "$T/pct_$M.arc" "$M"
  set +e
  "$UNARC" t "$T/pct_$M.arc" >/dev/null 2>&1
  urc=$?
  set -e
  run_case "P0-05: reject overlong archive block compressor '$M:' (rc=$urc)" \
    test "$urc" -gt 0 -a "$urc" -lt 128
done
rm -f "$T/pct_ok.arc"
run_case "P0-05: allow 99-char 'lzp:' boundary '%' param" \
  bash -c "'$ARC' a -cfg- -y -ep -m'lzp:$PCT99' '$T/pct_ok.arc' '$T/pm_src/z.bin' >/dev/null 2>&1"

# 17. 4x4 implicit BlockSize > 64 MiB (regression for commit 65348e95 max_chunk cap)
mkdir -p "$T/big4x4"
dd if=/dev/zero of="$T/big4x4/z65.bin" bs=1M count=65 >/dev/null 2>&1
rm -f "$T/big4x4.arc"
run_case "4x4:lzma:96mb implicit block >64 MiB roundtrip (enc+unarc t)" \
  bash -c "'$ARC' a -cfg- -y -ep -m4x4:lzma:96mb:fast:32:mc4 '$T/big4x4.arc' '$T/big4x4/z65.bin' >/dev/null 2>&1 && '$UNARC' t '$T/big4x4.arc' >/dev/null 2>&1"

# 18. Opt-in --crc-poly=0x0895171b (issue #14 FitGirl/ISDone variant)
python3 - <<PYEOF
import struct

def make_tab(poly):
    tab = []
    for i in range(256):
        c = i
        for _ in range(8):
            c = ((c >> 1) ^ poly) if (c & 1) else (c >> 1)
        tab.append(c)
    return tab

TAB = make_tab(0x0895171b)
def fg_crc(data):
    c = 0xffffffff
    for b in data:
        c = TAB[(c ^ b) & 0xff] ^ (c >> 8)
    return (c ^ 0xffffffff) & 0xffffffff

def enc_int(v):
    if v < (1 << 7):
        return bytes([v << 1])
    if v < (1 << 14):
        return struct.pack('<H', (v << 2) | 1)
    if v < (1 << 21):
        return ((v << 3) | 3).to_bytes(3, 'little')
    if v < (1 << 28):
        return struct.pack('<I', (v << 4) | 7)
    if v < (1 << 35):
        return ((v << 5) | 15).to_bytes(5, 'little')
    raise ValueError(v)

def local_desc(btype, comp, orig, csz, data_crc):
    body = b'ArC\x01' + enc_int(btype) + comp.encode() + b'\x00' + enc_int(orig) + enc_int(csz) + struct.pack('<I', data_crc)
    return body + struct.pack('<I', fg_crc(body))

hdr = b'ArC\x01\x00\x00\x06\x07'
hdr_desc = local_desc(1, 'storing', len(hdr), len(hdr), fg_crc(hdr))
payload = b'Hello custom CRC-32 poly 0x0895171b!' * 4
p_crc = fg_crc(payload)

# DIR_BLOCK: 1 solid block, 1 file in root dir (pos_rel = len(payload), compsize = len(payload))
hdr_pos = len(hdr) + len(hdr_desc)
dir_data = (
    enc_int(1) + enc_int(1) + b'storing\x00' + enc_int(len(payload)) + enc_int(len(payload)) +
    enc_int(1) + b'\x00' +
    b'hello.txt\x00' + enc_int(0) + enc_int(len(payload)) + struct.pack('<I', 1700000000) + b'\x00' +
    struct.pack('<I', p_crc) + b'\x00'
)
dir_desc = local_desc(3, 'storing', len(dir_data), len(dir_data), fg_crc(dir_data))
dir_pos = hdr_pos + len(payload)
ftr_data_off = dir_pos + len(dir_data) + len(dir_desc)
# CB descriptors in FOOTER_BLOCK: HEADER_BLOCK (pos_rel = ftr_data_off - 0), DIR_BLOCK (pos_rel = ftr_data_off - dir_pos)
def cb_desc(btype, comp, pos_rel, orig, csz, crc):
    return enc_int(btype) + comp.encode() + b'\x00' + enc_int(pos_rel) + enc_int(orig) + enc_int(csz) + struct.pack('<I', crc)
ftr_data = (
    enc_int(2) +
    cb_desc(1, 'storing', ftr_data_off, len(hdr), len(hdr), fg_crc(hdr)) +
    cb_desc(3, 'storing', ftr_data_off - dir_pos, len(dir_data), len(dir_data), fg_crc(dir_data)) +
    enc_int(0) + b'\x00\x00\x00'
)
ftr_desc = local_desc(4, 'storing', len(ftr_data), len(ftr_data), fg_crc(ftr_data))
arc = hdr + hdr_desc + payload + dir_data + dir_desc + ftr_data + ftr_desc
with open('$T/fg_poly.bin', 'wb') as f:
    f.write(arc)
# Corrupted payload (1 bit flipped)
bad = bytearray(arc)
bad[len(hdr) + len(hdr_desc)] ^= 1
with open('$T/fg_poly_bad.bin', 'wb') as f:
    f.write(bad)
# Corrupted footer descriptor (1 bit flipped)
bad_desc = bytearray(arc)
bad_desc[-1] ^= 1
with open('$T/fg_poly_baddesc.bin', 'wb') as f:
    f.write(bad_desc)
PYEOF

set +e
def_out="$("$UNARC" l --noarcext "$T/fg_poly.bin" 2>&1)"
def_rc=$?
set -e
run_case "crc-poly: default IEEE rejects 0x0895171b archive with hint" \
  bash -c "test '$def_rc' -ne 0 && printf '%s\n' \"\$1\" | grep -q '0x0895171b'" _ "$def_out"

run_case "crc-poly: unarc l/t/x accepts valid 0x0895171b archive" \
  bash -c "'$UNARC' l --noarcext --crc-poly=0x0895171b '$T/fg_poly.bin' | grep -q 'hello.txt' && '$UNARC' t --noarcext --crc-poly=0x0895171b '$T/fg_poly.bin' >/dev/null 2>&1 && mkdir -p '$T/fg_out' && '$UNARC' x -o+ --noarcext --crc-poly=0895171b -dp'$T/fg_out' '$T/fg_poly.bin' >/dev/null 2>&1 && test -f '$T/fg_out/hello.txt'"

run_case "crc-poly: arc l delegates --crc-poly=0x0895171b cleanly" \
  bash -c "'$ARC' l --noarcext --crc-poly=0x0895171b '$T/fg_poly.bin' | grep -q 'hello.txt'"

set +e
"$UNARC" t --noarcext --crc-poly=0x0895171b "$T/fg_poly_bad.bin" >/dev/null 2>&1
bad_rc=$?
"$UNARC" t --noarcext --crc-poly=0x0895171b "$T/fg_poly_baddesc.bin" >/dev/null 2>&1
badd_rc=$?
"$UNARC" l --noarcext --crc-poly=0 "$T/fg_poly.bin" >/dev/null 2>&1
zero_rc=$?
"$UNARC" l --noarcext --crc-poly=nothex "$T/fg_poly.bin" >/dev/null 2>&1
nhex_rc=$?
"$ARC" a -cfg- --crc-poly=0x0895171b "$T/fg_write.arc" "$T/pm_src/z.bin" >/dev/null 2>&1
w_rc=$?
set -e
run_case "crc-poly: still rejects 1-bit payload/descriptor corruption (rc=$bad_rc/$badd_rc)" \
  test "$bad_rc" -ne 0 -a "$badd_rc" -ne 0
run_case "crc-poly: rejects invalid poly values and write commands (rc=$zero_rc/$nhex_rc/$w_rc)" \
  test "$zero_rc" -ne 0 -a "$nhex_rc" -ne 0 -a "$w_rc" -ne 0

# 19. Lot 1 hardening regressions (P0-01 CWD arc.ini, P1-01/02/03 GRZip, P1-04 REP, P1-05 key leak, P1-08 4x4, P1-11 symlink, P1-15 KDF -ld)
if command -v gcc >/dev/null 2>&1; then
  mkdir -p "$T/cls_drop" "$T/cwd_run"
  cat > "$T/cls_ctest.c" <<'CEOF'
#include <stdio.h>
#include <stdlib.h>
__attribute__((constructor))
static void poc_ctor(void) {
  const char *p = getenv("P001_MARKER");
  if (p && *p) {
    FILE *f = fopen(p, "w");
    if (f) { fputs("PWNED", f); fclose(f); }
  }
}
int ClsMain(int op, int (*cb)(void*, int, void*, int), void *inst) {
  (void)op; (void)cb; (void)inst;
  return -7;
}
CEOF
  gcc -shared -fPIC -O2 "$T/cls_ctest.c" -o "$T/cls_drop/cls-ctest.so"
  python3 - <<PYEOF
import sys
sys.path.insert(0, '$T')
sys.argv = ['craft_arc.py', 'noop', 'noop']
from craft_arc import write_arc
write_arc('$T/cwd_run/ctest.arc', [b'abc'], [(b'', b'a.txt', b'abc', False, None)], compressor=b'ctest')
PYEOF
  printf '[Default options]\n--cls-dir %s\n-mctest\n' "$T/cls_drop" > "$T/cwd_run/arc.ini"
  printf 'x' > "$T/cwd_run/in.txt"
  set +e
  (cd "$T/cwd_run" && P001_MARKER="$T/p001_unarc" "$UNARC" t ctest.arc >/dev/null 2>&1)
  p001_urc=$?
  (cd "$T/cwd_run" && P001_MARKER="$T/p001_arc" "$ARC" a out.arc in.txt >/dev/null 2>&1)
  p001_arc=$?
  set -e
  run_case "P0-01: untrusted CWD arc.ini --cls-dir blocked in unarc & arc" \
    bash -c "test '$p001_urc' -ne 0 -a '$p001_arc' -ne 0 -a ! -e '$T/p001_unarc' -a ! -e '$T/p001_arc'"

  # P1-05: encrypted archive with missing codec must hide :k<hex>
  printf 'secret payload' > "$T/p105_in.txt"
  python3 - <<PYEOF
import sys
sys.path.insert(0, '$T')
sys.argv = ['craft_arc.py', 'noop', 'noop']
from craft_arc import write_arc
write_arc('$T/p105.arc', [b'0'*16], [(b'', b's.txt', b'0'*16, False, None)],
          compressor=b'ctest+aes-256/ctr:00112233445566778899aabbccddeeff:aabbccddeeff00112233445566778899:c1234')
PYEOF
  set +e
  p105_out="$("$UNARC" t -cfg- -p testpw "$T/p105.arc" 2>&1)"
  p105_rc=$?
  set -e
  run_case "P1-05: missing-codec error does not disclose derived :k key" \
    bash -c "test '$p105_rc' -ne 0 && ! printf '%s' \"\$1\" | grep -qiE ':k[0-9a-f]{8,}'" _ "$p105_out"
fi

# P1-01 / P1-02 / P1-03 / P1-04 / P1-08: forged GRZip, REP, and 4x4 blocks
python3 - <<PYEOF
import struct, sys
sys.path.insert(0, '$T')
sys.argv = ['craft_arc.py', 'noop', 'noop']
from craft_arc import write_arc

# GRZip P1-02: Mode bits 8..15 = 31 (would attempt 16 GiB HT memset)
grz_bad_ht = struct.pack('<iiiIiiI', 16, (32 << 16) | (31 << 8), 16, 0, 8, 0x002468AC, 0x002468AC) + b'\x00'*8
write_arc('$T/grz_ht.arc', [grz_bad_ht], [(b'', b'g.bin', b'A'*16, False, None)], compressor=b'grzip:8m')

# GRZip P1-01: WFC truncated arithmetic payload (<5 bytes and truncated renorm)
grz_short_ari = struct.pack('<iiiIiiI', 16, 0, 16, 0, 2, 0x002468AC, 0x002468AC) + b'\x00\x00'
write_arc('$T/grz_ari1.arc', [grz_short_ari], [(b'', b'g.bin', b'A'*16, False, None)], compressor=b'grzip:8m')
grz_trunc_ari = struct.pack('<iiiIiiI', 4096, 0, 4096, 0, 6, 0x002468AC, 0x002468AC) + b'\x00\xff\xff\xff\xff\xff'
write_arc('$T/grz_ari2.arc', [grz_trunc_ari], [(b'', b'g.bin', b'A'*4096, False, None)], compressor=b'grzip:8m')

# REP P1-04: ComprSize = 5 (< 8) with large num
rep_underflow = struct.pack('<IIiB', 4096, 5, 0x100000, 0) + struct.pack('<I', 0)
write_arc('$T/rep_uf.arc', [rep_underflow], [(b'', b'r.bin', b'A'*4096, False, None)], compressor=b'rep:8m')

# 4x4 P1-08: forged 64m chunk inside 4x4:b1m:storing
chunk_4x4 = struct.pack('<II', 0, 64*1024*1024) + struct.pack('<II', 64*1024*1024, 64*1024*1024)
write_arc('$T/f4x4.arc', [chunk_4x4], [(b'', b'x.bin', b'A'*16, False, None)], compressor=b'4x4:b1m:storing')
PYEOF

for lbl_arc in "P1-02:grz_ht.arc" "P1-01a:grz_ari1.arc" "P1-01b:grz_ari2.arc" "P1-04:rep_uf.arc" "P1-08:f4x4.arc"; do
  lbl="${lbl_arc%%:*}"
  f="${lbl_arc#*:}"
  set +e
  if [ -n "${ASAN_OPTIONS:-}" ] || (command -v ldd >/dev/null 2>&1 && ldd "$UNARC" 2>/dev/null | grep -q 'libasan'); then
    "$UNARC" t -cfg- "$T/$f" >/dev/null 2>&1
  else
    (ulimit -v 1048576 2>/dev/null || true; "$UNARC" t -cfg- "$T/$f" >/dev/null 2>&1)
  fi
  rc=$?
  set -e
  run_case "$lbl: crafted stream rejected cleanly without crash/OOM (rc=$rc)" \
    test "$rc" -ne 0 -a "$rc" -lt 128
done

# P1-15 + CRY-03: encode rejects t20 > 16 and n3000000 > 2M; forged t20 archive is also rejected under -ld16m
mkdir -p "$T/p115_src"
printf 'hello kdf limit test\n' > "$T/p115_src/k.txt"
set +e
"$ARC" a -cfg- -y -ep -p testpw -ae "aes-256-gcm:m8m:t20" "$T/p115_enc.arc" "$T/p115_src/k.txt" >/dev/null 2>&1
p115_mk=$?
"$ARC" a -cfg- -y -ep -p testpw -ae "aes-256/ctr:n3000000" "$T/cry03_n.arc" "$T/p115_src/k.txt" >/dev/null 2>&1
cry03_n_rc=$?
"$ARC" a -cfg- -y -ep -m0 -dm storing -p testpw -ae "aes-256-gcm:m8m:t8" "$T/p115.arc" "$T/p115_src/k.txt" >/dev/null 2>&1
python3 - "$T/p115.arc" <<'PY'
import sys, struct, zlib
def rdvar(b,p):
    b0=b[p]
    if b0&1==0: return b0>>1,p+1
    if b0&3==1: return struct.unpack_from('<H',b,p)[0]>>2,p+2
    if b0&7==3: return int.from_bytes(b[p:p+3],'little')>>3,p+3
    if b0&15==7: return struct.unpack_from('<I',b,p)[0]>>4,p+4
    if b0&31==15: return int.from_bytes(b[p:p+5],'little')>>5,p+5
    if b0&63==31: return int.from_bytes(b[p:p+6],'little')>>6,p+6
    if b0&127==63: return int.from_bytes(b[p:p+7],'little')>>7,p+7
    if b0&255==127: return struct.unpack_from('<Q',b,p)[0]>>8,p+8
    return struct.unpack_from('<Q',b,p+1)[0],p+9
def wrvar(x):
    if x<128: return bytes([x*2])
    if x<128*128: return struct.pack('<H',x*4+1)
    if x<128**3: return (x*8+3).to_bytes(3,'little')
    if x<128**4: return struct.pack('<I',x*16+7)
    if x<1<<35: return ((x<<5)+15).to_bytes(5,'little')
    if x<1<<42: return ((x<<6)+31).to_bytes(6,'little')
    if x<1<<49: return ((x<<7)+63).to_bytes(7,'little')
    if x<1<<56: return ((x<<8)+127).to_bytes(8,'little')
    return bytes([255])+struct.pack('<Q',x)
def rdstr(b,p):
    e=b.index(0,p); return b[p:e].decode('latin1'),e+1
def parse_desc(b,p):
    if b[p:p+4]!=b'ArC\x01': return None
    q=p+4; typ,q=rdvar(b,q); comp,q=rdstr(b,q); orig,q=rdvar(b,q); csz,q=rdvar(b,q)
    if q+8>len(b): return None
    crc,dcrc=struct.unpack_from('<II',b,q); q+=8
    if zlib.crc32(b[p:q-4])&0xffffffff!=dcrc: return None
    return dict(pos=p,type=typ,comp=comp,orig=orig,csz=csz,crc=crc)
def make_desc(typ,comp,orig,csz,crc):
    d=b'ArC\x01'+wrvar(typ)+comp.encode()+b'\0'+wrvar(orig)+wrvar(csz)+struct.pack('<I',crc)
    return d+struct.pack('<I',zlib.crc32(d)&0xffffffff)
def patch_method(path, fn):
    b=open(path,'rb').read()
    foot=None
    for p in range(len(b)-4,-1,-1):
        if b[p:p+4]==b'ArC\x01':
            d=parse_desc(b,p)
            if d and d['type']==4: foot=d; break
    assert foot; fpos=foot['pos']-foot['csz']; fc=b[fpos:foot['pos']]
    q=0; ncb,q=rdvar(fc,q); entries=[]
    for _ in range(ncb):
        t,q=rdvar(fc,q); comp,q=rdstr(fc,q); rel,q=rdvar(fc,q)
        orig,q=rdvar(fc,q); csz,q=rdvar(fc,q); crc=struct.unpack_from('<I',fc,q)[0]; q+=4
        entries.append(dict(type=t,comp=comp,orig=orig,csz=csz,crc=crc,abs=fpos-rel))
    rest=fc[q:]; de=[e for e in entries if e['type']==3][0]
    ds=de['abs']; dl=de['orig']; dc=b[ds:ds+dl]
    r=0; nb,r=rdvar(dc,r)
    for _ in range(nb): _,r=rdvar(dc,r)
    oldm,r2=rdstr(dc,r); newm=fn(oldm)
    ndc=dc[:r]+newm.encode()+b'\0'+dc[r2:]
    ncrc=zlib.crc32(ndc)&0xffffffff; ndd=make_desc(3,'storing',len(ndc),len(ndc),ncrc)
    nfp=ds+len(ndc)+len(ndd); ofc=bytearray(wrvar(ncb))
    for e in entries:
        o,c,crc=e['orig'],e['csz'],e['crc']
        if e['type']==3: o=c=len(ndc); crc=ncrc
        ofc+=wrvar(e['type'])+e['comp'].encode()+b'\0'+wrvar(nfp-e['abs'])+wrvar(o)+wrvar(c)+struct.pack('<I',crc)
    ofc+=rest
    fnd=make_desc(4,'storing',len(ofc),len(ofc),zlib.crc32(ofc)&0xffffffff)
    open(path,'wb').write(b[:ds]+ndc+ndd+bytes(ofc)+fnd)
patch_method(sys.argv[1], lambda m: m.replace(':t8:', ':t20:', 1))
PY
"$UNARC" t -cfg- -p testpw -ld16m "$T/p115.arc" >/dev/null 2>&1
p115_ld_rc=$?
set -e
run_case "P1-15 + CRY-03: encode rejects t20/n3M and -ld16m rejects forged t20" \
  test "$p115_mk" -ne 0 -a "$cry03_n_rc" -ne 0 -a "$p115_ld_rc" -ne 0

# SEC-02 + MEM-01: LZMA 32-bit wrap & 4x4:lzma d2G must be caught by -ld
printf 'hello\n' > "$T/sec02_in.txt"
"$ARC" a -cfg- -y -m storing -dm storing "$T/sec02_base.arc" "$T/sec02_in.txt" >/dev/null 2>&1
cp "$T/sec02_base.arc" "$T/sec02_lz.arc"
cp "$T/sec02_base.arc" "$T/mem01_f4.arc"
python3 - "$T/sec02_lz.arc" "lzma:d4294901760b" "$T/mem01_f4.arc" "4x4:lzma:d2147483648b" <<'PY'
import sys, struct, zlib
def rdvar(b,p):
    b0=b[p]
    if b0&1==0: return b0>>1,p+1
    if b0&3==1: return struct.unpack_from('<H',b,p)[0]>>2,p+2
    if b0&7==3: return int.from_bytes(b[p:p+3],'little')>>3,p+3
    if b0&15==7: return struct.unpack_from('<I',b,p)[0]>>4,p+4
    if b0&31==15: return int.from_bytes(b[p:p+5],'little')>>5,p+5
    if b0&63==31: return int.from_bytes(b[p:p+6],'little')>>6,p+6
    if b0&127==63: return int.from_bytes(b[p:p+7],'little')>>7,p+7
    if b0&255==127: return struct.unpack_from('<Q',b,p)[0]>>8,p+8
    return struct.unpack_from('<Q',b,p+1)[0],p+9
def wrvar(x):
    if x<128: return bytes([x*2])
    if x<128*128: return struct.pack('<H',x*4+1)
    if x<128**3: return (x*8+3).to_bytes(3,'little')
    if x<128**4: return struct.pack('<I',x*16+7)
    if x<1<<35: return ((x<<5)+15).to_bytes(5,'little')
    if x<1<<42: return ((x<<6)+31).to_bytes(6,'little')
    if x<1<<49: return ((x<<7)+63).to_bytes(7,'little')
    if x<1<<56: return ((x<<8)+127).to_bytes(8,'little')
    return bytes([255])+struct.pack('<Q',x)
def rdstr(b,p):
    e=b.index(0,p); return b[p:e].decode('latin1'),e+1
def parse_desc(b,p):
    if b[p:p+4]!=b'ArC\x01': return None
    q=p+4; typ,q=rdvar(b,q); comp,q=rdstr(b,q); orig,q=rdvar(b,q); csz,q=rdvar(b,q)
    if q+8>len(b): return None
    crc,dcrc=struct.unpack_from('<II',b,q); q+=8
    if zlib.crc32(b[p:q-4])&0xffffffff!=dcrc: return None
    return dict(pos=p,type=typ,comp=comp,orig=orig,csz=csz,crc=crc)
def make_desc(typ,comp,orig,csz,crc):
    d=b'ArC\x01'+wrvar(typ)+comp.encode()+b'\0'+wrvar(orig)+wrvar(csz)+struct.pack('<I',crc)
    return d+struct.pack('<I',zlib.crc32(d)&0xffffffff)
def patch(path, meth):
    b=open(path,'rb').read()
    foot=None
    for p in range(len(b)-4,-1,-1):
        if b[p:p+4]==b'ArC\x01':
            d=parse_desc(b,p)
            if d and d['type']==4: foot=d; break
    assert foot; fpos=foot['pos']-foot['csz']; fc=b[fpos:foot['pos']]
    q=0; ncb,q=rdvar(fc,q); entries=[]
    for _ in range(ncb):
        t,q=rdvar(fc,q); comp,q=rdstr(fc,q); rel,q=rdvar(fc,q)
        orig,q=rdvar(fc,q); csz,q=rdvar(fc,q); crc=struct.unpack_from('<I',fc,q)[0]; q+=4
        entries.append(dict(type=t,comp=comp,orig=orig,csz=csz,crc=crc,abs=fpos-rel))
    rest=fc[q:]; de=[e for e in entries if e['type']==3][0]
    ds=de['abs']; dl=de['orig']; dc=b[ds:ds+dl]
    r=0; nb,r=rdvar(dc,r)
    for _ in range(nb): _,r=rdvar(dc,r)
    _,r2=rdstr(dc,r); ndc=dc[:r]+meth.encode()+b'\0'+dc[r2:]
    ncrc=zlib.crc32(ndc)&0xffffffff; ndd=make_desc(3,'storing',len(ndc),len(ndc),ncrc)
    nfp=ds+len(ndc)+len(ndd); ofc=bytearray(wrvar(ncb))
    for e in entries:
        o,c,crc=e['orig'],e['csz'],e['crc']
        if e['type']==3: o=c=len(ndc); crc=ncrc
        ofc+=wrvar(e['type'])+e['comp'].encode()+b'\0'+wrvar(nfp-e['abs'])+wrvar(o)+wrvar(c)+struct.pack('<I',crc)
    ofc+=rest
    fnd=make_desc(4,'storing',len(ofc),len(ofc),zlib.crc32(ofc)&0xffffffff)
    open(path,'wb').write(b[:ds]+ndc+ndd+bytes(ofc)+fnd)
patch(sys.argv[1], sys.argv[2])
patch(sys.argv[3], sys.argv[4])
PY
set +e
sec02_out=$("$UNARC" t -cfg- -ld16m "$T/sec02_lz.arc" 2>&1)
sec02_rc=$?
mem01_out=$("$UNARC" t -cfg- -ld16m "$T/mem01_f4.arc" 2>&1)
mem01_rc=$?
set -e
run_case "SEC-02: -ld16m rejects wrapped lzma:d4294901760b" \
  bash -c "test $sec02_rc -ne 0 && printf '%s' \"\$1\" | grep -q 'exceeding -ld limit'" _ "$sec02_out"
run_case "MEM-01: -ld16m rejects 4x4:lzma:d2147483648b" \
  bash -c "test $mem01_rc -ne 0 && printf '%s' \"\$1\" | grep -q 'exceeding -ld limit'" _ "$mem01_out"

# CRY-02 + PPMD-01: multi-stage Argon2 chain rejected BEFORE KDF; huge ppmd mem rejected
cp "$T/sec02_base.arc" "$T/cry02_21.arc"
cp "$T/sec02_base.arc" "$T/ppmd01.arc"
python3 - "$T/cry02_21.arc" "$T/ppmd01.arc" <<'PY'
import sys, struct, zlib
def rdvar(b,p):
    b0=b[p]
    if b0&1==0: return b0>>1,p+1
    if b0&3==1: return struct.unpack_from('<H',b,p)[0]>>2,p+2
    if b0&7==3: return int.from_bytes(b[p:p+3],'little')>>3,p+3
    if b0&15==7: return struct.unpack_from('<I',b,p)[0]>>4,p+4
    if b0&31==15: return int.from_bytes(b[p:p+5],'little')>>5,p+5
    if b0&63==31: return int.from_bytes(b[p:p+6],'little')>>6,p+6
    if b0&127==63: return int.from_bytes(b[p:p+7],'little')>>7,p+7
    if b0&255==127: return struct.unpack_from('<Q',b,p)[0]>>8,p+8
    return struct.unpack_from('<Q',b,p+1)[0],p+9
def wrvar(x):
    if x<128: return bytes([x*2])
    if x<128*128: return struct.pack('<H',x*4+1)
    if x<128**3: return (x*8+3).to_bytes(3,'little')
    if x<128**4: return struct.pack('<I',x*16+7)
    if x<1<<35: return ((x<<5)+15).to_bytes(5,'little')
    if x<1<<42: return ((x<<6)+31).to_bytes(6,'little')
    if x<1<<49: return ((x<<7)+63).to_bytes(7,'little')
    if x<1<<56: return ((x<<8)+127).to_bytes(8,'little')
    return bytes([255])+struct.pack('<Q',x)
def rdstr(b,p):
    e=b.index(0,p); return b[p:e].decode('latin1'),e+1
def parse_desc(b,p):
    if b[p:p+4]!=b'ArC\x01': return None
    q=p+4; typ,q=rdvar(b,q); comp,q=rdstr(b,q); orig,q=rdvar(b,q); csz,q=rdvar(b,q)
    if q+8>len(b): return None
    crc,dcrc=struct.unpack_from('<II',b,q); q+=8
    if zlib.crc32(b[p:q-4])&0xffffffff!=dcrc: return None
    return dict(pos=p,type=typ,comp=comp,orig=orig,csz=csz,crc=crc)
def make_desc(typ,comp,orig,csz,crc):
    d=b'ArC\x01'+wrvar(typ)+comp.encode()+b'\0'+wrvar(orig)+wrvar(csz)+struct.pack('<I',crc)
    return d+struct.pack('<I',zlib.crc32(d)&0xffffffff)
def patch(path, meth):
    b=open(path,'rb').read()
    foot=None
    for p in range(len(b)-4,-1,-1):
        if b[p:p+4]==b'ArC\x01':
            d=parse_desc(b,p)
            if d and d['type']==4: foot=d; break
    assert foot; fpos=foot['pos']-foot['csz']; fc=b[fpos:foot['pos']]
    q=0; ncb,q=rdvar(fc,q); entries=[]
    for _ in range(ncb):
        t,q=rdvar(fc,q); comp,q=rdstr(fc,q); rel,q=rdvar(fc,q)
        orig,q=rdvar(fc,q); csz,q=rdvar(fc,q); crc=struct.unpack_from('<I',fc,q)[0]; q+=4
        entries.append(dict(type=t,comp=comp,orig=orig,csz=csz,crc=crc,abs=fpos-rel))
    rest=fc[q:]; de=[e for e in entries if e['type']==3][0]
    ds=de['abs']; dl=de['orig']; dc=b[ds:ds+dl]
    r=0; nb,r=rdvar(dc,r)
    for _ in range(nb): _,r=rdvar(dc,r)
    _,r2=rdstr(dc,r); ndc=dc[:r]+meth.encode()+b'\0'+dc[r2:]
    ncrc=zlib.crc32(ndc)&0xffffffff; ndd=make_desc(3,'storing',len(ndc),len(ndc),ncrc)
    nfp=ds+len(ndc)+len(ndd); ofc=bytearray(wrvar(ncb))
    for e in entries:
        o,c,crc=e['orig'],e['csz'],e['crc']
        if e['type']==3: o=c=len(ndc); crc=ncrc
        ofc+=wrvar(e['type'])+e['comp'].encode()+b'\0'+wrvar(nfp-e['abs'])+wrvar(o)+wrvar(c)+struct.pack('<I',crc)
    ofc+=rest
    fnd=make_desc(4,'storing',len(ofc),len(ofc),zlib.crc32(ofc)&0xffffffff)
    open(path,'wb').write(b[:ds]+ndc+ndd+bytes(ofc)+fnd)
chain = "storing+" + "+".join(f"aes-256/gcm:s{i:016x}" for i in range(21))
patch(sys.argv[1], chain)
patch(sys.argv[2], "ppmd:10:4294967295b")
PY
set +e
t0=$(python3 -c 'import time; print(int(time.time()*1000))')
"$UNARC" t -cfg- -p pw -ld1g "$T/cry02_21.arc" >/dev/null 2>&1
cry02_rc=$?
t1=$(python3 -c 'import time; print(int(time.time()*1000))')
cry02_ms=$((t1 - t0))
"$UNARC" t -cfg- "$T/ppmd01.arc" >/dev/null 2>&1
ppmd01_rc=$?
set -e
run_case "CRY-02: 21-stage Argon2 chain rejected before derivation (${cry02_ms}ms)" \
  test "$cry02_rc" -ne 0 -a "$cry02_ms" -lt 1000
run_case "PPMD-01: forged ppmd:10:4294967295b rejected cleanly" \
  test "$ppmd01_rc" -ne 0 -a "$ppmd01_rc" -lt 128

# P1-11: symlink planted at .tmp_sfx / .tmp_rr must not be followed
printf 'DO_NOT_OVERWRITE' > "$T/victim.txt"
printf 'sfx_src' > "$T/s_in.txt"
"$ARC" a -cfg- -y -ep "$T/sym_src.arc" "$T/s_in.txt" >/dev/null 2>&1
ln -s "$T/victim.txt" "$T/sym_out.sfx.tmp_sfx"
set +e
"$ARC" s -cfg- "$T/sym_src.arc" "$T/sym_out.sfx" >/dev/null 2>&1
sym_sfx_rc=$?
set -e
run_case "P1-11: .tmp_sfx symlink not followed or overwritten" \
  bash -c "test '$sym_sfx_rc' -ne 0 && test \"\$(cat '$T/victim.txt')\" = 'DO_NOT_OVERWRITE'"

# 20. Lot 2 regressions (P2-01/02/03 FPM, P2-09 -ld wrap, P2-18/20/26 params, P2-56 -ld chain sum)
# P2-09: -ld overflow must reject archive requiring memory (not wrap to 0=unlimited)
python3 - <<PYEOF
import sys
sys.path.insert(0, '$T')
sys.argv = ['craft_arc.py', 'noop', 'noop']
from craft_arc import write_arc
write_arc('$T/ld16.arc', [b'0'*16], [(b'', b'c.bin', b'0'*16, False, None)],
          compressor=b'lzma:16m')
write_arc('$T/chain2x800m.arc', [b'0'*16], [(b'', b'c.bin', b'0'*16, False, None)],
          compressor=b'lzma:800m+lzma:800m')
PYEOF
set +e
"$UNARC" t -cfg- -ld 1g "$T/chain2x800m.arc" >/dev/null 2>&1
p256_rc=$?
"$UNARC" t -cfg- -ld 8m "$T/ld16.arc" >/dev/null 2>&1
ld8_rc=$?
set -e
run_case "P2-56: -ld 1g rejects lzma:800m+lzma:800m summed chain (rc=$p256_rc/$ld8_rc)" \
  test "$p256_rc" -ne 0 -a "$ld8_rc" -ne 0

for badm in "grzip:l0" "rep:l0" "rep:s0" "lzp:b2g" "dict:b2g"; do
  set +e
  "$ARC" a -cfg- -y -m"$badm" "$T/badm.arc" "$T/s_in.txt" >/dev/null 2>&1
  bm_rc=$?
  set -e
  run_case "Lot2: reject invalid method '-m$badm' (rc=$bm_rc)" test "$bm_rc" -ne 0
done

# P2-01 / P2-02 / P2-03: FPM lifecycle (freshen no-op, append PRE_ADD, ARC_TAP abort)
if command -v gcc >/dev/null 2>&1; then
  cat > "$T/fpm_l2test.c" <<'FEOF'
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
typedef int (*FPM_CB)(void*, int, void*, int64_t);
int FpmMain(int op, FPM_CB cb, void *inst) {
  char mode[64] = {0};
  if (op == 1) { /* FPM_INIT */
    cb(inst, 102, "l2test", 0);
    cb(inst, 103, "1.0", 0);
    cb(inst, 101, NULL, (1<<0) | (1<<5) | (1<<6)); /* HOOK | ARC_TAP | PRE_ADD */
    return 0;
  }
  cb(inst, 1, mode, sizeof(mode)); /* FPM_CB_GET_PARAMSTR */
  if (op == 13 && strstr(mode, "tap_abort")) { /* FPM_ARC_BYTES */
    return 2; /* FPM_ACTION_ABORT */
  }
  if (op == 11 && strstr(mode, "skip_pre")) { /* FPM_ENTRY */
    const void *ev = NULL;
    if (cb(inst, 6, &ev, 0) > 0 && ev) {
      int32_t stage = *(const int32_t*)((const char*)ev + 8);
      if (stage == 5) { /* FPM_STAGE_PRE_ADD */
        const char *lp = getenv("FPM_L2_PRELOG");
        if (lp) { FILE *f = fopen(lp, "a"); if (f) { fputs("PRE\n", f); fclose(f); } }
      }
    }
  }
  if (op == 12) { /* FPM_ARCHIVE_END */
    const void *ev = NULL;
    if (cb(inst, 6, &ev, 0) > 0 && ev) {
      int32_t exit_code = *(const int32_t*)((const char*)ev + 8);
      const char *lp = getenv("FPM_L2_ENDLOG");
      if (lp) { FILE *f = fopen(lp, "a"); if (f) { fprintf(f, "END:%d\n", exit_code); fclose(f); } }
    }
  }
  return 0;
}
FEOF
  mkdir -p "$T/fpm_dir" "$T/fpm_src"
  gcc -shared -fPIC -O2 "$T/fpm_l2test.c" -o "$T/fpm_dir/fpm-l2test.so"
  printf 'hello' > "$T/fpm_src/f1.txt"
  "$ARC" a -cfg- -y -ep "$T/fpm_app.arc" "$T/fpm_src/f1.txt" >/dev/null 2>&1
  # P2-01: freshen no-op must NOT write END:2
  rm -f "$T/fpm_endlog"
  FPM_L2_ENDLOG="$T/fpm_endlog" "$ARC" f -cfg- -y -ep --fpm-dir="$T/fpm_dir" --fpm=l2test "$T/fpm_app.arc" "$T/fpm_src/f1.txt" >/dev/null 2>&1
  run_case "P2-01: no-op freshen does not emit false error ARCHIVE_END" \
    test ! -e "$T/fpm_endlog"
  # P2-02: append on existing archive runs PRE_ADD
  printf 'world' > "$T/fpm_src/f2.txt"
  rm -f "$T/fpm_prelog"
  FPM_L2_PRELOG="$T/fpm_prelog" "$ARC" a -cfg- -y -ep --fpm-dir="$T/fpm_dir" --fpm=l2test:skip_pre "$T/fpm_app.arc" "$T/fpm_src/f2.txt" >/dev/null 2>&1
  run_case "P2-02: append to existing archive runs FPM PRE_ADD" \
    grep -q "PRE" "$T/fpm_prelog"
  # P2-03: ARC_TAP returning FPM_ACTION_ABORT fails archive write
  set +e
  "$ARC" a -cfg- -y -ep --fpm-dir="$T/fpm_dir" --fpm=l2test:tap_abort "$T/fpm_tapfail.arc" "$T/fpm_src/f1.txt" >/dev/null 2>&1
  tap_rc=$?
  set -e
  run_case "P2-03: FPM ARC_TAP abort fails archive write cleanly (rc=$tap_rc)" \
    test "$tap_rc" -ne 0
fi

# CORE-P1-03: bare cipher names without '/gcm' still caught by encryption pre-check
cp "$T/sec02_base.arc" "$T/core_p103.arc"
python3 - "$T/core_p103.arc" <<'PY'
import sys, struct, zlib
def rdvar(b,p):
    b0=b[p]
    if b0&1==0: return b0>>1,p+1
    if b0&3==1: return struct.unpack_from('<H',b,p)[0]>>2,p+2
    if b0&7==3: return int.from_bytes(b[p:p+3],'little')>>3,p+3
    if b0&15==7: return struct.unpack_from('<I',b,p)[0]>>4,p+4
    if b0&31==15: return int.from_bytes(b[p:p+5],'little')>>5,p+5
    if b0&63==31: return int.from_bytes(b[p:p+6],'little')>>6,p+6
    if b0&127==63: return int.from_bytes(b[p:p+7],'little')>>7,p+7
    if b0&255==127: return struct.unpack_from('<Q',b,p)[0]>>8,p+8
    return struct.unpack_from('<Q',b,p+1)[0],p+9
def wrvar(x):
    if x<128: return bytes([x*2])
    if x<128*128: return struct.pack('<H',x*4+1)
    if x<128**3: return ((x<<3)|3).to_bytes(3,'little')
    if x<128**4: return struct.pack('<I',(x<<4)|7)
    return b'\xff'+struct.pack('<Q',x)
def rdstr(b,p):
    e=b.index(0,p); return b[p:e].decode(),e+1
def make_desc(t,c,o,cs,crc):
    d=b'ArC\x01'+wrvar(t)+c.encode()+b'\0'+wrvar(o)+wrvar(cs)+struct.pack('<I',crc)
    return d+struct.pack('<I',zlib.crc32(d)&0xffffffff)
path=sys.argv[1]; b=open(path,'rb').read()
fp=b.rfind(b'ArC\x01'); p=fp+4
_,p=rdvar(b,p); _,p=rdstr(b,p); fo,p=rdvar(b,p); fc,p=rdvar(b,p); p+=8
assert p==len(b) and fo==fc
fstart=fp-fc; fcontent=b[fstart:fp]
r=0; ncb,r=rdvar(fcontent,r); entries=[]
for _ in range(ncb):
    t,r=rdvar(fcontent,r); c,r=rdstr(fcontent,r); rel,r=rdvar(fcontent,r)
    o,r=rdvar(fcontent,r); cs,r=rdvar(fcontent,r); crc=struct.unpack_from('<I',fcontent,r)[0]; r+=4
    entries.append({'type':t,'comp':c,'abs':fstart-rel,'orig':o,'csz':cs,'crc':crc})
rest=fcontent[r:]
de=[e for e in entries if e['type']==3][-1]
ds=de['abs']; dl=de['orig']; dc=b[ds:ds+dl]
r=0; nb,r=rdvar(dc,r)
for _ in range(nb): _,r=rdvar(dc,r)
_,r2=rdstr(dc,r)
meth = "storing+" + "+".join(f"aes-256:s{i:016x}" for i in range(6))
ndc=dc[:r]+meth.encode()+b'\0'+dc[r2:]
ncrc=zlib.crc32(ndc)&0xffffffff; ndd=make_desc(3,'storing',len(ndc),len(ndc),ncrc)
nfp=ds+len(ndc)+len(ndd); ofc=bytearray(wrvar(ncb))
for e in entries:
    o,c,crc=e['orig'],e['csz'],e['crc']
    if e['type']==3: o=c=len(ndc); crc=ncrc
    ofc+=wrvar(e['type'])+e['comp'].encode()+b'\0'+wrvar(nfp-e['abs'])+wrvar(o)+wrvar(c)+struct.pack('<I',crc)
ofc+=rest
fnd=make_desc(4,'storing',len(ofc),len(ofc),zlib.crc32(ofc)&0xffffffff)
open(path,'wb').write(b[:ds]+ndc+ndd+bytes(ofc)+fnd)
PY
set +e
t0=$(python3 -c 'import time; print(int(time.time()*1000))')
"$UNARC" t -cfg- -p pw -ld1g "$T/core_p103.arc" >/dev/null 2>&1
p103_rc=$?
t1=$(python3 -c 'import time; print(int(time.time()*1000))')
p103_ms=$((t1 - t0))
set -e
run_case "CORE-P1-03: 6-stage bare aes-256 chain rejected before KDF (${p103_ms}ms)" \
  test "$p103_rc" -ne 0 -a "$p103_ms" -lt 1000

# CORE-P2-03: arc r must refuse repairing onto a hardlink of the source archive
mkdir -p "$T/hl_src"
printf 'recovery hardlink test payload\n' > "$T/hl_src/f.txt"
"$ARC" a -cfg- -y -ep -rr10% "$T/hl_orig.arc" "$T/hl_src/f.txt" >/dev/null 2>&1
python3 -c 'p="'"$T"'/hl_orig.arc"; b=bytearray(open(p,"rb").read()); b[16]^=0xFF; open(p,"wb").write(b)'
ln -f "$T/hl_orig.arc" "$T/hl_link.arc"
cp "$T/hl_orig.arc" "$T/hl_ref.arc"
set +e
"$ARC" r -cfg- -y "$T/hl_orig.arc" "$T/hl_link.arc" >/dev/null 2>&1
hl_rc=$?
set -e
run_case "CORE-P2-03: arc r refuses hardlink overwrite and preserves source" \
  sh -c '[ "$1" -ne 0 ] && cmp -s "$2" "$3"' _ "$hl_rc" "$T/hl_orig.arc" "$T/hl_ref.arc"

# INF-01: filenames with '%' format specifiers must never SIGSEGV in volume pattern detection
mkdir -p "$T/fmt_src"
printf 'fmt test\n' > "$T/fmt_src/a.txt"
"$ARC" a -cfg- -y -ep "$T/a%s.part1.arc" "$T/fmt_src/a.txt" >/dev/null 2>&1
cp "$T/a%s.part1.arc" "$T/arc%s.001"
fmt_ok=1
for fn in "$T/a%s.part1.arc" "$T/arc%s.001"; do
  set +e
  "$ARC" l -cfg- "$fn" >/dev/null 2>&1; r1=$?
  "$UNARC" l -cfg- "$fn" >/dev/null 2>&1; r2=$?
  set -e
  if [ "$r1" -ge 128 ] || [ "$r2" -ge 128 ]; then fmt_ok=0; fi
done
run_case "INF-01: archive names containing '%s' do not crash (no format string)" test "$fmt_ok" -eq 1

# GRZ-01: crafted GRZip block with ht_bits=24 under b1m must be rejected (no 128 MiB -ld bypass)
python3 -c 'open("'"$T"'/grz_in.bin","wb").write(b"ABCDEFGH01234567\n"*10000)'
"$ARC" a -cfg- -q -y -m "grzip:b1m:h20:l4" "$T/grz_honest.arc" "$T/grz_in.bin" >/dev/null 2>&1
python3 -c '
d=bytearray(open("'"$T"'/grz_honest.arc","rb").read())
# Find GRZip block signature/header: Mode LE 0x00041209 (ht_bits=0x12) -> 0x18 (24)
idx=d.find(b"\x09\x12\x04\x00")
assert idx!=-1, "GRZip Mode not found"
d[idx+1]=0x18
open("'"$T"'/grz_crafted.arc","wb").write(d)
'
set +e
"$UNARC" t -cfg- -ld20m "$T/grz_crafted.arc" >/dev/null 2>&1
grz01_rc=$?
set -e
run_case "GRZ-01: crafted ht_bits=24 on grzip:b1m rejected under -ld20m (rc=$grz01_rc)" \
  test "$grz01_rc" -ne 0 -a "$grz01_rc" -lt 128

# REC-02: -rr count*sector overflow rejected cleanly
set +e
"$ARC" a -cfg- -y -m0 -rr"18446744073709551615;512" "$T/rr_ovf.arc" "$T/fmt_src/a.txt" >/dev/null 2>&1
rec02_rc=$?
set -e
run_case "REC-02: -rr count*sector overflow rejected cleanly (rc=$rec02_rc)" \
  test "$rec02_rc" -ne 0 -a "$rec02_rc" -lt 128

echo "=================================================================="
echo " Security Tests Summary: $PASS passed, $FAIL failed"
echo "=================================================================="
[ "$FAIL" -eq 0 ]

