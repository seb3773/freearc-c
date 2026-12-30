# fpm-convert

External container converter plugin (`FPM_CAP_HOOK | FPM_CAP_CONTAINER`, ABI v1).

Extracts external archives (`.zip`, `.7z`, `.tar.*`, `.rar`, `.iso`, `.cab`, `.cpio`, `.ar`, `.deb`, `.rpm`, `.xar`, `.lha`, `.arj`, `.wim`) into a host-managed temporary directory before `PRE_ADD` and `write_archive`, producing a standalone `.arc` archive readable by stock `unarc` without any plugin.

## Usage

> Note FreeArc's positional argument order: `<out.arc>` comes **before** `<input>`.

```bash
arc a --fpm=convert out.arc input.7z -m5
arc a --fpm=convert:keep_root=1 out.arc part1.zip part2.tar.gz -mzstd
arc a --fpm=convert:backend=7z,password=secret out.arc enc.7z -m5
arc a --fpm=convert --fpm=ignore --fpm=sign out.arc bundle.zip -m5
```

## Backends

Zero external library dependencies (no `libarchive.so` / `libarchive.dll` required on the host):
1. **Statically linked `libarchive 3.8.12`** (minimal read-only, default first choice in `auto`): built via `fpm/Makefile.convert` using vendored `xz 5.8.5` (`liblzma` decoder-only) and reusing `cls/third_party/{zlib,bzip2,zstd,lz4}`. Covers `.zip`, `.7z`, `.tar.*` (`gz`/`bz2`/`xz`/`zst`/`lz4`/`Z`), `.rar`/`.rar5` (unencrypted), `.iso`, `.cab`, `.cpio`, `.ar`/`.deb`, `.lha`. Entries are written directly by the plugin (never `archive_write_disk_new`) so security guards run before bytes hit disk.
   - Stripped binary sizes: Linux x64 **`544.8 KB`** (`libc.so.6`, `libstdc++.so.6`), Win64 **`1 208.5 KB`** (`KERNEL32.dll`, `msvcrt.dll`), Linux RISC-V 64 **`421.7 KB`**.
2. **`7z`** CLI fallback (no shell — `fork`/`execvp` or `CreateProcessW`): covers encrypted `.7z`/`.rar5` (since crypto libs like `nettle`/`OpenSSL`/`CNG` are intentionally omitted) and exotic formats.
3. **`unar`** CLI fallback (no shell): additional fallback when `libarchive` and `7z` are unavailable or fail.

## Security Guards

Enforced on **every** backend (always abort with `FPM_ACTION_ABORT`, even when `soft=1`):
- Rejects `..` path traversal, absolute paths, Windows drive letters, and control characters.
- Rejects escaping symlinks; default `symlinks=skip` omits all symlinks.
- Enforces `max_files` (default `100000`), `max_bytes` (default `16g`), and `max_ratio` (default `200`, with a `16 MiB` floor when not explicitly overridden).
- Skips non-regular special files (FIFOs, devices, sockets).
- Host cleans up temporary directories automatically on success, `CHECK` failure, or abort.

## Options

| Option | Default | Description |
| --- | --- | --- |
| `backend=auto\|libarchive\|7z\|unar` | `auto` | Extraction backend selection |
| `max_files=<n>` | `100000` | Maximum extracted entry count |
| `max_bytes=<sz>` | `16g` | Maximum total extracted bytes (`k`/`m`/`g`/`t` suffixes) |
| `max_ratio=<n>` | `200` | Maximum extracted/source ratio (zip-bomb guard) |
| `symlinks=skip\|allow` | `skip` | Symlink extraction policy (escaping targets always blocked) |
| `password=<str>` | empty | Optional archive decryption password |
| `keep_root=0\|1` | `0` | Wrap each archive's contents under `<stem>/` |
| `exts=<.e1\|.e2>` | empty | Additional container extensions (pipe-separated) |
| `soft=0\|1` | `0` | Warn and keep original file on backend failure |
| `verbose=0\|1` | `0` | Log each converted container and backend used |

