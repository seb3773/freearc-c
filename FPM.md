# FreeArc Plugin Modules (FPM) Guide & C SDK

> **Language:** **English** · [Русский](FPM.ru.md)

This guide explains **FPM (FreeArc Plugin Modules)** — FreeArc-c's lightweight, high-level extension plugin system (ABI v1, [`fpm/fpm.h`](fpm/fpm.h)) designed to sit above stream-level [`cls/`](cls/) codecs without altering the legacy `.arc` container format or adding overhead when unused.

---

## 1. Concept: FPM vs CLS

| Aspect | CLS (`cls-*.so` / `cls-*.dll`) | FPM (`fpm-*.so` / `fpm-*.dll`) |
|---|---|---|
| Layer | **Byte-stream codec** inside a solid block | **Archive-level extension** around CLI operations |
| Entry point | `ClsMain` ([`cls.h`](src/Compression/_CLS/cls.h)) | `FpmMain` ([`fpm/fpm.h`](fpm/fpm.h)) |
| Discovery | Auto-scanned for `--auto-cls` / `-m<name>` | **Strict lazy-load** only when `--fpm=` is passed |
| CWD lookup | Allowed when resolving codec libraries | **Never** auto-searched (explicit `--fpm-dir` or `<exe_dir>/fpm` / `<exe_dir>` / path) |
| Affects `.arc` bytes? | Yes (encodes block payloads) | **No** (`.arc` format stays 100% legacy-compatible, bit-exact or `-nobitexact`) |
| Included in SFX / `libunarc`? | Yes (for decompression / `--embed-cls`) | **No** (`#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)`) |

### Planned Capability Families
`FPM_API_VERSION 1` defines capability bits via `FPM_CAP_*`:
- **`FPM_CAP_HOOK`** *(active in v1)* — Lifecycle/metadata hooks (`FPM_ARCHIVE_BEGIN`, `FPM_ENTRY`, `FPM_ARCHIVE_END`). Exercised by [`fpm-manifest`](fpm/fpm-manifest/).
- **`FPM_CAP_VERIFY`** *(reserved)* — Reserved bit for dedicated verify-only host op (current archive signing/verification is implemented by [`fpm-sign`](fpm/fpm-sign/) via `FPM_CAP_HOOK` + `FPM_CAP_ARC_TAP`).
- **`FPM_CAP_CONTAINER`** *(active in v1)* — External container read/convert (`FPM_CONTAINER_EXTRACT`, two-phase `FPM_CONTAINER_FLAG_PROBE` + extract into host-managed temp dir before `PRE_ADD` / `write_archive`). Exercised by [`fpm-convert`](fpm/fpm-convert/).
- **`FPM_CAP_STORAGE`** *(reserved)* — Virtual/remote archive I/O backends (SFTP, S3, WebDAV).
- **`FPM_CAP_KEY`** *(reserved)* — External key/secret providers (OS keyring, SSH agent, vault).
- **`FPM_CAP_ARC_TAP`** *(active in v1)* — Streaming write-tap (`FPM_ARC_BYTES`) receiving archive bytes in-flight as volumes are written. Exercised by [`fpm-hash`](fpm/fpm-hash/).
- **`FPM_CAP_PRE_ADD`** *(active in v1)* — Opt-in pre-write entry hook (`FPM_STAGE_PRE_ADD`) returning `ALLOW`/`SKIP`/`ABORT`/`STOP` before `write_archive`. Exercised by [`fpm-pathcheck`](fpm/fpm-pathcheck/) and [`fpm-probe`](fpm/fpm-probe/).

---

## 2. CLI Usage, Discovery & Security

```bash
# Short name (looks in --fpm-dir, then <exe_dir>/fpm/, then <exe_dir>/)
arc a --fpm=manifest backup.arc ./data

# With plugin options after ':'
arc a --fpm=manifest:fmt=csv,out=inventory.csv backup.arc ./data

# Repeatable for multiple plugins
arc a --fpm=manifest:fmt=jsonl --fpm=manifest:fmt=csv,out=inv.csv backup.arc ./data

# Explicit search directory or direct plugin path
arc a --fpm-dir=/opt/freearc/fpm --fpm=manifest backup.arc ./data
arc a --fpm=/opt/freearc/fpm/fpm-manifest.so:stem=1 backup.arc ./data

# Unpacker commands (forwarded automatically to unarc)
arc l --fpm=manifest backup.arc
arc t --fpm=manifest:fmt=csv backup.arc
arc x --fpm=manifest backup.arc -dp./out

# Discovery & quick options help (strictly scans --fpm-dir, <exe_dir>/fpm/, <exe_dir>/; never CWD)
arc --list-fpm
arc --fpm-dir=/opt/freearc/fpm --list-fpm
arc --fpm-info sign
arc --fpm-info /opt/freearc/fpm/fpm-sign.so
```

Supported host commands:
- **`arc`**: `a`, `m`, `mf` (internal id `M`), `u`, `f`, `d`, `j` (emits both newly written entries and `verbatim_blocks` with exact per-block `compressor`).
- **`unarc`**: `l`, `v`, `lt`, `lb`, `t`, `x`, `e`, `p` (emits exact solid-block index and `compressor` from `DIRECTORY_BLOCK`).

