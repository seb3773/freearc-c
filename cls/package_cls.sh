#!/usr/bin/env bash
# Package 64-bit CLS v0.10 plugins into release archives:
#   - freearc-c-cls-<VERSION>-linux-x86_64.tar.gz
#   - freearc-c-cls-<VERSION>-linux-arm64.tar.gz
#   - freearc-c-cls-<VERSION>-linux-riscv64.tar.gz
#   - freearc-c-cls-<VERSION>-win64.zip
#   + SHA256SUMS.cls
set -euo pipefail

CLS_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$CLS_DIR/.." && pwd)"
VERSION="${1:-1.5.2}"
OUT_DIR="${2:-$CLS_DIR/dist}"

mkdir -p "$OUT_DIR"
WORK="$(mktemp -d /tmp/freearc_pkg_cls_XXXXXX)"
trap 'rm -rf "$WORK"' EXIT

check_count() {
  local dir="$1" pat="$2" label="$3"
  local cnt
  cnt=$(find "$dir" -maxdepth 1 -type f -name "$pat" | wc -l)
  if [ "$cnt" -lt 30 ]; then
    echo "ERROR: expected at least 30 $label binaries in $dir, found $cnt. Run 'make -C cls all-platforms' first." >&2
    exit 1
  fi
}

check_count "$CLS_DIR/build/linux" "cls-*.so" "linux x86_64"
check_count "$CLS_DIR/build/linux-arm64" "cls-*.so" "linux-arm64"
check_count "$CLS_DIR/build/linux-riscv64" "cls-*.so" "linux-riscv64"
check_count "$CLS_DIR/build/win64" "cls-*.dll" "win64"

merge_arc_ini() {
  local out_ini="$1"
  python3 - "$CLS_DIR" "$out_ini" <<'PY'
import glob, os, sys
cls_dir, out_ini = sys.argv[1], sys.argv[2]

methods = []
externals = []
header_lines = [
    "; FreeArc-c 64-bit CLS & External Presets merged configuration example",
    "; Note: FreeArc-c loads cls-*.dll / cls-*.so directly WITHOUT arc.ini for native",
    ";       method names (e.g. -mzstd, -mlz4, -mmp12). Use this file only if you",
    ";       want the optional short aliases below or external CLI tools (lolz/pja).",
    "",
]

def parse_ini(path, tag):
    if not os.path.isfile(path):
        return
    sec = None
    ext_buf = []
    for raw in open(path, "r", encoding="utf-8", errors="replace"):
        line = raw.rstrip("\r\n")
        s = line.strip()
        if s.startswith("[") and "]" in s:
            if ext_buf:
                externals.extend(ext_buf)
                externals.append("")
                ext_buf = []
            sec_name = s[1:s.index("]")].strip().lower()
            if sec_name == "compression methods":
                sec = "methods"
                methods.append(f"; --- {tag} ---")
            elif sec_name.startswith("external compressor:"):
                sec = "external"
                ext_buf = [f"; --- {tag} ---", line]
            else:
                sec = None
            continue
        if sec == "methods":
            if s and not s.startswith(";"):
                methods.append(line)
        elif sec == "external":
            ext_buf.append(line)
    if ext_buf:
        externals.extend(ext_buf)
        externals.append("")

for d in sorted(glob.glob(os.path.join(cls_dir, "cls-*"))):
    if os.path.isdir(d):
        parse_ini(os.path.join(d, "arc.ini"), os.path.basename(d))

for p in sorted(glob.glob(os.path.join(cls_dir, "presets", "*"))):
    if os.path.isdir(p):
        parse_ini(os.path.join(p, "arc.ini"), "presets/" + os.path.basename(p))

with open(out_ini, "w", encoding="utf-8") as f:
    f.write("\n".join(header_lines))
    f.write("[Compression methods]\n")
    for l in methods:
        f.write(l + "\n")
    if externals:
        f.write("\n")
        for l in externals:
            f.write(l + "\n")
PY
}

