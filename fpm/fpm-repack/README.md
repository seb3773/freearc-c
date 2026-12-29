# fpm-repack

> **Status: Work in progress (WIP).** Asset signatures, selective language/redistributable rules, and heuristic ratio ranges are evolving as more real-world game datasets are tested. **Contributions are very welcome** — PRs and issues with additional engine/container signatures (magic bytes, extensions), language-pack naming conventions, redistributable patterns, or measured compression ranges across diverse game engines are greatly appreciated.

FreeArc Plugin Module (FPM) pre-flight inventory, nested-container inspector, and `arc.groups` generator (`FPM_CAP_HOOK | FPM_CAP_PRE_ADD`), supporting both `arc` (`PRE_ADD`, with `dry_run=1`) and `unarc l`/`v`/`lt`/`lb` (`LIST`, extension + size only with `magic_ok: null`).

## Capabilities

- **Game asset inventory**: classifies files by extension and header magic into `exe_dll`, `dds`, `ktx2`, `wwise` (incl. `.wem` & `FSB5`), `wav_aiff`, `flac`, `audio_recomp` (`.ogg`/`.opus`/`.mp3`/tracker/`.mp1`/`.mp2`), `video`, `audio_lossy` (`.aac`/`.m4a`/`.wma`), `ai_weights` (`.safetensors`/`.gguf`), `mesh_3d` (`.glb`/`.gltf`), `image_lossless` (JPEG/J2K/JLS/PNG/GIF/WebP/TIFF/FITS/BMP/PNM), `disc_image` (`.cso`/`.zso`/CD-ROM sync `.bin`), `scientific` (`.npy`/`.mca`/`.pcap`/`.rnx`), `unreal`, `unity`, `bethesda`, `valve_vpk`, `nested`, `text_config`, `other`.
- **Installed-CLS scanner** (shared `fpm/common/cls_detect.h`): scans `cls-*.so` / `cls-*.dll` by filename only (no `dlopen`/`LoadLibraryW`) from `cls_dir=` or the host exe directory (+ Unix lib dirs). Dynamically prefers installed plugins (e.g., `dispack` vs `exe`, `pja` vs `brunsli`, `ppa` vs `nest`/`reflate`, `paia` vs `precomp`/`webp`, `precomp2` vs `precomp`, `pco` vs `bitshuffle`, `mp12` vs `unpackmp2`), flags missing recommended plugins, and writes `cls_scan` into the JSON report.
- **Nested-container inspection** (`nested=1` by default, bounded reads):
  - **ZIP family** (`.zip`, `.docx`, `.xlsx`, `.pptx`, `.jar`, `.apk`, `.epub`, `.odt`, `.ods`, `.odp`): scans EOCD (tail <= `65 557 B`), detects ZIP64 locator/EOCD, and walks a bounded Central Directory (`maxcd`, max `200 000` entries) when `depth=1`, counting `stored`, `deflate`, `other_methods`, `encrypted`, and **bit-3 `data_desc`** (skipped by `cls-nest`).
  - **Unreal `.pak` / `.utoc` / `.ucas`**: checks footer magic (`0x5A6F12E1`), version, and `bEncryptedIndex` flag (`xtool:ue4:k=<hex>` hint when encrypted; notes Oodle library requirement where applicable).
  - **Other containers aligned with repo CLS plugins**:
    - `gzip`, `tar` (`ustar` at offset 257), `zstd`, `lzw_z` (`.Z` `1F 9D`) -> `cls-nest` *(Zstd exact re-encode only)* / `xtool:zstd`
    - `pdf`, `swf`, `bzip2` -> `cls-precomp2` (if installed) or `cls-precomp`
    - `gif` -> `cls-paia` (if installed) or `cls-precomp`
    - `unity` (`UnityFS` / `UnityWeb` / `UnityRaw` / `.assets` / `globalgamemanagers`) -> `xtool:unity` (or `cls-precomp2` on `UnityFS` when installed)
    - `bethesda` (`BSA\0` / `BTDX`) -> `xtool:bsa`
    - `cpk` (`CPK `) -> `xtool:crilayla`
    - `cab` (`MSCF`), `vpk` (`0x55AA1234`) -> explicitly flagged as having no native parser in `cls-nest` / `cls-xtool`
    - `7z`, `rar`, `xz` -> already compressed (`storing`)
  - **Note on isolated leaf media**: `.jpg` (`cls-brunsli`), `.dds` (`cls-dds`), and `.png` (`cls-reflate` / `cls-nest`, or optional Free Pascal `cls-ppa` via `make cls-pascal`) are handled by their dedicated codecs; `--auto-cls` remains the runtime encoding decision.
