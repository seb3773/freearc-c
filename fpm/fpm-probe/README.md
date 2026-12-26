# fpm-probe

FreeArc Plugin Module (FPM) pre-flight corpus analyzer that answers *"how should I compress this directory?"* before spending CPU time.

Runs during **`FPM_STAGE_PRE_ADD`** using fast sampled reads (head + middle + tail windows, default `64 KiB` each — never reads entire multi-GB files) and reports:

- Size-weighted **Shannon entropy** (`0.00..8.00` bits/byte)
- Category breakdown (`text/code`, `executable/bin`, `audio/pcm`, `image/texture`, `zip/png/deflate`, `already_compressed`, `data/other`)
- Probable **duplicate files** (exact size + sampled `XXH3-64` fingerprint via vendored [`xxhash.h`](../../cls/third_party/xtool/xxhash/xxhash.h))
- Actionable FreeArc-c **recommendations** (`-m` profile, `-nobitexact`, `-ms`, `--auto-cls`, and relevant CLS plugins such as `cls-reflate`, `cls-wavpack`, `cls-dds`)

## Usage

```bash
# Analyze only (clean exit rc=0, NO archive created!)
arc a --fpm=probe:dry_run=1 report.arc ./data

# Analyze and save a full JSON report
arc a --fpm=probe:dry_run=1,out=probe.json report.arc ./data

# Analyze with larger sample window and proceed directly to archiving
arc a --fpm=probe:sample_kb=128 backup.arc ./data
```

## Options

Options follow `--fpm=probe:` separated by `,` or `;`:

| Option | Default | Description |
|---|---|---|
| `dry_run=1\|0` | `0` | Print report and stop cleanly (`FPM_ACTION_STOP`, `rc=0`) before writing the archive. |
| `sample_kb=N` | `64` | Sample window size in KiB per region (head / middle / tail; max `1024`). |
| `out=<path>` | *(none)* | Optional path to write the full JSON report. |

## Build

```bash
make -C fpm all win64
```

Outputs: `fpm/build/linux/fpm-probe.so` and `fpm/build/win64/fpm-probe.dll`.

