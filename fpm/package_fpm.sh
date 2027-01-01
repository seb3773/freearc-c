#!/usr/bin/env bash
# Package 64-bit FPM ABI v1 plugins into release archives:
#   - freearc-c-fpm-<VERSION>-linux-x86_64.tar.gz
#   - freearc-c-fpm-<VERSION>-linux-riscv64.tar.gz
#   - freearc-c-fpm-<VERSION>-win64.zip
#   (plus linux-arm64 if fpm/build/linux-arm64 is populated)
#   + SHA256SUMS.fpm
set -euo pipefail

FPM_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$FPM_DIR/.." && pwd)"
VERSION="${1:-1.5.1}"
OUT_DIR="${2:-$FPM_DIR/dist}"

mkdir -p "$OUT_DIR"
WORK="$(mktemp -d /tmp/freearc_pkg_fpm_XXXXXX)"
trap 'rm -rf "$WORK"' EXIT

check_count() {
  local dir="$1" pat="$2" label="$3"
  local cnt
  cnt=$(find "$dir" -maxdepth 1 -type f -name "$pat" 2>/dev/null | wc -l)
  if [ "$cnt" -lt 20 ]; then
    echo "ERROR: expected at least 20 $label binaries in $dir, found $cnt." >&2
    exit 1
  fi
}

check_count "$FPM_DIR/build/linux" "fpm-*.so" "linux x86_64"
check_count "$FPM_DIR/build/linux-riscv64" "fpm-*.so" "linux-riscv64"
check_count "$FPM_DIR/build/win64" "fpm-*.dll" "win64"

populate_docs() {
  local stage="$1"
  local docs="$stage/docs"
  mkdir -p "$docs"
  [ -f "$ROOT_DIR/FPM.md" ] && cp -f "$ROOT_DIR/FPM.md" "$stage/FPM.md"
  [ -f "$ROOT_DIR/FPM.ru.md" ] && cp -f "$ROOT_DIR/FPM.ru.md" "$stage/FPM.ru.md"
  [ -f "$FPM_DIR/README.md" ] && cp -f "$FPM_DIR/README.md" "$stage/README.md"
  [ -f "$FPM_DIR/fpm.h" ] && cp -f "$FPM_DIR/fpm.h" "$docs/fpm.h"
  [ -f "$ROOT_DIR/LICENSE" ] && cp -f "$ROOT_DIR/LICENSE" "$stage/LICENSE"
  for pdir in "$FPM_DIR"/fpm-*; do
    [ -d "$pdir" ] || continue
    local name
    name="$(basename "$pdir")"
    if [ -f "$pdir/README.md" ]; then
      mkdir -p "$docs/$name"
      cp -f "$pdir/README.md" "$docs/$name/"
    fi
  done
}

write_linux_installer() {
  local stage="$1"
  cat > "$stage/install.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
TARGET="${1:-/usr/local/lib/freearc}"
if [ "$TARGET" = "--system" ]; then
  TARGET="/usr/lib/freearc"
fi
install -d "$TARGET"
install -m 755 "$HERE"/fpm-*.so "$TARGET"/
echo "Installed 64-bit FPM plugins into $TARGET"
EOF
  chmod +x "$stage/install.sh"
}

pack_linux() {
  local build_sub="$1" pkg_arch="$2"
  local pkg_name="freearc-c-fpm-${VERSION}-${pkg_arch}"
  local stage="$WORK/$pkg_name"
  mkdir -p "$stage"
  cp -f "$FPM_DIR/build/$build_sub"/fpm-*.so "$stage/"
  chmod 755 "$stage"/fpm-*.so
  populate_docs "$stage"
  write_linux_installer "$stage"
  tar -C "$WORK" -czf "$OUT_DIR/${pkg_name}.tar.gz" "$pkg_name"
}

pack_win64() {
  local pkg_name="freearc-c-fpm-${VERSION}-win64"
  local stage="$WORK/$pkg_name"
  mkdir -p "$stage"
  cp -f "$FPM_DIR/build/win64"/fpm-*.dll "$stage/"
  populate_docs "$stage"
  rm -f "$OUT_DIR/${pkg_name}.zip"
  (cd "$WORK" && zip -qr "$OUT_DIR/${pkg_name}.zip" "$pkg_name")
}

pack_linux "linux" "linux-x86_64"
pack_linux "linux-riscv64" "linux-riscv64"
if [ -d "$FPM_DIR/build/linux-arm64" ] && [ "$(find "$FPM_DIR/build/linux-arm64" -maxdepth 1 -name 'fpm-*.so' | wc -l)" -ge 20 ]; then
  pack_linux "linux-arm64" "linux-arm64"
fi
pack_win64

(cd "$OUT_DIR" && sha256sum freearc-c-fpm-${VERSION}-*.tar.gz freearc-c-fpm-${VERSION}-*.zip > SHA256SUMS.fpm)
echo "=== FPM release packages written to $OUT_DIR ==="
ls -lh "$OUT_DIR"/freearc-c-fpm-${VERSION}-*
cat "$OUT_DIR/SHA256SUMS.fpm"