- **Redistributables & PE `VERSIONINFO` audit** (strictly read-only, never executes installers):
  - Detects installers across **VC++ 2005–2022**, **.NET**, **DirectX June 2010** (incl. `.cab` inside `directx`/`dxredist`), **XNA**, **OpenAL**, **PhysX**, and **UE Prerequisites** (`_CommonRedist`/`Redist`/`Support` folders never trigger blind exclusion of manuals or launchers).
  - Strictly separates **`runtime-dll`** files next to the game executable (`msvcp140.dll`, `vcruntime140.dll`, `d3dcompiler_*.dll`, `xinput*.dll`, etc.) from standalone **`installer`** packages so `.noredist.lst` keeps required runtime DLLs.
  - Parses PE headers (`MZ` + `PE\0\0` + COFF arch + `.rsrc` `RT_VERSION` / `VS_FIXEDFILEINFO`) safely with bounded reads, flags duplicate installers by `(family, arch, version)` (or size when version is absent), and exports `.redist.jsonl`, `.redist.lst` (installers only), and `.noredist.lst`.
- **Languages**: detects selective language packs (context-guarded 2-letter codes).
- **Exports**: summary JSON (`out=`), per-file nested-container JSONL (`nested_out=`), redist JSONL/lists (`redist_out=`, `redist_lst=`, `noredist_lst=`), and `arc.groups` skeleton (`emit_groups=`, one token per line).

## Usage

```bash
# Dry-run inventory + nested inspection (clean rc=0, NO archive created)
arc a --fpm=repack:dry_run=1 plan.arc ./MyGame

# Emit JSON report + nested JSONL + redist lists + arc.groups skeleton
arc a --fpm=repack:dry_run=1,out=repack.json,nested_out=nested.jsonl,redist_out=redist.jsonl,redist_lst=redist.lst,noredist_lst=noredist.lst,emit_groups=repack.groups plan.arc ./MyGame

# Inspect an existing archive (extension + size only, magic_ok=null)
arc l --fpm=repack:out=list_repack.json MyGame.arc
```

## Options

Options follow `--fpm=repack:` separated by `,` or `;`:

| Option | Default | Description |
|---|---|---|
| `dry_run=1\|0` | `0` | Print report and stop cleanly (`FPM_ACTION_STOP`, `rc=0`) before writing any archive. |
| `out=<path>` | *(none)* | Write structured JSON inventory report (includes `nested.count`, `by_kind`, `top20`, `suggested_chain`). |
| `emit_groups=<path>` | *(none)* | Write a FreeArc `arc.groups` skeleton for detected families (one token per line). |
| `nested=1\|0` | `1` | Enable bounded nested-container inspection (`0` = fast 32-byte classification only). |
| `depth=1\|0` | `1` | `1` parses ZIP EOCD/Central Directory and UE `.pak` footer; `0` checks header magic only. |
| `maxcd=<size>` | `1m` | Maximum ZIP Central Directory bytes read (`k`/`m` suffix allowed, up to `64m`). |
| `nested_out=<path>` | *(none)* | Write per-file nested-container JSONL (`path`, `kind`, `magic_ok`, `size`, `hint_cls`, optional `zip`/`ue_pak` details + `summary`). |
| `redist_out=<path>` | *(none)* | Write per-file redist/runtime-dll JSONL (`path`, `role`, `family`, `arch`, `pe_ok`, `has_rsrc`, `file_version`, `product_version`, `duplicate_of` + `summary`). |
| `redist_lst=<path>` | *(none)* | Write installer-only relative path list (safe to exclude or pack separately). |
| `noredist_lst=<path>` | *(none)* | Write non-installer relative path list (retains `runtime-dll`s needed at runtime). |
| `cls_dir=<dir>` | host exe dir | Scan only this directory for installed `cls-*.so` / `cls-*.dll` plugins (deterministic override). |

## Build

```bash
make -C fpm repack win64
```

Outputs: `fpm/build/linux/fpm-repack.so` and `fpm/build/win64/fpm-repack.dll`.
