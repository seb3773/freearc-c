# cls-wavpack (64-bit CLS v0.10 — Windows x64 & Linux)

Lightweight native streaming **lossless audio container & PCM/IEEE-Float compressor** (`WVPK`) for FreeArc-c (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`), powered by [**`dbry/WavPack`**](https://github.com/dbry/WavPack) (`BSD-3-Clause`, with x86_64 assembly acceleration on Linux x64 and Windows x64).

Scans solid asset streams for **WAV (`RIFF`)**, **RF64 / BW64** (`> 4 GiB` broadcast WAV), **RIFX** (big-endian WAV), and **AIFF / AIFF-C** (`NONE`, `twos`, `sowt`, `FL32`, `raw `) audio containers, preserves every container header, chunk (`fmt `, `JUNK`, `LIST`, `smpl`, `fact`, `bext`, `iXML`, missing odd pad byte) and trailing byte verbatim for **100% bit-exact** container reconstruction, and losslessly compresses **8 / 16 / 24 / 32-bit integer PCM** and **IEEE 32-bit float** (`1–255` channels) in constant-memory `<= 4 MiB` sub-chunks (with automatic raw literal fallback on incompressible streams such as DTS-in-WAV).

- **Windows x64**: `cls-wavpack.dll` (self-contained, zero external runtime DLLs)
- **Linux x86_64 / ARM64**: `cls-wavpack.so`
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (compatible with `4x4:wavpack`)
- **Integrity boundary**: Compressed WavPack blocks are validated via `WavpackGetNumErrors()`; literal non-audio/header spans are not checksummed by the plugin and rely on the FreeArc archive-level file CRC-32. Discard partial output on negative return.

---

## When to Use `cls-wavpack` vs Built-in `tta`

FreeArc-c already includes the native **TTA** codec (`-mtta` / `-mtta:m1`), which typically still yields slightly better compression ratios on ordinary **16-bit and 24-bit integer WAV / 7.1** audio. **`cls-wavpack`** excels as its specialist pro-audio companion:

| Workload | Recommended Choice | Measured Advantage |
|---|---|---|
| **IEEE 32-bit float WAV (`fmt=3` / `AIFC fl32`)** | **`cls-wavpack`** | Compresses float32 losslessly (`~50–55%`) where integer `tta` stalls (`59–100%`, **9 to 50 percentage points saved**). |
| **AIFF / AIFF-C (`NONE`, `sowt`, `FL32`)** | **`cls-wavpack`** | Compresses big-endian AIFF losslessly (`~45–53%`) where `tta` skips (`100%`). |
| **Fast multi-format decoding (`:f` / `:d` / `:h`)** | **`cls-wavpack`** | Typically decodes **~2×–4× faster** than `tta` (`~1.5–2×` faster than `tta:m1`) across 16/24-bit audio. |
| **16-bit / 24-bit / 7.1 integer WAV (max ratio)** | Built-in **`tta`** | Usually beats or matches `wavpack -hh -x2` by ~0.5–3.5 percentage points on pure integer PCM. |

---

## Build

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-wavpack.so`
- `cls/build/win64/cls-wavpack.dll`
- `cls/build/linux-arm64/cls-wavpack.so`

---

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `f` / `d` / `h` / `hh` | `fast`, `default`, `high`, `veryhigh` | `high` (`h`) | WavPack quality/speed preset (`f` fastest, `hh` strongest; aliases `normal`/`def` = `d`) |
| `x=` / `x0`..`x6` | `0`–`6` (`x` = `1`) | `0` (off) | Extra prediction search (`x2` with `hh` pushes float32/AIFF ratio, slower encode) |
| `b=` | `256k`–`64m` (or `1`–`64` MiB) | `8m` | Container scan buffer window |
| `min=` | `256`–`1m` bytes | `4096` | Minimum PCM payload size before invoking WavPack |
| `wav` / `nowav` | flag | `wav` | Enable/disable RIFF/RF64/BW64/RIFX WAV detection |
| `aiff` / `noaiff` | flag | `aiff` | Enable/disable FORM AIFF/AIFC detection |
| `raw=` | `<sr>,<8\|8s\|16\|24\|32\|32f>,<ch>[,le\|be]` | off | Treat entire stream as headerless interleaved PCM (for raw DAW/asset stems) |

---

## Usage Examples

```bash
# 1. Pro-audio WAV / RF64 / AIFF / 32-bit float archive
arc a -mwavpack:hh:x2 studio_stems.arc wav_and_aiff/

# 2. Fast high-ratio extraction mode for game audio builds
arc a -mt4 -m4x4:b8m:wavpack:h audio_bundle.arc audio/

# 3. Hybrid routing under -nobitexact: route .aif/.aiff + float stems to WavPack, standard WAVs to built-in TTA
# custom.groups:
#   $audio_pro *.aif *.aiff *.aifc *.f32 *.s24
#   $default *
arc a -nobitexact --groups=custom.groups \
    -m '$audio_pro=wavpack:hh:x2/$wav=tta/lzma' \
    project.arc project_dir/

# 4. Headerless raw 44.1 kHz 32-bit float stereo PCM stems
arc a -mwavpack:raw=44100,32f,2:hh:x2 raw_float.arc stem.f32le

# 5. Extract & verify (100% bit-exact including RIFF/AIFF chunks & metadata)
unarc t studio_stems.arc
unarc x studio_stems.arc -dpout/
```

See [arc.ini](arc.ini) for `[Compression methods]` aliases and [../../CLS_64BITS.md](../../CLS_64BITS.md) for deployment details.

