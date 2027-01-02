# FreeArc Plugin Modules (`fpm/`)

This directory holds **FreeArc Plugin Modules (FPM)** — high-level extension plugins that sit *above* the stream-level [`cls/`](../cls/) compression codecs.

Whereas a `cls-*` plugin transforms a byte stream inside a solid block, an `fpm-*` plugin integrates with archive-level operations (manifests, sidecars, verification, hooks, and future external containers, remote storage backends, or key providers) **without modifying the `.arc` format**.

For the full ABI v1 specification, C SDK example, security model, and binary size measurements, see [**`FPM.md`**](../FPM.md) ([Русская версия](../FPM.ru.md)) at the repository root.

## Layout

```text
fpm/
├── fpm.h                # Public C ABI v1 header (FpmMain, callbacks, packed structs)
├── fpm-exports.map      # Linker version script exporting only FpmMain
├── Makefile             # Build targets for bundled FPM plugins (Linux & Win64)
├── README.md            # This overview
└── common/              # Shared header-only helpers (b3.h, blake2b.h, cls_detect.h, crc32.h, ed25519.h, fpm_util.h, gzip_stream.h, lang_detect.h, md5.h, sha256.h, sha512.h, utf8.h)
└── fpm-manifest/        # Pilot plugin: JSONL / CSV archive manifest sidecar
    ├── fpm-manifest.cpp
    └── README.md
└── fpm-xattr/           # Extended attributes (POSIX xattrs / Win32 attrs) sidecar
    ├── fpm-xattr.cpp
    └── README.md
└── fpm-notify/          # Completion & error notifications (cmd/webhook/libnotify/syslog)
    ├── fpm-notify.cpp
    └── README.md
└── fpm-hash/            # Streaming in-flight BLAKE3 / SHA-256 / MD5 / SFV / XXH3-64 / XXH3-128 volume sidecars
    ├── fpm-hash.cpp
    └── README.md
└── fpm-pathcheck/       # Cross-platform path & collision validator (pre_add + audit)
    ├── fpm-pathcheck.cpp
    └── README.md
└── fpm-probe/           # Pre-flight entropy, duplicate & CLS recommender (dry_run)
    ├── fpm-probe.cpp
    └── README.md
└── fpm-filehash/        # Per-file BLAKE3 / SHA-256 / MD5 / SFV / XXH3-64 / XXH3-128 writer & verifier
    ├── fpm-filehash.cpp
    └── README.md
└── fpm-repack/          # Game-directory repack inventory & arc.groups generator
    ├── fpm-repack.cpp
    └── README.md
└── fpm-rinex/           # GNSS RINEX/CRINEX header & epoch completeness inspector
    ├── fpm-rinex.cpp
    └── README.md
└── fpm-metrics/         # Command-level JSON / JSONL / Prometheus textfile metrics
    ├── fpm-metrics.cpp
    └── README.md
└── fpm-fits/            # FITS/FITS.GZ astronomy header & HDU cataloger
    ├── fpm-fits.cpp
    └── README.md
└── fpm-fastq/           # Streaming FASTQ/FASTQ.GZ QC stats (BGZF-aware, O(1) RAM)
    ├── fpm-fastq.cpp
    └── README.md
└── fpm-geo/             # TIFF/BigTIFF/GeoTIFF IFD & GeoKeys cataloger (zero pixels)
    ├── fpm-geo.cpp
    └── README.md
└── fpm-selective/       # Selective game-tree classifier & @listfile exporter (rules + heuristics)
    ├── fpm-selective.cpp
    └── README.md
└── fpm-exif/            # Zero-dependency JPEG/PNG/TIFF/WebP/GIF metadata & EXIF auditor
    ├── fpm-exif.cpp
    └── README.md
└── fpm-dicom/           # Privacy-safe DICOM Part 10 header & series cataloger
    ├── fpm-dicom.cpp
    └── README.md
└── fpm-1c/              # 1C:Enterprise backup inventory & lock checker (EN + RU docs)
    ├── fpm-1c.cpp
    ├── README.md
    └── README.ru.md
└── fpm-charset/         # UTF-8 path, Cyrillic NFC/case & legacy text encoding auditor (EN + RU docs)
    ├── fpm-charset.cpp
    ├── README.md
    └── README.ru.md
└── fpm-hdf5/            # Zero-dependency HDF5 / NetCDF-4 / MAT v7.3 / NetCDF Classic cataloger
    ├── fpm-hdf5.cpp
    └── README.md
└── fpm-sign/            # Zero-dependency Minisign-compatible Ed25519 signing & pre-extraction verification
    ├── fpm-sign.cpp
    └── README.md
└── fpm-ignore/          # Zero-dependency .arcignore / .gitignore & size-based PRE_ADD filter
    ├── fpm-ignore.cpp
    └── README.md
└── fpm-convert/         # External archive container converter (static libarchive 3.8.12 + 7z/unar fallback)
    ├── fpm-convert.cpp
    └── README.md
```

