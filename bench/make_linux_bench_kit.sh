#!/usr/bin/env bash
# Assemble the portable Linux benchmark kit into bench_portable_linux/.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
KIT_DIR="${1:-$ROOT_DIR/bench_portable_linux}"
MOD_DIR="$KIT_DIR/modern"
LEG_DIR="$KIT_DIR/legacy"
LEGACY_SRC="$ROOT_DIR/research_bin/FreeArc"

mkdir -p "$MOD_DIR"

for req in "$ROOT_DIR/build/linux/arc" \
           "$ROOT_DIR/build/linux/unarc" \
           "$ROOT_DIR/build/linux/libunarc.so"; do
  if [ ! -f "$req" ]; then
    echo "ERROR: missing $req (run 'make all lib' first)." >&2
    exit 1
  fi
done

gcc -O2 -Wall -Wextra -I"$ROOT_DIR/src" \
  "$ROOT_DIR/bench/unarc_lib_bench.c" -ldl -lpthread \
  -o "$ROOT_DIR/bench/unarc_lib_bench"

cp -f \
  "$ROOT_DIR/build/linux/arc" \
  "$ROOT_DIR/build/linux/unarc" \
  "$ROOT_DIR/build/linux/libunarc.so" \
  "$ROOT_DIR/bench/unarc_lib_bench" \
  "$MOD_DIR/"
chmod +x "$MOD_DIR/arc" "$MOD_DIR/unarc" "$MOD_DIR/unarc_lib_bench"

if [ -d "$LEGACY_SRC/bin" ]; then
  mkdir -p "$LEG_DIR"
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
  if command -v i686-w64-mingw32-gcc >/dev/null 2>&1; then
    i686-w64-mingw32-gcc -O2 -Wall -Wextra -static -Wl,--large-address-aware -s \
      "$ROOT_DIR/bench/unarc_dll_bench.c" -lshell32 \
      -o "$ROOT_DIR/bench/unarc_dll_bench32.exe"
    cp -f "$ROOT_DIR/bench/unarc_dll_bench32.exe" "$LEG_DIR/"
  fi
fi

cp -f "$ROOT_DIR/bench/linux_bench.py" "$KIT_DIR/linux_bench.py"
chmod +x "$KIT_DIR/linux_bench.py"

cat > "$KIT_DIR/run_bench.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
KIT_DIR="$(cd "$(dirname "$0")" && pwd)"
exec python3 "$KIT_DIR/linux_bench.py" "$@"
EOF
chmod +x "$KIT_DIR/run_bench.sh"

cat > "$KIT_DIR/LISEZMOI.txt" <<'EOF'
FreeArc-c — Kit Benchmark Linux (Portable x86_64)
=================================================

1. Prerequis : Python 3 (`python3`). Optionnel : `zpaq` si vous voulez
   telecharger/extraire automatiquement le corpus Matt Mahoney 10 Go (`10gb.zpaq`),
   et `wine` si vous souhaitez activer la comparaison avec FreeArc 0.67 dans `legacy/`.

2. Lancement interactif (sans arguments) :
   ./run_bench.sh

   Vous pouvez choisir :
   - Corpus Matt Mahoney 10 Go (placez `mm_10gb/`, `10gb/` ou `10gb.zpaq` a cote),
     ou n'importe quel dossier personnalise (les rapports/logs sont isoles par tag).
   - Extraction avec `unarc` CLI + en option `libunarc.so` via `unarc_lib_bench`
     (`FreeArcExtract` et/ou `unarc_run`).
   - Optionnel : comparaison `legacy/` 0.67 sous `wine` (WINEPREFIX isole auto-gere).

3. Exemple en ligne de commande :
   ./run_bench.sh --corpus-dir /chemin/corpus --corpus-name mon_jeu --preset Quick --test-lib FreeArcExtract

4. Rapports :
   `<WorkDir>/reports/bench_results_<MachineID>[_<CorpusTag>].json`
   `<WorkDir>/reports/bench_report_<MachineID>[_<CorpusTag>].md`
EOF

echo "=== Portable Linux benchmark kit ready in $KIT_DIR ==="
ls -lh "$MOD_DIR"

