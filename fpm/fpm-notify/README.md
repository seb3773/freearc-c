# fpm-notify

FreeArc Plugin Module (FPM) that delivers completion and error notifications (`FPM_ARCHIVE_END`) for long backups, cron jobs, and CI pipelines.

Because FreeArc-c invokes `FPM_ARCHIVE_END` even on error exits (`CHECK(...)` / `rc != 0` via `atexit` in `arc` and `PROCESS::quit` in `unarc`), alerts fire reliably on failure. By default, notification delivery errors return **`FPM_ERROR_SOFT`** so an unreachable webhook or missing `notify-send` never fails an archive that already succeeded.

## Usage

```bash
# Log summary on completion or error
arc a --fpm=notify backup.arc ./data

# Notify only on error via shell command (reads FPM_* environment variables)
arc a --fpm='notify:on=error,cmd=/usr/local/bin/alert.sh' backup.arc ./data

# POST JSON summary to a webhook (POSIX; uses curl -fsS -m 5)
arc a --fpm='notify:url=https://ntfy.example/backups,tag=nightly' backup.arc ./data

# Desktop notification (notify-send) or POSIX syslog
arc a --fpm=notify:desktop=1 backup.arc ./data
arc a --fpm=notify:syslog=1 backup.arc ./data
```

## Options

Options follow `--fpm=notify:` separated by `,` or `;`:

| Option | Default | Description |
|---|---|---|
| `on=always\|ok\|error` | `always` | Trigger filter. |
| `cmd=<command>` | *(none)* | Command executed with `FPM_*` environment variables (archive paths are never shell-interpolated). |
| `url=<http(s)://...>` | *(none)* | Webhook endpoint receiving a JSON summary via `curl` (`http://` / `https://` only). |
| `desktop=1\|0` | `0` | Send desktop notification on POSIX (tries `libnotify.so.4` via `dlopen` first, falls back to `notify-send`). |
| `syslog=1\|0` | `0` | Log summary to POSIX `syslog`. |
| `tag=<label>` | *(empty)* | Optional prefix label included in title/JSON. |
| `soft=1\|0` | `1` | Return `FPM_ERROR_SOFT` on delivery failure instead of failing the command. |

## Environment Variables (`cmd=`)

`FPM_CMD`, `FPM_ARCHIVE`, `FPM_FIRST_VOLUME`, `FPM_STATUS` (`ok`/`error`), `FPM_EXIT_CODE`, `FPM_ELAPSED_MS`, `FPM_ENTRIES`, `FPM_FILES`, `FPM_DIRS`, `FPM_SKIPPED`, `FPM_ERRORS`, `FPM_ORIG_BYTES`, `FPM_PACKED_BYTES`, `FPM_RATIO`, `FPM_VOLUMES`, `FPM_MESSAGE`.

## Build

```bash
make -C fpm all win64
```

Outputs: `fpm/build/linux/fpm-notify.so` and `fpm/build/win64/fpm-notify.dll`.
*(Note: on Windows x64, `cmd=` and log output are supported natively; `desktop=`, `syslog=`, and `url=` are POSIX-only and return `FPM_ERROR_SOFT` on Win64.)*
