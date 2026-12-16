# cls-bzip3 (64-bit CLS v0.10 — Windows x64 & Linux)

Native in-process **BZip3** (**iczelia/bzip3 v1.5.5**, LGPL-3.0-or-later) CLS plugin for FreeArc-c (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`), using the official `BZ3v1` block stream framing.

- **Windows x64**: `cls-bzip3.dll` (self-contained, pure C, zero external runtime DLLs)
- **Linux x86_64 / ARM64**: `cls-bzip3.so`
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (compatible with `4x4:bzip3`)

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-bzip3.so`
- `cls/build/win64/cls-bzip3.dll`
- `cls/build/linux-arm64/cls-bzip3.so`

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `b=` | `1`–`511` (MiB), or `<N>k`/`<N>m` (`65k`–`511m`) | `16m` | BWT block size (`b=16`, `b=32m`, `b=65k`) |
| `l=` / `<n>` | `1`–`9` | `6` (`16m`) | Preset level mapping `1`..`9` → `1m, 2m, 4m, 8m, 12m, 16m, 32m, 48m, 64m` |

## Usage Examples

Place `cls-bzip3.so` (Linux) or `cls-bzip3.dll` (Windows x64) next to `arc` / `unarc` / `unarc.dll` (or in your `arc.ini` directory):

```bash
# Default 16 MiB BZip3 (no arc.ini needed)
arc a -mbzip3 archive.arc folder/

# Strong text / log compression with 64 MiB BWT block
arc a -mbzip3:b=64m archive.arc folder/

# Multi-threaded 4x4 chunking across CPU cores
arc a -mt4 -m4x4:b4m:bzip3:b=4m archive.arc folder/

# Group routing via named method alias in arc.ini (bz3_mix = $text=bzip3:b=32m / $code=bzip3:b=32m / lzma)
arc a -mbz3_mix -cfg=cls/cls-bzip3/arc.ini archive.arc folder/

# Or direct CLI group routing without modifying arc.ini:
arc a -m '$text=bzip3:b=32m/$code=bzip3:b=32m/lzma' archive.arc folder/

# Extract (cls-bzip3 beside unarc / unarc.dll / arc.sfx)
unarc x archive.arc -dpout/
```

See [arc.ini](arc.ini) in this directory for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS deployment & development details.

