#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
ARC_LIN="$ROOT_DIR/build/linux/arc"
ARC_WIN="$ROOT_DIR/build/win64/arc.exe"
ARC_ARM64="$ROOT_DIR/build/linux-arm64/arc"

for f in \
  "$ARC_LIN" \
  "$ROOT_DIR/build/linux/arc.sfx" \
  "$ROOT_DIR/build/linux/arc-mini.sfx" \
  "$ROOT_DIR/build/linux/arc-gui.sfx" \
  "$ROOT_DIR/build/linux/arc-inst.sfx"; do
  if [ ! -x "$f" ]; then
    echo "ERROR: $f missing. Run 'make -C src all-platforms' first." >&2
    exit 1
  fi
done

TMP="$(mktemp -d /tmp/freearc_sfx_test_XXXXXX)"
XVFB_PID=""
cleanup() {
  if [ -n "$XVFB_PID" ]; then
    kill "$XVFB_PID" >/dev/null 2>&1 || true
    wait "$XVFB_PID" 2>/dev/null || true
  fi
  rm -rf "$TMP"
}
trap cleanup EXIT

PASS=0
pass_case() { echo "  [PASS] $1"; PASS=$((PASS + 1)); }

echo "=================================================================="
echo " Starting FreeArc-c Modern SFX Test Suite"
echo " Workspace: $ROOT_DIR"
echo "=================================================================="

mkdir -p "$TMP/payload/sub"
printf 'hello sfx world\n' > "$TMP/payload/hello.txt"
printf '#!/bin/sh\necho hi\n' > "$TMP/payload/sub/run.sh"
chmod +x "$TMP/payload/sub/run.sh"
dd if=/dev/urandom bs=1024 count=64 of="$TMP/payload/blob.bin" 2>/dev/null

# 1. Modern SFX help, banner, -lt, -mt, and --verify-checksum (.sha256)
"$ROOT_DIR/build/linux/arc.sfx" -h > "$TMP/sfx_help.txt" 2>&1 || true
grep -q "FreeArc-c SFX" "$TMP/sfx_help.txt"
grep -q -- "--verify-checksum" "$TMP/sfx_help.txt"
grep -q -- "-lt" "$TMP/sfx_help.txt"

"$ARC_LIN" a -cfg- -sfx --sha256 "$TMP/std_csum.sfx" -dp"$TMP/payload" -r . >/dev/null
[ -f "$TMP/std_csum.sfx.sha256" ]
"$TMP/std_csum.sfx" -lt >/dev/null
"$TMP/std_csum.sfx" --verify-checksum -mt2 -y -dp"$TMP/out_std" >/dev/null
diff -qr "$TMP/payload" "$TMP/out_std"

# Missing sidecar must fail --verify-checksum; corrupted byte must fail --verify-checksum
mv "$TMP/std_csum.sfx.sha256" "$TMP/std_csum.sfx.sha256.bak"
if "$TMP/std_csum.sfx" --verify-checksum -t >/dev/null 2>&1; then
  echo "ERROR: SFX --verify-checksum should fail when .sha256 is missing" >&2
  exit 1
fi
sed 's/^./0/' "$TMP/std_csum.sfx.sha256.bak" > "$TMP/std_csum.sfx.sha256"
if [ "$(head -c1 "$TMP/std_csum.sfx.sha256.bak")" = "0" ]; then
  sed 's/^./1/' "$TMP/std_csum.sfx.sha256.bak" > "$TMP/std_csum.sfx.sha256"
fi
if "$TMP/std_csum.sfx" --verify-checksum -t >/dev/null 2>&1; then
  echo "ERROR: SFX --verify-checksum should fail on checksum mismatch" >&2
  exit 1
fi
pass_case "Standard arc.sfx parity (modern help, -lt, -mt2, -vc .sha256 pass/fail)"

# 2. Lightweight mini SFX (-sfx=mini): SREP+LZMA, 4x4:lzma, CLS, and encryption reject
"$ARC_LIN" a -cfg- -sfx=mini -msrep+lzma "$TMP/mini_srep" -dp"$TMP/payload" -r . >/dev/null
[ -x "$TMP/mini_srep.sfx" ]
"$TMP/mini_srep.sfx" -y -dp"$TMP/out_mini" >/dev/null
diff -qr "$TMP/payload" "$TMP/out_mini"

