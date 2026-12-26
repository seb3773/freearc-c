# `fpm-rinex` — GNSS RINEX / CRINEX Metadata & Completeness Plugin

Autonomous, zero-dependency **FPM** plugin (`FPM_CAP_HOOK | FPM_CAP_PRE_ADD`) for inspecting plain GNSS **RINEX v2/v3/v4** (`.rnx`, `.obs`, `.??o`, ...) and Compact RINEX **CRINEX v1.0 / v3.0** (`.crx`, `.??d`) files during archiving (`arc` pre-add) or extraction (`unarc x`/`e`).

It does **not** link `rnx2crx` / `crx2rnx` from [`cls-hatanaka`](../../cls/cls-hatanaka/). Non-RINEX files are rejected immediately by a 256-byte header probe.

## What It Extracts

- **Format & version**: `rnx2`, `rnx3`, `rnx4`, `crx1`, `crx3`, `crinex_version`, `rinex_version`, `file_type` (`O`, `N`, `M`, ...), `sat_sys`.
- **Station & timing**: `MARKER NAME`, `INTERVAL`, `TIME OF FIRST OBS`, `TIME OF LAST OBS`, time system (`GPS`, `GLO`, `GAL`, `BDT`, `UTC`, ...).
- **Observables (both variants)**:
  - RINEX 2 `# / TYPES OF OBSERV` (2-char codes, multi-line continuations)
  - RINEX 3/4 `SYS / # / OBS TYPES` (3-char codes per constellation, multi-line continuations)
- **Compression hint**: recommends `hatanaka+lzma` for uncompressed observation (`O`) files, `lzma` for already Hatanaka-compact `.crx` files, and `ppmd / lzma:max` for other RINEX types.

## Optional Body Scan (`body=1`)

For observation (`O`) files with `END OF HEADER`, setting `body=1` scans epochs on **both** plain RINEX (2/3/4) and Compact RINEX (CRINEX 1.0 & 3.0):

- Reconstructs CRINEX differential epoch headers (`&` in CRX 1.0, `>` in CRX 3.0) and skips CRINEX 3.0 leading `&` lines.
- Handles event flags properly:
  - `0`, `1`: counted as observation epochs (`1` also increments `power_failures`).
  - `2..5`: counted as `special_events` (not epochs); flag `4` updates observable definitions and increments `header_updates`.
  - `6`: counted as `cycle_slips` (not epochs).
- Reports `first_body_epoch`, `last_body_epoch`, `gaps`, `duplicates`, `truncated`, `body_errors`, and `complete`:
  - `yes`: `first_obs`, `last_obs`, and `interval` are valid, `epochs == expected_epochs`, no gaps, no duplicates, no truncation, and no body errors.
  - `no`: `first_obs`, `last_obs`, and `interval` are valid, and epoch count/gaps/duplicates/truncation do not match.
  - `unknown`: `first_obs`, `last_obs`, or `interval` is missing/invalid, `body=0`, or body parsing encountered errors.

## Options

Pass options after `--fpm=rinex:`:

| Option | Default | Values | Description |
|---|---|---|---|
| `fmt` | `jsonl` | `jsonl` \| `csv` | Sidecar output format |
| `out` | `<archive>.rinex.<fmt>` | `<path>` \| `none` \| `-` | Output path (honors `--checksum-stem` by default); `none`/`-` logs summary only |
| `body` | `0` | `0` \| `1` | Scan body epochs for completeness, gaps, and event flags |
| `dry_run` | `0` | `0` \| `1` | Analyze before creating the archive and stop cleanly (`rc=0`) |

## Usage

```bash
# Fast header-only inventory (default JSONL sidecar: campaign.arc.rinex.jsonl)
arc a --fpm=rinex campaign.arc ./gnss_data

# Full epoch completeness check + CSV output without writing an archive
arc a --fpm=rinex:body=1,fmt=csv,dry_run=1,out=report.csv campaign.arc ./gnss_data

# Post-extraction audit (skips entries kept by -n or failed writes)
arc x --fpm=rinex:body=1,out=audit.jsonl campaign.arc -dp./out
```

## Notes

- On `arc l` / `v` / `t`, file contents are not on disk, so only `arc` (`a`/`m`/`M`/`u`/`f`) and `unarc` (`x`/`e`) inspect RINEX headers/bodies.
- Both LF (`\n`) and CRLF (`\r\n`) line endings are supported, as well as the DOS EOF marker (`0x1A`).
- In JSONL mode, each RINEX file produces a `{"type":"rinex",...}` line followed by a final `{"type":"summary",...}` line.