populate_docs_and_licenses() {
  local stage="$1"
  local docs="$stage/docs"
  local lic="$stage/licenses"
  mkdir -p "$docs" "$lic"

  cp -f "$ROOT_DIR/CLS_64BITS.md" "$stage/CLS_64BITS.md"
  cp -f "$ROOT_DIR/LICENSE" "$stage/LICENSE"
  merge_arc_ini "$stage/arc.ini.example"

  for pdir in "$CLS_DIR"/cls-*; do
    [ -d "$pdir" ] || continue
    local name
    name="$(basename "$pdir")"
    mkdir -p "$docs/$name"
    [ -f "$pdir/README.md" ] && cp -f "$pdir/README.md" "$docs/$name/"
    [ -f "$pdir/arc.ini" ] && cp -f "$pdir/arc.ini" "$docs/$name/"
    [ -f "$pdir/LICENSE" ] && cp -f "$pdir/LICENSE" "$lic/${name#cls-}-LICENSE.txt"
  done

  if [ -d "$CLS_DIR/presets" ]; then
    cp -a "$CLS_DIR/presets" "$docs/"
  fi
  if [ -d "$CLS_DIR/templates" ]; then
    cp -a "$CLS_DIR/templates" "$docs/"
    [ -f "$ROOT_DIR/src/Compression/_CLS/cls.pas" ] && cp -f "$ROOT_DIR/src/Compression/_CLS/cls.pas" "$docs/templates/pascal/"
    [ -f "$ROOT_DIR/src/Compression/_CLS/cls.h" ] && cp -f "$ROOT_DIR/src/Compression/_CLS/cls.h" "$docs/templates/"
  fi

  cp -f "$ROOT_DIR/LICENSE" "$lic/FREEARC-C_GPL-2.0.txt"
  for tp in "$CLS_DIR"/third_party/*; do
    [ -d "$tp" ] || continue
    local tname
    tname="$(basename "$tp")"
    for lf in "$tp"/LICENSE* "$tp"/COPYING*; do
      [ -f "$lf" ] || continue
      cp -f "$lf" "$lic/${tname}-$(basename "$lf").txt"
    done
  done
  [ -f "$CLS_DIR/third_party/precomp/contrib/brunsli/LICENSE" ] && \
    cp -f "$CLS_DIR/third_party/precomp/contrib/brunsli/LICENSE" "$lic/brunsli-LICENSE.txt"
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
install -m 755 "$HERE"/cls-*.so "$TARGET"/
if [ -f "$HERE/xtool-dbgen" ]; then
  install -m 755 "$HERE/xtool-dbgen" "$TARGET"/xtool-dbgen
fi
echo "Installed 64-bit CLS plugins into $TARGET"
EOF
  chmod +x "$stage/install.sh"
}

pack_linux() {
  local build_sub="$1" pkg_arch="$2"
  local pkg_name="freearc-c-cls-${VERSION}-${pkg_arch}"
  local stage="$WORK/$pkg_name"
  mkdir -p "$stage"
  cp -f "$CLS_DIR/build/$build_sub"/cls-*.so "$stage/"
  [ -f "$CLS_DIR/build/$build_sub/xtool-dbgen" ] && cp -f "$CLS_DIR/build/$build_sub/xtool-dbgen" "$stage/"
  chmod 755 "$stage"/cls-*.so
  [ -f "$stage/xtool-dbgen" ] && chmod 755 "$stage/xtool-dbgen"
  populate_docs_and_licenses "$stage"
  write_linux_installer "$stage"
  tar -C "$WORK" -czf "$OUT_DIR/${pkg_name}.tar.gz" "$pkg_name"
}

pack_win64() {
  local pkg_name="freearc-c-cls-${VERSION}-win64"
  local stage="$WORK/$pkg_name"
  mkdir -p "$stage"
  cp -f "$CLS_DIR/build/win64"/cls-*.dll "$stage/"
  [ -f "$CLS_DIR/build/win64/xtool-dbgen.exe" ] && cp -f "$CLS_DIR/build/win64/xtool-dbgen.exe" "$stage/"
  populate_docs_and_licenses "$stage"
  if command -v unix2dos >/dev/null 2>&1; then
    unix2dos -q "$stage/arc.ini.example" 2>/dev/null || true
  fi
  rm -f "$OUT_DIR/${pkg_name}.zip"
  (cd "$WORK" && zip -qr "$OUT_DIR/${pkg_name}.zip" "$pkg_name")
}

pack_linux "linux" "linux-x86_64"
pack_linux "linux-arm64" "linux-arm64"
pack_linux "linux-riscv64" "linux-riscv64"
pack_win64

(cd "$OUT_DIR" && sha256sum freearc-c-cls-${VERSION}-*.tar.gz freearc-c-cls-${VERSION}-*.zip > SHA256SUMS.cls)
echo "=== CLS release packages written to $OUT_DIR ==="
ls -lh "$OUT_DIR"/freearc-c-cls-${VERSION}-*
cat "$OUT_DIR/SHA256SUMS.cls"

