# fpm-1c

> Русская документация: [`README.ru.md`](README.ru.md)

Zero-dependency FreeArc Plugin Module (FPM) for **1C:Enterprise** backup inventory and cold-backup verification — built as a small tribute to FreeArc's Russian-speaking roots and the 1C developer/admin community.

Inspects 1C file headers without reading business tables, user records, or dump payloads; never launches `1cv8`; never locks bases; never replaces `/DumpIB`.

- **Capabilities**: `FPM_CAP_HOOK | FPM_CAP_PRE_ADD`
- **Stages**:
  - `PRE_ADD` (supports `dry_run=1` and `live=fail` abort **before** compressing multi-gigabyte `.1CD` files)
  - `ADD` (deduped after `PRE_ADD`; on `m`/`M`, host emits FPM before `unlink`)
  - `LIST` (`disk_path` empty -> classifies by name/extension only, `status="no_source"`)
- **Zero external dependencies**: reuses [`../common/sha256.h`](../common/sha256.h) for streaming SHA-256 (`1 MiB` heap buffer).

## Recognized Files (case-insensitive name + magic check)

| File | `kind` | Validation (v1, `deep=0`) |
|---|---|---|
| `1Cv8.1CD` | `ib` | `1CDBMSV8` signature, version (`8.x.x.x`), `pages`, `pagesize` (`4096` before `8.3.8`; power-of-2 `4K..64K` on `8.3.8+`), `uint64` `size_ok` / `size_aligned` |
| `1Cv8ddb.1CD` | `config_store` | Same `1CD` checks |
| `1Cv8tmp.1CD` | `temp_db` | Same `1CD` checks; emitted to `.1c.skip-temp` |
| Other `*.1CD` (e.g. `1Cv8snc.1CD`) | `satellite_db` | Same `1CD` checks |
| `1Cv8.1CL` / `*.1CL` | `lock` | Name match; emitted to `.1c.skip-temp` |
| `1Cv8tmp.1CL` | `temp_lock` | Name match; emitted to `.1c.skip-temp` |
| `*.dt` | `dump` | `1CIBDmpF` + ASCII generation digit (`'0'`=8.0, `'1'`=8.1, `'2'`=8.2, `'3'`=8.3; `'4'..'9'` flagged `future_version:true`) |
| `*.cf`, `*.cfe`, `*.epf`, `*.erf`, `*.cfu` | `config`, `extension`, `epf`, `erf`, `config_update` | 16-byte 1C v8 container header plausibility (`next_page_addr`, `page_size`, `storage_ver`, `reserved`) |

## Cold-Backup (`live=`) Detection

When a `1Cv8.1CD` (or `1Cv8ddb.1CD`) is processed, `fpm-1c` checks for sibling `1Cv8.1CL`, `1Cv8tmp.1CD`, and `1Cv8tmp.1CL` files:
1. Across `FPM_ENTRY` paths in the same directory; **and**
2. Directly on disk (read-only case-insensitive directory scan in the parent of `disk_path`), so hot backups are still detected even if the user passed `-x*.1CL` or `-x1Cv8tmp.*`!

- `live=warn` *(default)*: logs a warning and archives anyway (`live_hint` always written).
- `live=fail`: returns `FPM_ACTION_ABORT` in `PRE_ADD` **before** hashing or compressing the `.1CD`.
- `live=off`: disables live-file warnings/aborts.

## Usage

```bash
# Default backup inventory + cold-backup warning + SHA-256
arc a -m5 --fpm=1c backup-1c.arc /srv/1c/

# Refuse to archive if a lock/temp file sits beside any 1Cv8.1CD
arc a -m5 --fpm=1c:live=fail,lists=1 backup-1c.arc /srv/1c/

# Fast dry-run inventory without hashing multi-GB .1CD files
arc a --fpm=1c:dry_run=1,hash=0 backup-1c.arc /srv/1c/

# LIST mode (name/extension only -> status="no_source")
arc l --fpm=1c backup-1c.arc
```

## Outputs

All outputs are written atomically (same-directory temp + `fsync`/`_commit` + `rename`/`MoveFileExW`), UTF-8 LF, files only for `@listfile`:

- `<base>.1c.jsonl` — one JSON line per 1C file plus a trailing `{"record":"summary",...}` line.
- `<base>.1c.bases` — `1Cv8.1CD` / `1Cv8ddb.1CD` paths (when `lists=1` and non-empty).
- `<base>.1c.dumps` — `.dt` dump paths (when `lists=1` and non-empty).
- `<base>.1c.skip-temp` — `1Cv8tmp.*` and `*.1CL` paths (ready for `-x@...`).

## Options

| Option | Default | Description |
|---|---|---|
| `out=<path>\|none\|-` | `<archive>.1c.jsonl` | Explicit JSONL path (honors `--checksum-stem`), or `none`/`-` for log summary only. |
| `stem=1\|0` | *(`--checksum-stem`)* | Strip `.arc`/`.sfx`/`.run`/`.exe`/`.bin` from default output basename. |
| `deep=0` | `0` | Reserved for v2 (`deep=1` is rejected cleanly in v1). |
| `hash=sha256\|0` | `sha256` | Streaming SHA-256 of `.1CD`/`.dt`/`.cf*` (`0` skips hashing for instant multi-GB inventories). |
| `live=warn\|fail\|off` | `warn` | Reaction when lock/temp files exist beside a `1Cv8.1CD` / `1Cv8ddb.1CD`. |
| `lists=1\|0` | `1` | Write `.1c.bases`, `.1c.dumps`, `.1c.skip-temp`. |
| `dry_run=0\|1` | `0` | Stop cleanly (`rc=0`) in `PRE_ADD` without writing any archive. |
| `soft=1\|0` | `1` | Warn instead of failing on sidecar I/O errors. |

## Limitations & Privacy

- `size_ok` checks `(uint64_t)pages * pagesize == size`; it does **not** validate logical 1C table integrity.
- SQL/PostgreSQL client-server infobases have no `1Cv8.1CD` (only `.dt` dumps and `.cf*` configs appear).
- Does **not** scan running processes (`1cv8`/`rphost`) in v1 to avoid cross-base false positives on shared servers.
- Zero business data, user names, or dump contents are ever read or written to sidecars.

## Build

```bash
make -C fpm 1c win64
```

Outputs: `fpm/build/linux/fpm-1c.so` and `fpm/build/win64/fpm-1c.dll`.

