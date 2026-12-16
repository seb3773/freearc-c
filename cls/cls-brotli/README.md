# cls-brotli (64-bit CLS v0.10 — Windows x64 & Linux)

Native in-process **Brotli** (**google/brotli v1.2.1**, MIT License) CLS plugin for FreeArc-c (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`).

- **Windows x64**: `cls-brotli.dll` (self-contained, pure C, zero external runtime DLLs)
- **Linux x86_64 / ARM64**: `cls-brotli.so`
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (compatible with `4x4:brotli`)

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-brotli.so`
- `cls/build/win64/cls-brotli.dll`
- `cls/build/linux-arm64/cls-brotli.so`

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `q=` / `l=` / `<n>` | `0`–`11` | `6` | Compression quality (`q=11`, `l11`, or bare `11`) |
| `w=` / `lgwin=` | `10`–`30` | `22` | Window bits (`2^w` bytes, `22`=4 MiB, `24`=16 MiB; `>24` enables Large Window Brotli) |
| `t` / `text` / `mode=` | `generic`\|`text`\|`font` | `generic` | Input hint (`:t` enables UTF-8 text context optimization) |

## Usage Examples

Place `cls-brotli.so` (Linux) or `cls-brotli.dll` (Windows x64) next to `arc` / `unarc` / `unarc.dll` (or in your `arc.ini` directory):

```bash
# Default quality 6 streaming Brotli (no arc.ini needed)
arc a -mbrotli archive.arc folder/

# Max text compression for HTML/JSON/JS/SVG/code
arc a -mbrotli:11:t archive.arc folder/

# Large-window Brotli (64 MiB window) + SREP
arc a -msrep+brotli:q=9:w=26 archive.arc folder/

# Group routing via named method alias in arc.ini (brotli_mix = $text=brotli:11:t / $code=brotli:11:t / lzma)
arc a -mbrotli_mix -cfg=cls/cls-brotli/arc.ini archive.arc folder/

# Or direct CLI group routing without modifying arc.ini:
arc a -m '$text=brotli:11:t/$code=brotli:11:t/lzma' archive.arc folder/

# Extract (cls-brotli beside unarc / unarc.dll / arc.sfx)
unarc x archive.arc -dpout/
```

See [arc.ini](arc.ini) in this directory for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS deployment & development details.

