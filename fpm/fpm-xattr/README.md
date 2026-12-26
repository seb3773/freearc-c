# fpm-xattr

FreeArc Plugin Module (FPM) that saves and restores extended metadata not stored natively in `.arc` containers via a JSONL sidecar (`<archive>.xattr`, or `<stem>.xattr` with `--checksum-stem` / `stem=1`):

- **Linux / POSIX**: extended attributes via `llistxattr` / `lgetxattr` / `lsetxattr` (binary values encoded in Base64). Never follows symlinks. Defaults to the safe `user.*` namespace unless `ns=all` or `security=1` is passed explicitly.
- **Windows x64**: portable Win32 file attributes (`READONLY`, `HIDDEN`, `SYSTEM`, `ARCHIVE`, `NOT_CONTENT_INDEXED`) via `GetFileAttributesW` / `SetFileAttributesW`.

## Usage

```bash
# Save extended attributes into backup.arc.xattr while archiving
arc a --fpm=xattr backup.arc ./data

# Restore extended attributes when extracting (respects -n / skipped files!)
arc x --fpm=xattr backup.arc -dp./out

# Match --checksum-stem naming (<stem>.xattr)
arc a --checksum-stem --fpm=xattr backup.arc ./data
arc x --checksum-stem --fpm=xattr backup.arc -dp./out

# Include security.* / trusted.* / system.* namespaces on POSIX (requires privileges)
arc a --fpm=xattr:ns=all backup.arc ./data
arc x --fpm=xattr:ns=all backup.arc -dp./out

# Explicit sidecar path
arc a --fpm=xattr:out=/tmp/meta.xattr backup.arc ./data
arc x --fpm=xattr:out=/tmp/meta.xattr backup.arc -dp./out
```

## Options

Options follow `--fpm=xattr:` separated by `,` or `;`:

| Option | Default | Description |
|---|---|---|
| `out=<path>` | `<archive>.xattr` | Explicit sidecar file path. |
| `stem=1\|0` | follow `--checksum-stem` | Override whether trailing `.arc` is stripped from default sidecar name. |
| `ns=user\|all` | `user` | POSIX xattr namespace filter. |
| `security=1\|0` | `0` | Alias for `ns=all`. |
| `optional=1\|0` | `0` | Log info instead of warning if sidecar is missing during extraction. |

## Safety Guarantees

- **No symlink following**: POSIX uses `llistxattr` / `lgetxattr` / `lsetxattr`.
- **Safe defaults**: `security.capability` and other privileged namespaces are ignored unless `ns=all` or `security=1` is passed explicitly.
- **Respects skipped files**: entries reported as `FPM_STATUS_SKIPPED` (e.g. `-n` / exclude patterns / user answered `n`) or `FPM_STATUS_ERROR` are never modified.
- **Directory ordering**: directory metadata is restored deepest-first at `FPM_ARCHIVE_END` so restrictive labels/attributes do not block child extraction.

## Build

```bash
make -C fpm all win64
```

Outputs: `fpm/build/linux/fpm-xattr.so` and `fpm/build/win64/fpm-xattr.dll`.