### Security Model
Because FPM plugins run outside the codec stream sandbox (arbitrary file I/O, hooks, future networking):
1. **Zero CWD auto-loading**: placing `fpm-manifest.so` / `fpm-manifest.dll` in the current working directory will **not** load it when `--fpm=manifest` is invoked.
2. **Trusted `arc.ini` only**: `--fpm` and `--fpm-dir` options placed in `[Default options]` work from `-cfg=<path>`, `<exe_dir>/arc.ini`, and `/etc/arc.ini`, but are **ignored with a warning** when auto-discovered from `./arc.ini` (CWD).
3. **Search order for short names** (`<name>` → `fpm-<name>.so` / `fpm-<name>.dll`, lowercased):
   1. `--fpm-dir=<dir>` (if explicitly specified)
   2. `<exe_dir>/fpm/`
   3. `<exe_dir>/`
4. **Explicit paths** (containing `/` or `\`) are loaded directly.
5. **Windows drive letters** (e.g. `C:\path\fpm-manifest.dll:fmt=csv`) are preserved when splitting `<path>:<params>`.

### Configuring Defaults via `arc.ini`
Use `[Default options]` in a **trusted** `arc.ini` (see [`arc.ini.example`](arc.ini.example)):
```ini
[Default options]
a = --fpm=manifest:fmt=jsonl
arc = --fpm=notify:on=error,desktop=1
unarc = --fpm=xattr:optional=1
```
Override for a single command with `--no-fpm` (or `--fpm-`):
```bash
arc a --no-fpm backup.arc ./data
arc a --no-fpm --fpm=manifest backup.arc ./data
```

### Binary Size Footprint (Measured, Stripped)
Compile-time toggle: `make ENABLE_FPM=0` removes all FPM host code completely (SFX stubs and `libunarc` always exclude FPM).

| Platform | Binary | Current size (stripped) | Notes |
|---|---|---:|---|
| **Win64** | `arc.exe` | `2 296 320 B` | FPM enabled (`+12 800 B` measured at initial ABI v1 baseline) |
| **Win64** | `unarc.exe` | `892 416 B` | FPM enabled (`+8 192 B` measured at initial ABI v1 baseline) |
| **Win64** | `arc.sfx.exe` | `812 544 B` | FPM excluded (`+0 B`, 0 FPM strings) |
| **Win64** | `arc-mini.sfx.exe` | `456 192 B` | FPM excluded (`+0 B`, 0 FPM strings) |
| **Win64** | `unarc.dll` | `799 232 B` | FPM excluded (`+0 B`, 0 FPM strings) |
| **Win64** | `fpm-manifest.dll` | `205 824 B` | Static libgcc/libstdc++, exports `FpmMain` only |
| **Linux** | `arc` | `1 821 696 B` | FPM enabled (`+12 288 B` measured at initial ABI v1 baseline) |
| **Linux** | `unarc` | `578 272 B` | FPM enabled (`+4 096 B` measured at initial ABI v1 baseline) |
| **Linux** | `arc.sfx` / `arc-mini.sfx` | `508 608 B` / `204 820 B` | FPM excluded (`+0 B`, verified `0 FPM strings`) |
| **Linux** | `libunarc.so` | `535 136 B` | FPM excluded (`+0 B`, verified `0 FPM strings`) |
| **Linux** | `fpm-manifest.so` | `30 456 B` | Exports `FpmMain` only, 0 extra `.so` deps |

*All 22 bundled plugin sizes (Linux / Win64) are listed in the handbook (`docs/freearc-c-handbook.html` §7b). `tests/test_fpm_abi.py` verifies `0 FPM strings` on `arc.sfx`, `arc-mini.sfx`, and `libunarc.so`.*

**Runtime overhead when unused:** zero `dlopen`, zero directory scans, zero extra allocations, and zero instructions inside compression/decompression loops.

---

## 3. ABI v1 Reference (`fpm/fpm.h`)

Every plugin exports a **single C symbol**:
```c
typedef int __cdecl FPM_CALLBACK(void *instance, int op, void *ptr, int64_t n);
typedef int __cdecl FPM_MAIN(int operation, FPM_CALLBACK callback, void *instance);
FPM_EXPORT FPM_MAIN FpmMain;
```
All structures use `#pragma pack(push, FPM, 1)` and begin with `uint32_t struct_size` for forward compatibility. Always check `sz >= (int)sizeof(Struct)` when reading event payloads.

### Operations (`operation`)
| Operation | Value | Payload via `FPM_CB_GET_EVENT_DATA` |
|---|---:|---|
| `FPM_INIT` | `1` | — (register ID, version, description, help, caps, read params) |
| `FPM_DONE` | `2` | — (release resources before unload) |
| `FPM_ARCHIVE_BEGIN` | `10` | `const FpmArchiveInfo *` |
| `FPM_ENTRY` | `11` | `const FpmEntryInfo *` |
| `FPM_ARCHIVE_END` | `12` | `const FpmArchiveSummary *` |
| `FPM_ARC_BYTES` | `13` | `const FpmArcBytes *` (streaming write-tap during archive write, requires `FPM_CAP_ARC_TAP`) |
| `FPM_CONTAINER_EXTRACT` | `14` | `FpmContainerRequest *` (probe or extract external container into host temp dir, requires `FPM_CAP_CONTAINER`) |

### Exact Host Lifecycle Ordering (Critical!)

Understanding exact call order prevents subtle state-reset bugs:

- **On `arc` creation (`a` / `m` / `M`):**
  1. `FPM_INIT` (once per `--fpm=` spec; repeated flags get distinct `instance` pointers)
  2. `FPM_CONTAINER_EXTRACT` (`FPM_CAP_CONTAINER` only):
     - First pass with `flags = FPM_CONTAINER_FLAG_PROBE`, `dest_dir = NULL` — return `FPM_ACTION_SKIP` fast for non-containers (zero temp dirs created).
     - Second pass with `flags = 0`, `dest_dir = <host temp dir>` — extract, set `out_file_count`, `out_total_bytes`, and optional `out_flags |= FPM_CONTAINER_FLAG_KEEP_ROOT`.
  3. `FPM_ARCHIVE_BEGIN` + `FPM_ENTRY` (`stage = FPM_STAGE_PRE_ADD`) (`FPM_CAP_PRE_ADD` only) — return `FPM_ACTION_ALLOW` (`0`), `FPM_ACTION_SKIP` (`1`), `FPM_ACTION_ABORT` (`2`, exit ≠ 0), or `FPM_ACTION_STOP` (`3`, clean dry-run exit `0`).
  4. `write_archive`: **`FPM_ARC_BYTES` (`FPM_CAP_ARC_TAP` only) streams bytes *during* archive write — *before* the post-write `FPM_ARCHIVE_BEGIN`!** Returning `FPM_ACTION_ABORT` (`2`) or a hard negative error aborts the write cleanly (exit ≠ 0).
     - **Rule:** Never reset streaming hash/signature buffers inside `FPM_ARCHIVE_BEGIN`! Reset per-run state inside `FPM_ARCHIVE_END` (and initialize lazily on `FPM_INIT`).
  5. `FPM_ARCHIVE_BEGIN` (`FPM_CAP_HOOK` only) — skipped if `begin_sent` was already delivered for this plugin instance.
  6. `FPM_ENTRY` (`stage = FPM_STAGE_ADD`, `FPM_CAP_HOOK` only) — emits all regular files and verbatim blocks with exact `block_index` and `compressor`.
  7. `FPM_ARCHIVE_END` (`FPM_CAP_HOOK` only) — guaranteed even on fatal error exits (called from `atexit()` with `exit_code != 0`).
  8. Host deletes any container temp directories **after** `FPM_ARCHIVE_END` (so post-write hooks can still inspect extracted files).
  9. `FPM_DONE` (called in reverse load order before `dlclose`/`FreeLibrary`).
- **On `unarc` (`l` / `v` / `lt` / `lb` / `t` / `x` / `e` / `p`):**
  1. `FPM_INIT` → `FPM_ARCHIVE_BEGIN` (note: fail-closed plugins such as `fpm-sign` verify signatures **here** before extraction writes any file!) → `FPM_ENTRY` (`LIST`/`TEST`/`EXTRACT`) → `FPM_ARCHIVE_END` → `FPM_DONE`.

### Capability Bitmask (`FPM_CB_SET_CAPS`, `n`)
| Flag | Bit | Description |
|---|---:|---|
| `FPM_CAP_HOOK` | `1 << 0` | Lifecycle hooks (`FPM_ARCHIVE_BEGIN`, `FPM_ENTRY`, `FPM_ARCHIVE_END`). |
| `FPM_CAP_VERIFY` | `1 << 1` | Reserved for future dedicated verify-only host op. |
| `FPM_CAP_CONTAINER` | `1 << 2` | Active in v1: external container probe/extract (`FPM_CONTAINER_EXTRACT`). |
| `FPM_CAP_STORAGE` | `1 << 3` | Reserved for remote/virtual archive I/O backends. |
| `FPM_CAP_KEY` | `1 << 4` | Reserved for external key/secret providers. |
| `FPM_CAP_ARC_TAP` | `1 << 5` | Active in v1: streaming in-flight write-tap (`FPM_ARC_BYTES`). |
| `FPM_CAP_PRE_ADD` | `1 << 6` | Active in v1: opt-in pre-write entry filter/analyzer (`FPM_STAGE_PRE_ADD`). |

### Complete Packed Event Structs (`#pragma pack(push, FPM, 1)`)

```c
typedef struct FpmArchiveInfo {
  uint32_t    struct_size;    /* sizeof(FpmArchiveInfo) */
  uint32_t    flags;          /* FPM_ARC_FLAG_SOLID(1), MULTIVOL(2), ENCRYPTED(4), SFX(8), STEM_NAME(16) */
  int32_t     cmd;            /* 'a','u','f','m','M','l','v','L','b','t','x','e','p' */
  uint32_t    volume_count;   /* Number of volumes (1 for single-file) */
  uint64_t    entry_count;    /* Known entry count (0 if unknown) */
  uint64_t    archive_size;   /* Total archive size in bytes (0 if unknown) */
  const char *archive_path;   /* UTF-8 base archive path */
  const char *method;         /* UTF-8 compression method (may be NULL/empty) */
} FpmArchiveInfo;

typedef struct FpmEntryInfo {
  uint32_t    struct_size;        /* sizeof(FpmEntryInfo) */
  uint32_t    flags;              /* IS_DIR(1), IS_SYMLINK(2), HAS_CRC(4), HAS_MODE(8), HAS_COMPSIZE(16), HAS_UID_GID(32), HAS_VOL_INDEX(64) */
  int32_t     stage;              /* ADD(1), LIST(2), TEST(3), EXTRACT(4), PRE_ADD(5) */
  int32_t     status;             /* OK/EXTRACTED(0), SKIPPED(1), ERROR(2), OVERWRITTEN(3) */
  int32_t     block_index;        /* Solid block index (-1 if unknown) */
  uint32_t    crc32;              /* Valid when FPM_ENTRY_HAS_CRC */
  uint32_t    mode;               /* POSIX mode/attrs when FPM_ENTRY_HAS_MODE */
  uint32_t    reserved;           /* Set to 0 */
  int64_t     mtime;              /* Unix timestamp seconds (0 if unknown) */
  uint64_t    size;               /* Uncompressed size in bytes */
  uint64_t    compsize;           /* Solid-block packed size when FPM_ENTRY_HAS_COMPSIZE */
  const char *rel_path;           /* UTF-8 stored path inside archive */
  const char *disk_path;          /* UTF-8 source/dest disk path (may be NULL) */
  const char *symlink_target;     /* UTF-8 symlink target (may be NULL) */
  const char *compressor;         /* UTF-8 solid-block compressor (may be NULL) */
  uint32_t    uid;                /* POSIX uid when FPM_ENTRY_HAS_UID_GID */
  uint32_t    gid;                /* POSIX gid when FPM_ENTRY_HAS_UID_GID */
  uint32_t    first_volume_index; /* 1-based volume when FPM_ENTRY_HAS_VOL_INDEX */
} FpmEntryInfo;

typedef struct FpmArchiveSummary {
  uint32_t    struct_size;        /* sizeof(FpmArchiveSummary) */
  int32_t     cmd;
  int32_t     exit_code;          /* 0 on success, non-zero on error */
  uint32_t    volume_count;
  uint64_t    elapsed_ms;
  uint64_t    entry_count;
  uint64_t    file_count;
  uint64_t    dir_count;
  uint64_t    skipped_count;
  uint64_t    error_count;
  uint64_t    total_orig_bytes;
  uint64_t    total_packed_bytes;
  const char *archive_path;
  const char *first_volume_path;  /* Always check this first for multi-volume verify! */
} FpmArchiveSummary;

typedef struct FpmArcBytes {
  uint32_t    struct_size;  /* sizeof(FpmArcBytes) */
  uint32_t    volume_index; /* 1-based volume index */
  uint64_t    offset;       /* Byte offset within this volume */
  uint64_t    len;          /* Number of bytes in data */
  const void *data;         /* Read-only byte buffer */
} FpmArcBytes;

typedef struct FpmContainerRequest {
  uint32_t    struct_size;     /* sizeof(FpmContainerRequest) */
  uint32_t    flags;           /* Input: FPM_CONTAINER_FLAG_PROBE (1<<0) */
  uint32_t    out_flags;       /* Output: FPM_CONTAINER_FLAG_KEEP_ROOT (1<<1) */
  uint32_t    reserved;        /* Set to 0 */
  const char *src_path;        /* UTF-8 source container path on disk */
  const char *dest_dir;        /* UTF-8 host-owned temp dir (NULL during PROBE) */
  uint64_t    max_files;       /* Optional host hint (0 = plugin default) */
  uint64_t    max_bytes;       /* Optional host hint (0 = plugin default) */
  uint64_t    out_file_count;  /* Output: extracted non-dir count */
  uint64_t    out_total_bytes; /* Output: total extracted bytes */
} FpmContainerRequest;
```

### Shared Header-Only Helpers (`fpm/common/`)

Reuse these audited, zero-dependency headers instead of reimplementing crypto or detection logic:

| Header | Purpose |
|---|---|
| `common/b3.h` | Standalone BLAKE3 hasher (streaming + full-file dedup). |
| `common/blake2b.h` | BLAKE2b-512 / variable-output hasher (used by `fpm-sign`). |
| `common/cls_detect.h` | Filename-only scanner for installed `cls-*` plugins (side-effect free) plus the 18-plugin `--auto-cls` allowlist (`is_auto_cls`, mirrors `kAutoClsOrder[]`) and small JSON/CSV helpers. |
| `common/crc32.h` | Fast CRC-32 (SFV/IEEE). |
| `common/ed25519.h` | Portable Ed25519 sign/verify (Minisign-compatible, rejects small-order keys). |
| `common/fpm_util.h` | Shared safe helpers: `AtomicFile` / `write_all_atomic`, UTF-8 Win32 I/O, strict param parsers, RFC-8259 JSON escaping, `secure_zero`. |
| `common/gzip_stream.h` | Streaming gzip/BGZF reader (uses vendored `Z_SOLO` zlib subset; detects truncated streams). |
| `common/lang_detect.h` | Context-guarded language/region heuristics for game trees. |
| `common/md5.h` | MD5 streaming hasher. |
| `common/sha256.h` | SHA-256 streaming hasher. |
| `common/sha512.h` | SHA-512 streaming hasher (used by Ed25519). |
| `common/utf8.h` | UTF-8 validator, Cyrillic NFC/case-folding, legacy encoding detector. |

### Host Callbacks (`op`)
| Callback | Value | Semantics |
|---|---:|---|
| `FPM_CB_GET_PARAMSTR` | `1` | Copies UTF-8 option string into `ptr` (cap `n`); returns length. |
| `FPM_CB_LOG` | `2` | Logs UTF-8 string `ptr` at level `n` (`FPM_LOG_INFO=0`, `WARN=1`, `ERROR=2`). |
| `FPM_CB_GET_ARCHIVE_PATH` | `3` | Copies current UTF-8 archive path into `ptr` (cap `n`). |
| `FPM_CB_GET_EXE_DIR` | `4` | Copies UTF-8 host executable directory into `ptr` (cap `n`). |
| `FPM_CB_GET_VERSION` | `5` | Copies host version string (e.g. `"1.5.1"`) into `ptr` (cap `n`). |
| `FPM_CB_GET_EVENT_DATA` | `6` | Sets `*(const void **)ptr` to the current event payload; returns `struct_size`. |
| `FPM_CB_GET_SIDECAR_PATH` | `7` | Input: ASCIIZ suffix in `ptr` (e.g. `".xattr"`); output: resolved sidecar path honoring `--checksum-stem` (cap `n`). |
| `FPM_CB_SET_CAPS` | `101` | (`FPM_INIT`) Registers `FPM_CAP_*` bitmask passed in `n`. |
| `FPM_CB_SET_ID` | `102` | (`FPM_INIT`) Registers ASCIIZ plugin ID (`ptr`). |
| `FPM_CB_SET_VERSION` | `103` | (`FPM_INIT`) Registers ASCIIZ plugin version (`ptr`). |
| `FPM_CB_SET_DESC` | `104` | (`FPM_INIT`) Registers ASCIIZ short description (`ptr`, shown by `arc --list-fpm` and `--fpm-info`). |
| `FPM_CB_SET_SOFT_FAIL` | `105` | (`FPM_INIT`) If `n=1`, plugin errors warn without aborting the host command. |
| `FPM_CB_SET_HELP` | `106` | (`FPM_INIT`, optional) Registers concise multi-line ASCIIZ usage & options help (`ptr`, shown by `arc --fpm-info <name>`). |

### Return Codes
- `FPM_OK` / `FPM_ACTION_ALLOW` (`0`), `FPM_ACTION_SKIP` (`1`, pre-add skip), `FPM_ACTION_ABORT` (`2`, abort `rc != 0`), `FPM_ACTION_STOP` (`3`, clean dry-run stop `rc == 0`).
- Entry statuses (`FpmEntryInfo.status`): `FPM_STATUS_OK` / `FPM_STATUS_EXTRACTED` (`0`), `FPM_STATUS_SKIPPED` (`1`), `FPM_STATUS_ERROR` (`2`), `FPM_STATUS_OVERWRITTEN` (`3`).
- Errors: `FPM_ERROR_GENERAL` (`-1`), `FPM_ERROR_NOT_IMPLEMENTED` (`-2`), `FPM_ERROR_INVALID_PARAM` (`-3`), `FPM_ERROR_IO` (`-4`), `FPM_ERROR_SOFT` (`-5`, non-fatal warning).

### Event Structs
- **`FpmArchiveInfo`**: `struct_size`, `flags` (`SOLID`, `MULTIVOL`, `ENCRYPTED`, `SFX`, `STEM_NAME`), `cmd`, `volume_count`, `entry_count`, `archive_size`, `archive_path`, `method`.
- **`FpmEntryInfo`**: `struct_size`, `flags` (`IS_DIR`, `IS_SYMLINK`, `HAS_CRC`, `HAS_MODE`, `HAS_COMPSIZE`, `HAS_UID_GID`, `HAS_VOL_INDEX`), `stage` (`ADD`, `LIST`, `TEST`, `EXTRACT`, `PRE_ADD`), `status` (`OK`/`EXTRACTED`, `SKIPPED`, `ERROR`, `OVERWRITTEN`), `block_index`, `crc32`, `mode`, `reserved`, `mtime`, `size`, `compsize` *(solid-block packed size)*, `rel_path`, `disk_path`, `symlink_target`, `compressor`, `uid`, `gid`, `first_volume_index` *(1-based starting volume)*.
- **`FpmArchiveSummary`**: `struct_size`, `cmd`, `exit_code`, `elapsed_ms`, `entry_count`, `file_count`, `dir_count`, `skipped_count`, `error_count`, `total_orig_bytes`, `total_packed_bytes`, `volume_count`, `archive_path`, `first_volume_path`.
- **`FpmArcBytes`**: `struct_size`, `volume_index` (1-based), `offset` (in volume), `len`, `data` (read-only chunk).
- **`FpmContainerRequest`**: `struct_size`, `flags` (`FPM_CONTAINER_FLAG_PROBE=1`, `FPM_CONTAINER_FLAG_KEEP_ROOT=2`), `out_flags`, `reserved`, `src_path`, `dest_dir` (`NULL` during probe), `max_files`, `max_bytes`, `out_file_count`, `out_total_bytes`.

---

## 4. Writing Your Own C Plugin

Because `fpm/fpm.h` is a pure C ABI header, you can write plugins in C with zero runtime bloat (Rust and Free Pascal SDK examples will follow once additional capability families stabilize).

Save this minimal example as `fpm/fpm-hello/fpm-hello.c`:

```c
#include <stdio.h>
#include "fpm.h"

static uint64_t g_entries = 0;

FPM_EXPORT int __cdecl FpmMain(int op, FPM_CALLBACK cb, void *inst) {
  if (!cb) return FPM_ERROR_INVALID_PARAM;

  switch (op) {
  case FPM_INIT:
    cb(inst, FPM_CB_SET_ID, "hello", 0);
    cb(inst, FPM_CB_SET_VERSION, "1.0.0", 0);
    cb(inst, FPM_CB_SET_DESC, "Minimal FPM lifecycle counter example", 0);
    cb(inst, FPM_CB_SET_HELP, "Usage: --fpm=hello (no options)", 0);
    cb(inst, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK);
    cb(inst, FPM_CB_SET_SOFT_FAIL, NULL, 1);
    return FPM_OK;

  case FPM_ARCHIVE_BEGIN:
    g_entries = 0;
    return FPM_OK;

  case FPM_ENTRY: {
    const FpmEntryInfo *e = NULL;
    int sz = cb(inst, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz >= (int)sizeof(FpmEntryInfo) && e)
      g_entries++;
    return FPM_OK;
  }

  case FPM_ARCHIVE_END: {
    char msg[128];
    snprintf(msg, sizeof(msg), "seen %llu entries", (unsigned long long)g_entries);
    cb(inst, FPM_CB_LOG, msg, FPM_LOG_INFO);
    return FPM_OK;
  }

  case FPM_DONE:
    return FPM_OK;

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}
```

### Build Commands

**Linux (`.so`, exporting only `FpmMain`):**
```bash
gcc -O2 -fPIC -fvisibility=hidden -Wall -Wextra -Ifpm \
    fpm/fpm-hello/fpm-hello.c \
    -shared -Wl,--version-script=fpm/fpm-exports.map \
    -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -s \
    -o fpm/build/linux/fpm-hello.so
```

**Windows x64 (`.dll` via MinGW-w64):**
```bash
x86_64-w64-mingw32-gcc -O2 -fvisibility=hidden -Wall -Wextra -Ifpm \
    fpm/fpm-hello/fpm-hello.c \
    -shared -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -s \
    -o fpm/build/win64/fpm-hello.dll
```

**Test:**
```bash
arc a --fpm-dir=fpm/build/linux --fpm=hello test.arc ./some_dir
```

### Notes for Future Rust & Free Pascal Plugins
- Export a single unmangled C symbol named `FpmMain` with `cdecl` calling convention (Rust: `#[no_mangle] pub extern "C" fn FpmMain(...)`, FPC: `function FpmMain(...): LongInt; cdecl; export;`).
- Match `#pragma pack(push, FPM, 1)` (`#[repr(C, packed)]` in Rust, `packed record` in Free Pascal) and always verify `struct_size` returned by `FPM_CB_GET_EVENT_DATA`.
- **No static C++ destructors & per-instance state**: on POSIX, `FPM_ARCHIVE_END` may run from the host's `atexit()` handler *after* `dlopen()`ed `__cxa_atexit` destructors execute in LIFO order, and repeated `--fpm=<name>:...` flags share one library mapping. All bundled C++ plugins store state in a heap-allocated `std::map<void *, State> *` keyed by `instance` and release it in `FPM_DONE`.
- Dedicated Rust and Free Pascal templates will be added in `fpm/templates/` as FPM expands.

### Hardening, Build & Verification Checklist
- **Exports & dependencies (enforced by `python3 tests/test_fpm_abi.py`)**:
  - Linux / RISC-V 64: export **`FpmMain` only** (`-Wl,--version-script=fpm-exports.map -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -Wl,--build-id=none -Wl,-z,relro,-z,now -s`, `-fno-exceptions -fno-rtti -fvisibility=hidden`). Allowed `DT_NEEDED`: `libc.so.6`, `libstdc++.so.6`, `libm.so.6`, `libgcc_s.so.1`, `libpthread.so.0`, `libdl.so.2`.
  - Windows x64: export **`FpmMain` only** (`-static-libgcc -static-libstdc++ -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -s`). Allowed imports: **`KERNEL32.dll`, `msvcrt.dll` only** (`dlopen`/`LoadLibraryW` optional external runtimes like `libarchive` or `libnotify` instead of linking them).
  - Always guard `if (!cb) return FPM_ERROR_INVALID_PARAM;` at the very top of `FpmMain`.
  - Always check `sz >= (int)sizeof(Struct)` on every `FPM_CB_GET_EVENT_DATA` call.
  - Use **UTF-16 wide Win32 APIs** (`CreateFileW`, `_wfopen`, `FindFirstFileW`, `CreateProcessW`) for Unicode paths on Windows.
  - **Zero shell injection**: never call `system()` or `/bin/sh -c`; use `fork`/`execvp` (POSIX) or `CreateProcessW` (Win32).
  - **Sidecar paths**: query `FPM_CB_GET_SIDECAR_PATH` so `--checksum-stem` is honored automatically.
  - **Container plugins (`FPM_CAP_CONTAINER`)**: always enforce anti zip-slip (`..`, absolute paths, drive letters, control chars, escaping symlinks), `max_files`, `max_bytes`, and `max_ratio` on *every* backend (returning `FPM_ACTION_ABORT` even when `soft=1`).
- **Build & test commands**:
  ```bash
  # Add <name> to FPM_PLUGINS, all, win64 in fpm/Makefile (riscv64 picks up FPM_PLUGINS automatically)
  make -C fpm -j4 build/linux/fpm-<name>.so build/win64/fpm-<name>.dll build/linux-riscv64/fpm-<name>.so
  python3 tests/test_fpm_abi.py
  build/linux/arc --fpm-dir=fpm/build/linux --list-fpm
  build/linux/arc --fpm-dir=fpm/build/linux --fpm-info <name>
  wine build/win64/arc.exe --fpm-dir=fpm/build/win64 --list-fpm
  qemu-riscv64 -L /usr/riscv64-linux-gnu build/linux-riscv64/arc --fpm-dir=fpm/build/linux-riscv64 --list-fpm
  ```

---

## 5. Bundled Plugins

| Plugin | README | Output |
|---|---|---|
| `fpm-manifest` | [`fpm/fpm-manifest/README.md`](fpm/fpm-manifest/README.md) | JSONL / CSV sidecar inventory with entry metadata, block index, `compressor`, and summary |
| `fpm-xattr` | [`fpm/fpm-xattr/README.md`](fpm/fpm-xattr/README.md) | Saves/restores POSIX xattrs (`user.*` default, no symlink follow) or Win32 portable attributes in `<archive>.xattr` / `<stem>.xattr` |
| `fpm-notify` | [`fpm/fpm-notify/README.md`](fpm/fpm-notify/README.md) | Completion/error notifications (`FPM_ARCHIVE_END` guaranteed on `rc != 0`) via `cmd=`, webhook, `libnotify.so.4`/`notify-send`, or `syslog` (`FPM_ERROR_SOFT` default) |
| `fpm-hash` | [`fpm/fpm-hash/README.md`](fpm/fpm-hash/README.md) | Streaming in-flight BLAKE3 (`.b3`), SHA-256 (`.sha256`), MD5 (`.md5`), SFV/CRC-32 (`.sfv`), XXH3-64 (`.xxh3`), and XXH3-128 (`.xxh128`) volume sidecars via `FPM_ARC_BYTES` (zero re-read, `repack`/`all`/`both`, `eol=`, `mode=`, multi-volume aware) |
| `fpm-pathcheck` | [`fpm/fpm-pathcheck/README.md`](fpm/fpm-pathcheck/README.md) | Cross-platform path & collision validator (`FPM_CAP_PRE_ADD` `warn`/`skip`/`abort` before writing + `unarc` audit) |
| `fpm-probe` | [`fpm/fpm-probe/README.md`](fpm/fpm-probe/README.md) | Sampled pre-flight corpus analyzer (entropy, sampled `XXH3-64` or opt-in `exact=1` full **BLAKE3** duplicates + `dup_out=`, installed-CLS scanner via `common/cls_detect.h`, `cls_dir=`, `dry_run=1`, JSON output) |
| `fpm-filehash` | [`fpm/fpm-filehash/README.md`](fpm/fpm-filehash/README.md) | Per-file BLAKE3 (`.files.b3`), SHA-256 (`.files.sha256`), MD5 (`.files.md5`), SFV/CRC-32 (`.files.sfv`), XXH3-64 (`.files.xxh3`), and XXH3-128 (`.files.xxh128`) lists (`b3sum`/`sha256sum`/`md5sum`/`xxhsum`/RSFV/QuickSFV/RapidCRC/NewCrc compatible; `eol=`, `sep=`, `mode=`, `check=<path>`) with post-extract verification |
| `fpm-repack` | [`fpm/fpm-repack/README.md`](fpm/fpm-repack/README.md) | Game-directory repack inventory (21 families incl. `dispack`, `flac`, `zipnn`, `.wem`/`FSB5`, `balrogg`, `pja`/`ppa`/`paia`, `cso`/`ecm`, scientific), installed-CLS scanner (`cls_dir=`), nested-container (ZIP CD/bit-3, UE `.pak`, `.Z`) & redist/PE audit, JSON/JSONL reports, and `arc.groups` generator (`dry_run=1`, `LIST`) |
| `fpm-rinex` | [`fpm/fpm-rinex/README.md`](fpm/fpm-rinex/README.md) | GNSS RINEX v2/v3/v4 & CRINEX v1.0/v3.0 metadata & optional `body=1` epoch completeness inspector (JSONL/CSV, `dry_run=1`) |
| `fpm-metrics` | [`fpm/fpm-metrics/README.md`](fpm/fpm-metrics/README.md) | Command-level JSON / JSONL / Prometheus textfile metrics exporter on `FPM_ARCHIVE_END` (atomic writes, `soft=1` default, errors included) |
| `fpm-fits` | [`fpm/fpm-fits/README.md`](fpm/fpm-fits/README.md) | Zero-CFITSIO FITS / `.fits.gz` header & HDU cataloger (2880-byte blocks, zero pixel loading, `.fitscat.jsonl`, `dry_run=1`, `LIST`) |
| `fpm-fastq` | [`fpm/fpm-fastq/README.md`](fpm/fpm-fastq/README.md) | Streaming O(1) FASTQ / `.fastq.gz` (BGZF-aware) QC stats with Phred `+33`/`+64`/`ambiguous` detection and zero stored sequences (`dry_run=1`, `LIST`) |
| `fpm-geo` | [`fpm/fpm-geo/README.md`](fpm/fpm-geo/README.md) | Zero-dependency TIFF v42 / BigTIFF v43 / GeoTIFF IFD & GeoKeys (`34735`/`34736`/`34737`) cataloger with `bbox`, `GDAL_NODATA`, zero pixel loading (`.geocat.jsonl`, `dry_run=1`, `LIST`) |
| `fpm-selective` | [`fpm/fpm-selective/README.md`](fpm/fpm-selective/README.md) | Game-tree selective classifier (`rules=` + shared `common/lang_detect.h` heuristics, `keep_lang=`, `lang=`, `minconf=`) exporting files-only `@listfile`s (`.selective.{required,optional,lang-*,4k,dlc,bonus,soundtrack,artbook,tools}`) and `.selective.jsonl` (`dry_run=1`, `ADD`, `LIST`) |
| `fpm-exif` | [`fpm/fpm-exif/README.md`](fpm/fpm-exif/README.md) | Zero-dependency JPEG/PNG/TIFF/WebP/GIF metadata & EXIF auditor (64-bit `fseeko`, `gps=0` default, `has_xmp`/`has_icc`/`has_comment`/`has_thumb`/`has_anim`/`metadata_bytes`, `list=`, `fail=gps\|meta`, JSONL/CSV, `dry_run=1`, `LIST` `no_source`) |
| `fpm-dicom` | [`fpm/fpm-dicom/README.md`](fpm/fpm-dicom/README.md) | Zero-dependency privacy-safe DICOM Part 10 cataloger (`pii=0` default, `hashuid=1` w/ optional `salt=`, Explicit/Implicit LE + Explicit BE + `SQ` undef-length skip, stops before `PixelData`, `.dicomcat.jsonl`, `dry_run=1`, `LIST` `no_source`) |
| `fpm-1c` | [`fpm/fpm-1c/README.md`](fpm/fpm-1c/README.md) · [`RU`](fpm/fpm-1c/README.ru.md) | Zero-dependency 1C:Enterprise backup inventory & cold-backup checker (`1CD` 4K/8K–64K, `.dt` `1CIBDmpF0..3`, `.cf*`/`.epf`/`.erf`, disk+entry `live=warn\|fail\|off`, streaming SHA-256, `.1c.jsonl` & `@listfile`s, `dry_run=1`, `LIST` `no_source`) |
| `fpm-charset` | [`fpm/fpm-charset/README.md`](fpm/fpm-charset/README.md) · [`RU`](fpm/fpm-charset/README.ru.md) | Zero-ICU UTF-8 path (`raw_path_hex`), Cyrillic NFC/case-collision, and legacy text encoding auditor (`CP1251`/`CP866`/`KOI8-R`/`ISO-8859-5`/`UTF-16`, `scan=<dir>`, `fail=off\|names\|any`, shared `common/utf8.h`) |
| `fpm-hdf5` | [`fpm/fpm-hdf5/README.md`](fpm/fpm-hdf5/README.md) | Zero-dependency HDF5 / NetCDF-4 / MATLAB v7.3 / NetCDF Classic (`CDF-1/2/5`) metadata cataloger (v0–v3 superblocks, `OHDR` v1/v2, `TREE`/`SNOD`/`HEAP` + dense `FRHP`/`FHDB`/`FHIB` + `BTHD`/`BTIN`/`BTLF`, layouts v1–v4, filters v1/v2, `GCOL` `vlen` attrs, `.h5cat.jsonl`, `dry_run=1`, `LIST` `no_source`) |
| `fpm-sign` | [`fpm/fpm-sign/README.md`](fpm/fpm-sign/README.md) | Zero-dependency Minisign-compatible Ed25519 archive signing & fail-closed pre-extraction verification (`.minisig` `"ED"`, in-flight `FPM_ARC_BYTES`, multi-volume sign & verify, `keygen=` `0600` POSIX, `optional=0\|1`, `--checksum-stem`, rejects scrypt `"Sc"` keys in v1) |
| `fpm-ignore` | [`fpm/fpm-ignore/README.md`](fpm/fpm-ignore/README.md) | Zero-dependency `.arcignore` / `.gitignore` and size-based `PRE_ADD` filter (negation `!`, `**`, `dir/`, `preset=dev\|cache\|all`, `max_size=`/`min_size=`/`skip_empty=`, `dry_run=1`, JSONL `out=`) |
| `fpm-convert` | [`fpm/fpm-convert/README.md`](fpm/fpm-convert/README.md) | One-step external archive converter (`.zip`/`.7z`/`.tar.*`/`.rar`/...) via static minimal `libarchive 3.8.12` (+ decoder-only `xz 5.8.5` & repo `zlib`/`bzip2`/`zstd`/`lz4`) + optional `7z`/`unar` fallback (no shell), security guards, `keep_root=0\|1`, `password=` (`arc a --fpm=convert out.arc input.7z -m5`) |

