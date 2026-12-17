#!/usr/bin/env bash
# Assemble the portable Windows 10 GB benchmark kit into bench_portable/.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
KIT_DIR="${1:-$ROOT_DIR/bench_portable}"
MOD_DIR="$KIT_DIR/modern"
LEG_DIR="$KIT_DIR/legacy"
LEGACY_SRC="$ROOT_DIR/research_bin/FreeArc"

mkdir -p "$MOD_DIR" "$LEG_DIR"

for req in "$ROOT_DIR/build/win64/arc.exe" \
           "$ROOT_DIR/build/win64/unarc.exe" \
           "$ROOT_DIR/build/win64/unarc.dll"; do
  if [ ! -f "$req" ]; then
    echo "ERROR: missing $req (run 'make win64 lib-win64' first)." >&2
    exit 1
  fi
done

x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -static -s \
  "$ROOT_DIR/bench/unarc_dll_bench.c" -lshell32 \
  -o "$ROOT_DIR/bench/unarc_dll_bench.exe"

cp -f \
  "$ROOT_DIR/build/win64/arc.exe" \
  "$ROOT_DIR/build/win64/unarc.exe" \
  "$ROOT_DIR/build/win64/unarc.dll" \
  "$ROOT_DIR/bench/unarc_dll_bench.exe" \
  "$MOD_DIR/"

if command -v i686-w64-mingw32-gcc >/dev/null 2>&1; then
  # Enable LAA (4 GiB VA on 64-bit Windows) to match unarc.exe 0.67's address-space budget
  # when testing legacy 32-bit unarc.dll on heavy -m7..-m9 presets.
  i686-w64-mingw32-gcc -O2 -Wall -Wextra -static -Wl,--large-address-aware -s \
    "$ROOT_DIR/bench/unarc_dll_bench.c" -lshell32 \
    -o "$ROOT_DIR/bench/unarc_dll_bench32.exe"
  cp -f "$ROOT_DIR/bench/unarc_dll_bench32.exe" "$LEG_DIR/"
fi

if [ -d "$LEGACY_SRC/bin" ]; then
  for f in Arc.exe arc.groups arc.ini facompress.dll facompress_mt.dll unarc.exe; do
    [ -f "$LEGACY_SRC/bin/$f" ] && cp -f "$LEGACY_SRC/bin/$f" "$LEG_DIR/"
  done
  if [ -f "$LEGACY_SRC/bin/Codecs/FreeArcCodecs.dll" ]; then
    mkdir -p "$LEG_DIR/Codecs"
    cp -f "$LEGACY_SRC/bin/Codecs/FreeArcCodecs.dll" "$LEG_DIR/Codecs/"
  fi
  if [ -f "$LEGACY_SRC/Addons/Unarc-DLL/unarc.dll" ]; then
    cp -f "$LEGACY_SRC/Addons/Unarc-DLL/unarc.dll" "$LEG_DIR/unarc.dll"
  fi
fi

cp -f "$ROOT_DIR/bench/win_bench_10gb.bat" "$KIT_DIR/win_bench_10gb.bat"
python3 - "$ROOT_DIR/bench/win_bench_10gb.ps1" "$KIT_DIR/win_bench_10gb.ps1" <<'PY'
import sys
data = open(sys.argv[1], "rb").read().replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
open(sys.argv[2], "wb").write(data)
PY

cat > "$KIT_DIR/README.txt" <<'EOF'
FreeArc / FreeArc-c — Portable Windows 10 GB Benchmark Kit
==========================================================

1. Copy this entire folder onto a USB drive (or a local SSD).
   Optional: you may place the `mm_10gb\` corpus folder (or `10gb\`, or `10gb.zpaq`)
   directly alongside `win_bench_10gb.bat` to skip automatic download (~3.45 GiB).

2. On the target Windows PC:
   Double-click `win_bench_10gb.bat` (requests Admin elevation automatically
   for High process priority).

3. In the interactive wizard (when run with no arguments):
   - Step 1 (Working directory): pick a SHORT path on a local SSD
     (e.g. `C:\arc_bench` or `D:\arc_bench`) — do not use a USB drive for
     temporary files / extractions.
   - Step 2 (Corpus): press Enter to use the detected local corpus
     (Matt Mahoney 10 GB or another folder under `corpus\`), or specify any
     custom folder (+ tag to isolate reports/logs from the 10 GB runs).
     CLI equivalent: `-CorpusDir <path> -CorpusName <tag>`.
   - Steps 3 & 4: `modern\` and `legacy\` are auto-detected alongside the script
     (just press Enter).
   - Steps 5..12: choose the preset (`Full`, `Core`, `Quick`), run order,
     Defender exclusion, and (Step 12) whether to also benchmark `unarc.dll`
     extraction alongside `unarc.exe`:
       * `legacy\unarc.dll` (FreeArc 0.67, 32-bit via `unarc_dll_bench32.exe`)
       * `modern\unarc.dll` (FreeArc-c drop-in replacement via `FreeArcExtract`, 64-bit via `unarc_dll_bench.exe`)
   - CLI equivalent: `-TestDll None|Legacy|Modern|Both`.

4. Progressive reports written under `<WorkDir>\reports\`:
   - `bench_results_<MachineID>[_<CorpusTag>].json` (`-Resume` state + telemetry)
   - `bench_report_<MachineID>[_<CorpusTag>].md` (readable comparison tables)
EOF

echo "=== Portable Windows benchmark kit ready in $KIT_DIR ==="
ls -lh "$MOD_DIR"
if [ -n "$(ls -A "$LEG_DIR" 2>/dev/null || true)" ]; then
  ls -lh "$LEG_DIR"
fi

