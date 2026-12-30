# fpm-probe

FreeArc Plugin Module (FPM) pre-flight corpus analyzer that answers *"how should I compress this directory?"* before spending CPU time.

Runs during **`FPM_STAGE_PRE_ADD`** using fast sampled reads (head + middle + tail windows, default `64 KiB` each — never reads entire multi-GB files) and reports:

- Size-weighted **Shannon entropy** (`0.00..8.00` bits/byte)
- Category breakdown (`text/code`, `executable/bin`, `audio/pcm`, `image/texture`, `zip/png/deflate`, `already_compressed`, `data/other`)
- Probable **duplicate files** (exact size + sampled `XXH3-64` fingerprint via vendored [`xxhash.h`](../../cls/third_party/xtool/xxhash/xxhash.h)), or **exact BLAKE3-confirmed duplicates** with `exact=1` (lazy full [`b3.h`](../common/b3.h) hashing only on `(size, sample_xxh3)` collisions; `dup_out=<path>` JSONL export)
- Actionable FreeArc-c **recommendations** (`-m` profile, `-nobitexact`, `-ms`), split cleanly into:
  - **`--auto-cls`** candidates (strictly aligned with `kAutoClsOrder` in `src/arc.cpp`: `cso`, `minecraftw`, `hatanaka`, `pco`, `ecm`, `pcap`, `dds`, `ktx2`, `mesh`, `wwise`, `wavpack`, `brunsli`, `ppa`, `paia`, `raw16`, `packpnm`, `precomp2`, `nest`)
  - **explicit `-m` CLS** codecs (`dispack`, `flac`, `zipnn`, `balrogg`, `mp12`/`unpackmp2`, `pja`, `bitshuffle`, `precomp`, `reflate`, `webp`)
  - **installed-CLS detection** via shared `fpm/common/cls_detect.h` (filename-only scan of `cls_dir=` or host exe dir + Unix lib dirs; flags `[missing]` plugins and lists available general-purpose codecs like `lzma2`, `bsc`, `mcm`, `tovyct`, `lz6`, `zxc`)

## Usage

```bash
# Analyze only (clean exit rc=0, NO archive created!)
arc a --fpm=probe:dry_run=1 report.arc ./data

# Analyze and save a full JSON report
arc a --fpm=probe:dry_run=1,out=probe.json report.arc ./data

# Analyze and confirm exact duplicates via lazy full BLAKE3
arc a --fpm=probe:dry_run=1,exact=1,dup_out=dups.jsonl report.arc ./data

# Analyze with larger sample window and proceed directly to archiving
arc a --fpm=probe:sample_kb=128 backup.arc ./data
```

## Options

Options follow `--fpm=probe:` separated by `,` or `;`:

| Option | Default | Description |
|---|---|---|
| `dry_run=1\|0` | `0` | Print report and stop cleanly (`FPM_ACTION_STOP`, `rc=0`) before writing the archive. |
| `sample_kb=N` | `64` | Sample window size in KiB per region (head / middle / tail; max `1024`). |
| `out=<path>` | *(none)* | Optional path to write the full JSON report (includes `cls_scan`, `auto_cls`, `explicit_cls`, `missing_cls`, `general_cls_available`). |
| `cls_dir=<dir>` | host exe dir | Scan only this directory for installed `cls-*.so` / `cls-*.dll` plugins (deterministic override). |
| `exact=0\|1` | `0` | Confirm duplicate collisions with full BLAKE3-256 hashing (`common/b3.h`, lazy — only reads collided files in full). |
| `dup_out=<path>` | *(none)* | Write JSONL duplicate groups report (`kind="dup_group"`, `size`, `sample_xxh3`, `blake3` when `exact=1`, `count`, `wasted_bytes`, `paths[]` + summary). |

## Build

```bash
make -C fpm all win64 riscv64
```

Outputs: `fpm/build/linux/fpm-probe.so`, `fpm/build/win64/fpm-probe.dll`, and `fpm/build/linux-riscv64/fpm-probe.so`.