## Bundled Plugins

| Plugin | Capabilities | Description |
|---|---|---|
| [`fpm-manifest`](fpm-manifest/) | `FPM_CAP_HOOK` | Writes a JSONL or CSV sidecar inventory (`archive`, `entry`, `summary`, including per-block `compressor`) during `arc` (`a`/`m`/`M`/`u`/`f`/`d`/`j`) and `unarc` (`l`/`v`/`lt`/`lb`/`t`/`x`/`e`/`p`). |
| [`fpm-xattr`](fpm-xattr/) | `FPM_CAP_HOOK` | Saves and restores POSIX extended attributes (`llistxattr`/`lgetxattr`/`lsetxattr`, safe `user.*` default) or Win32 portable file attributes via a JSONL sidecar (`<archive>.xattr` / `<stem>.xattr`), respecting `-n` / skipped entries. |
| [`fpm-notify`](fpm-notify/) | `FPM_CAP_HOOK` | Completion/error alerts (`on=always\|ok\|error`) via `cmd=` (`FPM_*` env vars), JSON webhook (`curl`), POSIX `libnotify.so.4` (fallback `notify-send`), or `syslog`. Guaranteed on `rc != 0`; returns `FPM_ERROR_SOFT` by default. |
| [`fpm-hash`](fpm-hash/) | `FPM_CAP_HOOK`, `FPM_CAP_ARC_TAP` | In-flight streaming BLAKE3 (`.b3`), SHA-256 (`.sha256`), MD5 (`.md5`), SFV/CRC-32 (`.sfv`), XXH3-64 (`.xxh3`), and/or XXH3-128 (`.xxh128`) volume sidecars via `FPM_ARC_BYTES` (single pass, zero second disk read, multi-volume aware, `repack`/`all`, `eol=`, `mode=`). |
| [`fpm-pathcheck`](fpm-pathcheck/) | `FPM_CAP_HOOK`, `FPM_CAP_PRE_ADD` | Detects invalid UTF-8, Windows reserved/forbidden names, trailing dots/spaces, case collisions, long paths, and escaping symlinks (`warn`/`skip`/`abort` before writing on `arc`, audit on `unarc`). |
| [`fpm-probe`](fpm-probe/) | `FPM_CAP_HOOK`, `FPM_CAP_PRE_ADD` | Fast sampled pre-flight analyzer (Shannon entropy, categories, sampled `XXH3-64` or opt-in `exact=1` full **BLAKE3** duplicates + `dup_out=`, installed-CLS scanner via `common/cls_detect.h` covering all 61 bundled `cls-*` plugin names (with the 18-plugin `--auto-cls` allowlist), `--auto-cls` vs explicit `-m` recommendations, `cls_dir=`, `dry_run=1` clean stop). |
| [`fpm-filehash`](fpm-filehash/) | `FPM_CAP_HOOK` | Per-file BLAKE3 (`.files.b3`), SHA-256 (`.files.sha256`), MD5 (`.files.md5`), SFV/CRC-32 (`.files.sfv`), XXH3-64 (`.files.xxh3`), and/or XXH3-128 (`.files.xxh128`) checksum lists compatible with `b3sum`/`sha256sum`/`md5sum`/`xxhsum`/RSFV/QuickSFV/RapidCRC/NewCrc, with post-extract verification (`check=<path>`, `-n` aware). |
| [`fpm-repack`](fpm-repack/) | `FPM_CAP_HOOK`, `FPM_CAP_PRE_ADD` | *(WIP)* Game-directory inventory (21 families incl. `dispack`, `wwise`/`.wem`/`FSB5`, `flac`, `balrogg`/`mp12`, `zipnn`, `mesh`, `pja`/`ppa`/`paia`/`raw16`, `cso`/`ecm`, `pco`/`minecraftw`/`pcap`/`hatanaka`), installed-CLS scanner (`common/cls_detect.h`, `cls_dir=`), bounded nested-container inspector (ZIP CD/bit-3, UE `.pak`, `.Z`), redist/PE `VERSIONINFO` audit, and `arc.groups` export (`dry_run=1`, `LIST`). |
| [`fpm-rinex`](fpm-rinex/) | `FPM_CAP_HOOK`, `FPM_CAP_PRE_ADD` | GNSS RINEX v2/v3/v4 & CRINEX v1.0/v3.0 metadata parser (`MARKER NAME`, `INTERVAL`, first/last obs, obs types) with opt-in `body=1` epoch completeness, gaps, and event flags (`dry_run=1`, JSONL/CSV). |
| [`fpm-metrics`](fpm-metrics/) | `FPM_CAP_HOOK` | Exports command-level metrics on `FPM_ARCHIVE_END` (including errors) in JSON, JSONL append history, or Prometheus textfile `.prom` format with atomic writes and `soft=1` default. |
| [`fpm-fits`](fpm-fits/) | `FPM_CAP_HOOK`, `FPM_CAP_PRE_ADD` | Zero-CFITSIO FITS / `.fits.gz` header & HDU cataloger (80-char cards, 2880-byte blocks, zero pixel loading, `.fitscat.jsonl`, `dry_run=1`, `LIST` mode). |
| [`fpm-fastq`](fpm-fastq/) | `FPM_CAP_HOOK`, `FPM_CAP_PRE_ADD` | Constant-memory streaming FASTQ / `.fastq.gz` (concatenated gzip / BGZF) QC stats (reads, bases, lengths, GC%, Phred `+33`/`+64`/`ambiguous`, no sequences stored, `dry_run=1`, `LIST` mode). |
| [`fpm-geo`](fpm-geo/) | `FPM_CAP_HOOK`, `FPM_CAP_PRE_ADD` | Zero-dependency TIFF v42 / BigTIFF v43 / GeoTIFF IFD cataloger (`GeoKeys 34735/34736/34737`, `bbox` tiepoint+scale/transform, `GDAL_NODATA`, `cls-raw16` scope-aware hints, `.geocat.jsonl`, `dry_run=1`, `LIST` mode). |
| [`fpm-selective`](fpm-selective/) | `FPM_CAP_HOOK`, `FPM_CAP_PRE_ADD` | Game-tree selective classifier (`rules=` + shared `common/lang_detect.h` context-guarded heuristics, multi-label scoring, `keep_lang=`, `lang=`, `minconf=`) exporting UTF-8 files-only `@listfile`s (`.selective.{required,optional,lang-*,4k,dlc,bonus,soundtrack,artbook,tools}`) and `.selective.jsonl` (`dry_run=1`, `ADD`, `LIST`). |
| [`fpm-exif`](fpm-exif/) | `FPM_CAP_HOOK`, `FPM_CAP_PRE_ADD` | Zero-dependency JPEG/PNG/TIFF/WebP/GIF metadata & EXIF auditor (64-bit `fseeko` skipping pixels & far `IFD0`, `gps=0` privacy default, `has_xmp`/`has_icc`/`has_comment`/`has_thumb`/`has_anim`/`metadata_bytes`, `list=`, `fail=gps\|meta`, JSONL/CSV, `dry_run=1`, `LIST` `no_source`). |
| [`fpm-dicom`](fpm-dicom/) | `FPM_CAP_HOOK`, `FPM_CAP_PRE_ADD` | Zero-dependency privacy-safe DICOM Part 10 cataloger (Explicit/Implicit LE, Explicit BE, Deflated detection, `SQ` undef-length skipping, stops before `PixelData`, `pii=0` default, salted SHA-256 `hashuid=1`, study/series aggregation, `.dicomcat.jsonl`, `dry_run=1`, `LIST` `no_source`). |
| [`fpm-1c`](fpm-1c/) | `FPM_CAP_HOOK`, `FPM_CAP_PRE_ADD` | Zero-dependency **1C:Enterprise** backup inventory & cold-backup checker (`1CD` `1CDBMSV8` 4K/8K–64K, `.dt` `1CIBDmpF0..3`, `.cf`/`.cfe`/`.epf`/`.erf`/`.cfu` headers, disk+entry `live=warn\|fail\|off` catching `.1CL`/`1Cv8tmp.*` even under `-x`, streaming SHA-256, `.1c.jsonl` & `@listfile`s, EN + [`RU`](fpm-1c/README.ru.md) docs). |
| [`fpm-charset`](fpm-charset/) | `FPM_CAP_HOOK`, `FPM_CAP_PRE_ADD` | Zero-ICU UTF-8 path (`raw_path_hex` JSONL-safe), Cyrillic NFC/case-collision, and legacy text encoding auditor (`CP1251`, `CP866`, `KOI8-R`, `ISO-8859-5`, `UTF-16`, `CP437` `.nfo` guard, `scan=<dir>`, `fail=off\|names\|any`, shared `common/utf8.h`, EN + [`RU`](fpm-charset/README.ru.md) docs). |
| [`fpm-hdf5`](fpm-hdf5/) | `FPM_CAP_HOOK`, `FPM_CAP_PRE_ADD` | Zero-dependency **HDF5 / NetCDF-4 / MATLAB v7.3 / NetCDF Classic** (`CDF-1/2/5`) metadata cataloger (superblock v0–v3 + userblock, `OHDR` v1/v2 + `OCHK` + shared msgs, `TREE`/`SNOD`/`HEAP` + dense `FRHP`/`FHDB`/`FHIB` + `BTHD`/`BTIN`/`BTLF`, layouts v1–v4, filters v1/v2, `GCOL` `vlen` attrs, `.h5cat.jsonl`, `dry_run=1`, `LIST` `no_source`). |
| [`fpm-sign`](fpm-sign/) | `FPM_CAP_HOOK`, `FPM_CAP_ARC_TAP`, `FPM_CAP_PRE_ADD` *(keygen dry-run)* | Zero-dependency **Minisign-compatible Ed25519** archive signing & pre-extraction verification (`.minisig` prehashed `"ED"`, in-flight `FPM_ARC_BYTES` hashing, multi-volume sign & verify, fail-closed before extraction, `keygen=` `0600` POSIX, rejects scrypt `"Sc"` keys in v1). |
| [`fpm-ignore`](fpm-ignore/) | `FPM_CAP_HOOK`, `FPM_CAP_PRE_ADD` | Zero-dependency **`.arcignore` / `.gitignore`** and size-based `PRE_ADD` file filter (negation `!`, `**`, `dir/`, anchoring `/`, `preset=dev\|cache\|all`, `max_size=`/`min_size=`/`skip_empty=`, `dry_run=1` preview, JSONL `out=`). |
| [`fpm-convert`](fpm-convert/) | `FPM_CAP_HOOK`, `FPM_CAP_CONTAINER` | Converts external archives (`.zip`, `.7z`, `.tar.*`, `.rar`, `.iso`, `.cab`, ...) into standalone `.arc` archives in one step (`arc a --fpm=convert out.arc input.7z -m5`); statically embeds minimal read-only `libarchive 3.8.12` (reusing `zlib`/`bzip2`/`zstd`/`lz4` + decoder-only `xz 5.8.5`, zero external deps) with optional `7z`/`unar` CLI fallback (no shell) for encrypted archives and anti-zip-slip / zip-bomb guards. |