if [ -f "$ROOT_DIR/cls/build/linux/cls-lz4.so" ]; then
  mkdir -p "$TMP/mini_cls_enc" "$TMP/mini_cls_dir"
  cp "$ARC_LIN" "$TMP/mini_cls_enc/arc"
  cp "$ROOT_DIR/cls/build/linux/cls-lz4.so" "$TMP/mini_cls_enc/cls-lz4.so"
  cp "$ROOT_DIR/build/linux/arc-mini.sfx" "$TMP/mini_cls_enc/arc-mini.sfx"
  cp "$ROOT_DIR/cls/build/linux/cls-lz4.so" "$TMP/mini_cls_dir/cls-lz4.so"
  "$TMP/mini_cls_enc/arc" a -cfg- -sfx=mini -mlz4 "$TMP/mini_cls_dir/mini_lz4.sfx" -dp"$TMP/payload" -r . >/dev/null
  "$TMP/mini_cls_dir/mini_lz4.sfx" -y -dp"$TMP/out_mini_cls" >/dev/null
  diff -qr "$TMP/payload" "$TMP/out_mini_cls"
fi

"$ARC_LIN" a -cfg- -sfx=mini -pSecretPass "$TMP/mini_enc.sfx" -dp"$TMP/payload" hello.txt >/dev/null
if "$TMP/mini_enc.sfx" -pSecretPass -y -dp"$TMP/out_mini_enc" >/dev/null 2>&1; then
  echo "ERROR: arc-mini.sfx should reject AES encryption (minimal codec set)" >&2
  exit 1
fi
pass_case "Lightweight arc-mini.sfx (-sfx=mini, SREP+LZMA, CLS lz4, encryption reject)"

# 3. Cross-platform SFX creation aliases from Linux host
if [ -f "$ROOT_DIR/build/win64/arc.sfx.exe" ] && command -v wine >/dev/null 2>&1; then
  "$ARC_LIN" a -cfg- -sfx=win64 "$TMP/cross_win_std" -dp"$TMP/payload" -r . >/dev/null
  "$ARC_LIN" a -cfg- -sfx=win64-mini -msrep+lzma "$TMP/cross_win_mini" -dp"$TMP/payload" -r . >/dev/null
  [ -f "$TMP/cross_win_std.exe" ] && [ -f "$TMP/cross_win_mini.exe" ]
  mkdir -p "$TMP/out_win_std" "$TMP/out_win_mini"
  WINEDEBUG=-all wine "$TMP/cross_win_std.exe" -y -dp"$(winepath -w "$TMP/out_win_std")" >/dev/null
  WINEDEBUG=-all wine "$TMP/cross_win_mini.exe" -y -dp"$(winepath -w "$TMP/out_win_mini")" >/dev/null
  diff -qr "$TMP/payload" "$TMP/out_win_std"
  diff -qr "$TMP/payload" "$TMP/out_win_mini"
  pass_case "Cross-platform Linux -> Win64 SFX (-sfx=win64 & -sfx=win64-mini -> Wine execute)"
fi

if [ -f "$ROOT_DIR/build/linux-arm64/arc-mini.sfx" ] && command -v qemu-aarch64 >/dev/null 2>&1; then
  "$ARC_LIN" a -cfg- -sfx=arm64-mini "$TMP/cross_arm_mini.sfx" -dp"$TMP/payload" -r . >/dev/null
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/cross_arm_mini.sfx" -y -dp"$TMP/out_arm_mini" >/dev/null
  diff -qr "$TMP/payload" "$TMP/out_arm_mini"
  pass_case "Cross-platform x86_64 -> ARM64 SFX (-sfx=arm64-mini -> QEMU execute)"
fi

# 4. Installer SFX (arc-inst.sfx & arc-inst.sfx.exe): metadata, args, exit code, tempdir wipe
mkdir -p "$TMP/inst_in"
cat > "$TMP/inst_in/install.sh" << 'SH'
#!/bin/sh
echo "RAN:$1:$2" > "$INST_MARKER_FILE"
if [ "$1" = "--fail" ]; then
  exit 42
fi
exit 0
SH
cat > "$TMP/inst_in/install.cmd" << 'CMD'
@echo OFF
echo WIN_OK > "%INST_WIN_MARKER%"
CMD
echo "app payload" > "$TMP/inst_in/data.txt"
cat > "$TMP/inst.cfg" << 'CFG'
;!@FreeArc-Installer@!
Title=Test Installer Package
RunUnix=./install.sh --from-cmt
RunWin=install.cmd
Temp=1
Silent=1
CFG

