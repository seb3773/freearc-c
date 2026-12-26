# `fpm-metrics` — Command-Level JSON / JSONL / Prometheus Metrics Exporter

Lightweight **FPM** plugin (`FPM_CAP_HOOK`) that exports command-level metrics on `FPM_ARCHIVE_END` — **including error exits** guaranteed by the host (`atexit`, `PROCESS::quit`, `PRE_ADD` abort).

It intentionally records only aggregate run statistics from `FpmArchiveSummary` (plus `method` and archive flags captured from `FPM_ARCHIVE_BEGIN`), never per-file details. It pairs naturally with `fpm-notify` (`notify` pushes alerts; `metrics` exposes state to collectors, cron dashboards, or CI).

## Atomic Writes & Error Policy

- `fmt=json` and `fmt=prom` write to `<dest>.tmp.<pid>` **in the same directory** as `<dest>` (avoiding `EXDEV`), call `fflush` + `fsync` (`_commit` on Windows), then atomically replace via `rename()` (or `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)` on Windows). Temporary files are removed on error.
- `fmt=jsonl` appends one compact JSON object per run (`ab`).
- `soft=1` is the default (`FPM_CB_SET_SOFT_FAIL` + `FPM_ERROR_SOFT`): a metrics write failure logs an error without failing an already completed archive command.

## Options

Pass options after `--fpm=metrics:`:

| Option | Default | Values | Description |
|---|---|---|---|
| `fmt` | `json` | `json` \| `prom` \| `jsonl` | Output format (auto-set to `prom` or `jsonl` when `out=` ends in `.prom` or `.jsonl` and `fmt=` is omitted) |
| `out` | `<archive>.metrics.<ext>` | `<path>` | Destination file (honors `--checksum-stem` when omitted) |
| `job` | *(empty)* | `<name>` | Optional low-cardinality `job` label (Prometheus) / field (JSON/JSONL) |
| `label_archive` | `0` | `0` \| `1` | Include `archive="<path>"` label in Prometheus output (disabled by default to keep cardinality low) |
| `soft` | `1` | `0` \| `1` | Warn instead of failing the host command on write error |

## Prometheus Textfile Metrics (`fmt=prom`)

All series are exported as `gauge` reflecting the **last completed run** (safe to overwrite atomically without persistent counter state or cross-process locking):

- `freearc_last_run_timestamp_seconds`
- `freearc_last_run_duration_seconds`
- `freearc_last_run_success` (`1` = ok, `0` = error)
- `freearc_last_run_exit_code`
- `freearc_last_run_orig_bytes`
- `freearc_last_run_packed_bytes`
- `freearc_last_run_ratio` *(omitted when `orig_bytes == 0`, never `NaN` or `0`)*
- `freearc_last_run_entries`
- `freearc_last_run_files`
- `freearc_last_run_dirs`
- `freearc_last_run_skipped`
- `freearc_last_run_errors`
- `freearc_last_run_volumes` *(on `unarc`, the host currently reports `1` even for multi-volume archives)*

Default labels: `cmd`, `status` (`ok` or `error`), plus optional `job` and opt-in `archive`.

## Usage

```bash
# Atomic JSON sidecar (<archive>.metrics.json)
arc a --fpm=metrics backup.arc ./data

# Prometheus node_exporter textfile collector (fmt auto-detected from .prom)
arc a --fpm=metrics:out=/var/lib/node_exporter/textfile_collector/freearc.prom,job=nightly backup.arc ./data

# Historical JSONL log paired with error alerts
arc a --fpm=metrics:out=/var/log/freearc.jsonl --fpm=notify:on=error backup.arc ./data
```

