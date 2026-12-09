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

cat > "$KIT_DIR/LISEZMOI.txt" <<'EOF'
FreeArc / FreeArc-c — Kit Benchmark Windows 10 Go (Portable)
==========================================================

1. Copier tout ce dossier sur la clé USB (ou un SSD local).
   Optionnel : vous pouvez aussi placer le dossier du corpus `mm_10gb\`
   (ou `10gb\`, ou l'archive `10gb.zpaq`) directement à côté de `win_bench_10gb.bat`
   pour éviter le téléchargement automatique (~3,45 Gio).

2. Sur le PC Windows cible :
   Double-cliquer sur `win_bench_10gb.bat` (élévation Admin demandée
   automatiquement pour la priorité High).

3. Dans l'assistant interactif (sans arguments) :
   - Etape 1 (Working directory) : choisir un chemin COURT sur le SSD local
     (ex. `C:\arc_bench` ou `D:\arc_bench`) — ne pas utiliser la clé USB pour
     les fichiers temporaires / extractions.
   - Etape 2 (Corpus) : Entrée pour utiliser le corpus local détecté
     (Matt Mahoney 10 Go ou un autre dossier local placé dans `corpus\`),
     ou indiquer n'importe quel dossier personnalisé (+ tag pour isoler
     les rapports/logs du 10 Go). En CLI : `-CorpusDir <chemin> -CorpusName <tag>`.
   - Etapes 3 & 4 : `modern\` et `legacy\` sont déjà détectés automatiquement
     à côté du script (il suffit d'appuyer sur Entrée).
   - Etapes 5..12 : choisir le preset (`Full`, `Core`, `Quick`), l'ordre,
     l'exclusion Defender, et (étape 12) si l'on souhaite aussi comparer
     l'extraction via `unarc.dll` en plus de `unarc.exe` :
       * `legacy\unarc.dll` (FreeArc 0.67, 32 bits via `unarc_dll_bench32.exe`)
       * `modern\unarc.dll` (FreeArc-c en remplacement via `FreeArcExtract`, 64 bits via `unarc_dll_bench.exe`)
   - En ligne de commande : `-TestDll None|Legacy|Modern|Both`.

4. Rapports générés au fur et à mesure dans `<WorkDir>\reports\` :
   - `bench_results_<MachineID>[_<CorpusTag>].json` (reprise `-Resume` + télémétrie)
   - `bench_report_<MachineID>[_<CorpusTag>].md` (tableaux comparatifs lisibles)
EOF

echo "=== Portable Windows benchmark kit ready in $KIT_DIR ==="
ls -lh "$MOD_DIR"
if [ -n "$(ls -A "$LEG_DIR" 2>/dev/null || true)" ]; then
  ls -lh "$LEG_DIR"
fi