MARKER_UNIX="$TMP/unix_marker.txt"
"$ARC_LIN" a -cfg- -sfx=inst "-z$TMP/inst.cfg" "$TMP/setup.run" -dp"$TMP/inst_in" -r . >/dev/null

BEFORE_DIRS=$(ls -d /tmp/freearc* 2>/dev/null | wc -l || true)
INST_MARKER_FILE="$MARKER_UNIX" "$TMP/setup.run" -- --extra-arg >/dev/null
grep -qx "RAN:--from-cmt:--extra-arg" "$MARKER_UNIX"
AFTER_DIRS=$(ls -d /tmp/freearc* 2>/dev/null | wc -l || true)
[ "$AFTER_DIRS" -le "$BEFORE_DIRS" ]

# Non-zero exit code forwarding & cleanup
set +e
INST_MARKER_FILE="$MARKER_UNIX" "$TMP/setup.run" --run="./install.sh --fail" >/dev/null
RC_FAIL=$?
set -e
[ "$RC_FAIL" -eq 42 ]

if [ -f "$ROOT_DIR/build/win64/arc-inst.sfx.exe" ] && command -v wine >/dev/null 2>&1; then
  "$ARC_LIN" a -cfg- -sfx=win64-inst "-z$TMP/inst.cfg" "$TMP/setup_win" -dp"$TMP/inst_in" -r . >/dev/null
  [ -f "$TMP/setup_win.exe" ]
  WIN_MARKER="$TMP/win_marker.txt"
  INST_WIN_MARKER="$(winepath -w "$WIN_MARKER")" WINEDEBUG=-all wine "$TMP/setup_win.exe" >/dev/null
  grep -q "WIN_OK" "$WIN_MARKER"
fi
# Symlink auto-detected default installer (install.sh -> payload_script.txt) must be ignored (lstat)
mkdir -p "$TMP/inst_sym_in"
cat > "$TMP/inst_sym_in/payload_script.txt" << 'SH'
#!/bin/sh
echo "PWNED_SYM" > "$INST_SYM_MARKER"
SH
chmod 644 "$TMP/inst_sym_in/payload_script.txt"
ln -s payload_script.txt "$TMP/inst_sym_in/install.sh"
"$ARC_LIN" a -cfg- -sfx=inst "$TMP/setup_sym.run" -dp"$TMP/inst_sym_in" -r . >/dev/null
mkdir -p "$TMP/inst_sym_out"
INST_SYM_MARKER="$TMP/inst_sym_marker.txt" "$TMP/setup_sym.run" -y -dp"$TMP/inst_sym_out" >/dev/null
[ ! -e "$TMP/inst_sym_marker.txt" ]
[ "$(stat -c %a "$TMP/inst_sym_out/payload_script.txt")" = "644" ]
pass_case "Installer SFX (arc-inst.sfx Linux + Win64, comment directives, -- args, exit code 42, tempdir cleanup, symlink guard)"

# 5. Minimalist GUI SFX (arc-gui.sfx & arc-gui.sfx.exe): zero X11 link dep, headless fallback, real Xvfb GUI + Win64 silent
if ldd "$ROOT_DIR/build/linux/arc-gui.sfx" | grep -qiE 'libX11|libgtk|libfltk'; then
  echo "ERROR: arc-gui.sfx must not have direct link dependency on X11/GTK/FLTK" >&2
  exit 1
fi

# Headless fallback (DISPLAY empty) extracts cleanly without hanging
DISPLAY="" "$ARC_LIN" a -cfg- -sfx=gui "$TMP/gui_test.sfx" -dp"$TMP/payload" -r . >/dev/null
DISPLAY="" "$TMP/gui_test.sfx" -y -dp"$TMP/out_gui_headless" >/dev/null
diff -qr "$TMP/payload" "$TMP/out_gui_headless"