## Building

```bash
# Linux x86_64 -> fpm/build/linux/fpm-manifest.so
make -C fpm

# Windows x64 (MinGW-w64) -> fpm/build/win64/fpm-manifest.dll
make -C fpm win64

# Clean build artifacts
make -C fpm clean
```

## Quick Usage

Place built plugins in `<exe_dir>/fpm/` (or `<exe_dir>/`), or pass `--fpm-dir=<dir>` / an explicit file path:

```bash
arc a --fpm=manifest backup.arc ./data
arc a --fpm-dir=./fpm/build/linux --fpm=manifest:fmt=csv,out=inv.csv backup.arc ./data
arc l --fpm=manifest backup.arc

# List detected plugins & show concise options help (never searches CWD)
arc --fpm-dir=./fpm/build/linux --list-fpm
arc --fpm-dir=./fpm/build/linux --fpm-info sign
```

> **Security note:** Unlike `--embed-cls`, FreeArc-c **never** auto-loads `fpm-*.so` / `fpm-*.dll` from the current working directory, and ignores `--fpm` / `--fpm-dir` entries coming from an auto-discovered `./arc.ini` (CWD). Use `[Default options]` in a trusted `arc.ini` (`-cfg`, `<exe_dir>/arc.ini`, or `/etc/arc.ini`), and disable per-command with `--no-fpm` / `--fpm-`.

## Adding a New Plugin

1. Create `fpm/fpm-<name>/` with your source file and a dedicated `README.md`.
2. Include `../fpm.h`, export only `FpmMain` (use `fpm-exports.map` on Linux), and register capabilities via `FPM_CB_SET_CAPS` during `FPM_INIT`.
3. Add a build target in `fpm/Makefile`.
4. See [`FPM.md`](../FPM.md#4-writing-your-own-c-plugin) for a minimal standalone C example (Rust and Free Pascal examples are planned as follow-ups).

