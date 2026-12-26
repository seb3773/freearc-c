# fpm-repack

> **Status: Work in progress (WIP).** Asset signatures, selective language/redistributable rules, and heuristic ratio ranges are evolving as more real-world game datasets are tested. **Contributions are very welcome** — PRs and issues with additional engine/container signatures (magic bytes, extensions), language-pack naming conventions, redistributable patterns, or measured compression ranges across diverse game engines are greatly appreciated.

FreeArc Plugin Module (FPM) pre-flight inventory tool tailored to **game directories** (`FPM_CAP_PRE_ADD`).

Classifies files by extension and header magic into repack-relevant families (`exe_dll`, `dds`, `ktx2`, `wwise`, `wav_aiff`, `video`, `audio_lossy`, `unreal`, `unity`, `bethesda`, `valve_vpk`, `nested`, `text_config`, `other`), detects **selective language packs** and **redistributables** (`_CommonRedist`, `DirectX`, `vcredist`, `dotnet`, `PhysX`, etc.) with exact byte totals, reports conservative *heuristic* packed-size ranges mapped to FreeArc-c CLS plugins, and can generate a ready-to-edit **`arc.groups`** file (one token per line).

## Usage

```bash
# Dry-run inventory only (clean rc=0, NO archive created)
arc a --fpm=repack:dry_run=1 plan.arc ./MyGame

# Emit JSON report + arc.groups skeleton
arc a --fpm=repack:dry_run=1,out=repack.json,emit_groups=repack.groups plan.arc ./MyGame
```

## Options

Options follow `--fpm=repack:` separated by `,` or `;`:

| Option | Default | Description |
|---|---|---|
| `dry_run=1\|0` | `0` | Print report and stop cleanly (`FPM_ACTION_STOP`, `rc=0`) before writing any archive. |
| `out=<path>` | *(none)* | Write structured JSON inventory report. |
| `emit_groups=<path>` | *(none)* | Write a FreeArc `arc.groups` skeleton for detected families (one token per line). |

## Build

```bash
make -C fpm all win64
```

Outputs: `fpm/build/linux/fpm-repack.so` and `fpm/build/win64/fpm-repack.dll`.