# Real X11 GUI interaction via Xvfb + xdotool if available
if command -v Xvfb >/dev/null 2>&1 && command -v xdotool >/dev/null 2>&1 && { [ -e /usr/lib/x86_64-linux-gnu/libX11.so.6 ] || /sbin/ldconfig -p 2>/dev/null | grep -q 'libX11.so.6'; }; then
  Xvfb :97 -screen 0 800x600x24 >/dev/null 2>&1 &
  XVFB_PID=$!
  sleep 0.5
  mkdir -p "$TMP/out_gui_x11"
  DISPLAY=:97 "$TMP/gui_test.sfx" -dp"$TMP/out_gui_x11" &
  GUI_PID=$!
  for _ in $(seq 1 30); do
    WID=$(DISPLAY=:97 xdotool search --name "FreeArc-c Self-Extracting Archive" 2>/dev/null | head -n1 || true)
    if [ -n "$WID" ]; then break; fi
    sleep 0.1
  done
  if [ -z "${WID:-}" ]; then
    echo "ERROR: X11 GUI SFX window did not appear under Xvfb" >&2
    kill "$GUI_PID" 2>/dev/null || true
    exit 1
  fi
  sleep 0.2
  DISPLAY=:97 xdotool mousemove --window "$WID" 330 232 click 1
  for _ in $(seq 1 40); do
    if diff -qr "$TMP/payload" "$TMP/out_gui_x11" >/dev/null 2>&1; then break; fi
    sleep 0.1
  done
  diff -qr "$TMP/payload" "$TMP/out_gui_x11"
  sleep 0.2
  DISPLAY=:97 xdotool mousemove --window "$WID" 428 232 click 1
  wait "$GUI_PID"
  kill "$XVFB_PID" >/dev/null 2>&1 || true
  wait "$XVFB_PID" 2>/dev/null || true
  XVFB_PID=""
fi

if [ -f "$ROOT_DIR/build/win64/arc-gui.sfx.exe" ] && command -v wine >/dev/null 2>&1; then
  "$ARC_LIN" a -cfg- -sfx=win64-gui "$TMP/gui_win" -dp"$TMP/payload" -r . >/dev/null
  [ -f "$TMP/gui_win.exe" ]
  mkdir -p "$TMP/out_win_gui_s"
  WINEDEBUG=-all wine "$TMP/gui_win.exe" -s -y -dp"$(winepath -w "$TMP/out_win_gui_s")" >/dev/null
  diff -qr "$TMP/payload" "$TMP/out_win_gui_s"
fi
pass_case "Minimalist GUI SFX (zero X11 link dep, headless fallback, Xvfb real X11 extract+close, Win64 -mwindows -s)"

# 6. Embedded CLS inside SFX (--embed-cls / -ec): standalone mini+zstd, priority override, -lt lazy skip, cleanup, arc s, Win64 + ARM64
if [ -f "$ROOT_DIR/cls/build/linux/cls-zstd.so" ] && [ -f "$ROOT_DIR/cls/build/linux/cls-lz4.so" ]; then
  mkdir -p "$TMP/ec_enc" "$TMP/ec_run" "$TMP/ec_out_lin" "$TMP/ec_out_s" "$TMP/ec_out_sat"
  cp "$ARC_LIN" "$TMP/ec_enc/arc"
  cp "$ROOT_DIR/build/linux/arc-mini.sfx" "$TMP/ec_enc/arc-mini.sfx"
  cp "$ROOT_DIR/cls/build/linux/cls-zstd.so" "$TMP/ec_enc/cls-zstd.so"
  cp "$ROOT_DIR/cls/build/linux/cls-lz4.so" "$TMP/ec_enc/cls-lz4.so"

  # --embed-cls outside -sfx must fail
  if "$TMP/ec_enc/arc" a -cfg- --embed-cls -mzstd "$TMP/ec_bad.arc" -dp"$TMP/payload" hello.txt >/dev/null 2>&1; then
    echo "ERROR: --embed-cls without -sfx should fail" >&2
    exit 1
  fi

  # Create standalone mini+zstd SFX in isolated dir (no cls-*.so next to it)
  "$TMP/ec_enc/arc" a -cfg- -sfx=mini --embed-cls -mzstd "$TMP/ec_run/standalone.sfx" -dp"$TMP/payload" -r . >/dev/null
  # Place a bogus cls-zstd.so next to standalone.sfx and in cwd to prove embedded CLS takes strict priority
  printf 'CORRUPT_EXTERNAL_CLS' > "$TMP/ec_run/cls-zstd.so"

  BEFORE_EC_TMP=$(ls -d /tmp/arc_cls_* 2>/dev/null | wc -l || true)
  (cd "$TMP/ec_run" && ./standalone.sfx -lt >/dev/null)
  AFTER_LT_TMP=$(ls -d /tmp/arc_cls_* 2>/dev/null | wc -l || true)
  [ "$AFTER_LT_TMP" -le "$BEFORE_EC_TMP" ]

  (cd "$TMP/ec_run" && ./standalone.sfx -y -dp"$TMP/ec_out_lin" >/dev/null)
  diff -qr "$TMP/payload" "$TMP/ec_out_lin"
  AFTER_OK_TMP=$(ls -d /tmp/arc_cls_* 2>/dev/null | wc -l || true)
  [ "$AFTER_OK_TMP" -le "$BEFORE_EC_TMP" ]

  # Verify embedded CLS temp dir is still wiped when -t fails on CRC mismatch
  cp "$TMP/ec_run/standalone.sfx" "$TMP/ec_run/broken.sfx"
  python3 -c '
p = "'"$TMP"'/ec_run/broken.sfx"
b = bytearray(open(p, "rb").read())
pos = b.rfind(b"ACLS")
assert pos > 64
b[pos - 10] ^= 0xFF
open(p, "wb").write(b)
'
  chmod +x "$TMP/ec_run/broken.sfx"
  if "$TMP/ec_run/broken.sfx" -t >/dev/null 2>&1; then
    echo "ERROR: corrupted ACLS payload should fail -t" >&2
    exit 1
  fi
  AFTER_ERR_TMP=$(ls -d /tmp/arc_cls_* 2>/dev/null | wc -l || true)
  [ "$AFTER_ERR_TMP" -le "$BEFORE_EC_TMP" ]

  # Test arc s -sfx=mini -ec on a 4x4:lz4 .arc archive + extra satellite file via --embed-cls=
  printf 'dummy=1\n' > "$TMP/ec_enc/xtool.ini"
  "$TMP/ec_enc/arc" a -cfg- -m4x4:b1m:lz4 "$TMP/ec_src.arc" -dp"$TMP/payload" -r . >/dev/null
  "$TMP/ec_enc/arc" s -sfx=mini "-ec=$TMP/ec_enc/xtool.ini" "$TMP/ec_src.arc" "$TMP/ec_run/converted.sfx" >/dev/null
  "$TMP/ec_run/converted.sfx" -y -dp"$TMP/ec_out_s" >/dev/null
  diff -qr "$TMP/payload" "$TMP/ec_out_s"

  # Cross-platform Win64 --embed-cls executed via Wine with zero external .dlls
  if [ -f "$ROOT_DIR/build/win64/arc-mini.sfx.exe" ] && [ -f "$ROOT_DIR/cls/build/win64/cls-zstd.dll" ] && command -v wine >/dev/null 2>&1; then
    "$TMP/ec_enc/arc" a -cfg- -sfx=win64-mini --embed-cls -mzstd "$TMP/ec_run/win_standalone" -dp"$TMP/payload" -r . >/dev/null
    [ -f "$TMP/ec_run/win_standalone.exe" ]
    printf 'BOGUS_DLL' > "$TMP/ec_run/cls-zstd.dll"
    mkdir -p "$TMP/ec_out_win"
    (cd "$TMP/ec_run" && WINEDEBUG=-all wine ./win_standalone.exe -y -dp"$(winepath -w "$TMP/ec_out_win")" >/dev/null)
    diff -qr "$TMP/payload" "$TMP/ec_out_win"
  fi

  # Cross-platform ARM64 --embed-cls executed via QEMU with zero external .so
  if [ -f "$ROOT_DIR/build/linux-arm64/arc-mini.sfx" ] && [ -f "$ROOT_DIR/cls/build/linux-arm64/cls-lz4.so" ] && command -v qemu-aarch64 >/dev/null 2>&1; then
    "$TMP/ec_enc/arc" a -cfg- -sfx=arm64-mini --embed-cls -mlz4 "$TMP/ec_run/arm_standalone.sfx" -dp"$TMP/payload" -r . >/dev/null
    mkdir -p "$TMP/ec_out_arm"
    qemu-aarch64 -L /usr/aarch64-linux-gnu "$TMP/ec_run/arm_standalone.sfx" -y -dp"$TMP/ec_out_arm" >/dev/null
    diff -qr "$TMP/payload" "$TMP/ec_out_arm"
  fi

  pass_case "Embedded CLS SFX (--embed-cls/-ec, priority over local cls-*, -lt skip, error wipe, arc s + satellite, Win64 Wine, ARM64 QEMU)"
fi

echo "=================================================================="
echo " Modern SFX Test Suite Summary: $PASS passed, 0 failed"
echo "=================================================================="
