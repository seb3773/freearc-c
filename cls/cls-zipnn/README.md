# cls-zipnn (64-bit CLS v0.11 — Windows x64 & Linux)

Self-contained, pure-C99 **lossless AI model weight precompressor** (`ZNN1` v1) for FreeArc-c (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`).

Zero external dependencies (no Python, no pthread, no vendored FSE/zstd). Applies ZipNN-style exponent/sign/mantissa byte-plane separation (technique inspired by IBM Research's Apache-2.0 [`zipnn/zipnn`](https://github.com/zipnn/zipnn)) so downstream entropy/LZ codecs (`zstd`, `lzma`, `brotli`, `bsc`) compress **BF16 / FP16 / FP32** LLM weights far better and faster.

## Key Features

- **100% bit-exact & bijective:** Preserves every IEEE-754/bfloat16 bit pattern verbatim (including `+0.0`, `-0.0`, `±Inf`, subnormals, and quiet/signaling `NaN` payloads). Exhaustively verified over all 65,536 16-bit patterns.
- **Auto-detected containers (no `raw=` needed):**
  - **`.safetensors`:** Bounded JSON header parser; transforms `BF16`, `F16`, and `F32` tensor spans in bounded chunks (handles out-of-order entries, zero-size tensors, gaps/padding, and concatenated solid streams). Keeps JSON header, `__metadata__`, padding, and other dtypes (`F8_*`, `I*`, `U*`, `F64`, `BOOL`) verbatim.
  - **`.gguf` v2/v3:** Parses metadata KV (honoring `general.alignment`, default `32`) and tensor descriptors; transforms `F32`, `F16`, and `BF16` tensors. Preserves headers, alignment padding, and quantized tensors (`Q4_0`–`Q8_K`, `IQ*`, `TQ*`, `MXFP4`, etc.) verbatim. Unknown GGML types trigger a safe verbatim fallback.
- **Headerless / PyTorch blobs:** Opt-in `raw=bf16|fp16|fp32` (alias `dtype=`) handles extracted raw tensor buffers (e.g. `.bin`, `.pt` payloads), including odd trailing bytes.
- **Hardened `ZNN1` v1 framing:** Dual IEEE CRC-32 (`hdr_crc32`, `orig_crc32`, `trl_crc32` via `cls_crc32.h`), strict anti-OOM caps, trailing-garbage rejection, exact `-9` / write-error propagation, zero mutable globals (`CLS_THREAD_SAFE = 1`, `CLS_STREAM_MODE = 11`, `CLS_PROBE = -2`).

### Exact Transforms

- **BF16 (`dtype=1`) / FP16 (`dtype=2`):** Rotate sign bit 15 down to bit 7:
  - Plane 0 = `x[14:7]` (pure 8-bit exponent for BF16; `{exp[4:0], mant[9:7]}` for FP16)
  - Plane 1 = `{x[15], x[6:0]}` (`{sign, mant[6:0]}`)
- **FP32 (`dtype=3`):** Rotate sign bit 31 down to bit 23:
  - Plane 0 = `x[30:23]` (pure 8-bit exponent)
  - Plane 1 = `{x[31], x[22:16]}` (`{sign, mant[22:16]}`)
  - Plane 2 = `x[15:8]`
  - Plane 3 = `x[7:0]`

## Build

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-zipnn.so` (`46,920 B`)
- `cls/build/win64/cls-zipnn.dll` (`49,152 B`)
- `cls/build/linux-arm64/cls-zipnn.so` (`67,328 B`)

## Usage & Parameters

| Parameter | Values / Range | Default | Description |
|---|---|---|---|
| `b=` (alias `chunk=`) | `64k`–`64m` | `16m` | Maximum raw bytes per emitted `TAG_TENSOR` chunk (`k`/`K`/`m`/`M` suffixes supported) |
| `raw=` (alias `dtype=`) | `off`, `none`, `auto`, `bf16`, `f16`, `fp16`, `f32`, `fp32` | `off` | Auto-detect `.safetensors`/`.gguf` (`off`), or transform headerless streams directly |

```bash
# Auto-detect .safetensors and .gguf v2/v3 (recommended: zstd:1 is both faster and smaller on Gaussian weights)
arc a -mzipnn+zstd:1 weights.arc model.safetensors
arc a -mzipnn+lzma:16m weights.arc model.safetensors

# Headerless raw tensor blobs (e.g. extracted PyTorch .bin/.pt)
arc a -mzipnn:raw=bf16+zstd:1 weights.arc layer.bin
arc a -mzipnn:raw=fp16:b=4m+zstd:1 weights.arc layer_fp16.bin
arc a -mzipnn:raw=fp32+zstd:1 weights.arc layer_fp32.bin
```

## Measured Ratio & Speed (FreeArc-c Linux x86_64)

16 MiB synthetic Gaussian LLM weights (`μ = 0`, `σ = 0.02`, LayerNorm-style outliers every 1024 elements) wrapped in `.safetensors`:

| Method | BF16 (`16,777,349 B`) | FP16 (`16,777,348 B`) | FP32 (`16,777,348 B`) |
|---|---:|---:|---:|
| `zstd:1` | `78.00%` (`186.8 / 315.9 MB/s`) | `91.83%` (`273.1 / 265.0 MB/s`) | `92.57%` (`266.7 / 375.5 MB/s`) |
| `zstd:3` | `78.02%` (`114.9 / 222.2 MB/s`) | `91.87%` (`187.0 / 372.9 MB/s`) | `92.66%` (`134.8 / 234.6 MB/s`) |
| `lzma:16m` | `71.04%` (`1.7 / 16.4 MB/s`) | `90.18%` (`2.6 / 19.4 MB/s`) | `92.13%` (`5.1 / 22.8 MB/s`) |
| `bitshuffle+zstd:3` | `75.44%` (`63.1 / 291.5 MB/s`) | `94.17%` (`46.4 / 247.0 MB/s`) | `87.93%` (`168.2 / 520.6 MB/s`) |
| **`zipnn+zstd:1`** | **`68.05%`** (`100.2 / 176.3 MB/s`) | **`84.49%`** (`66.3 / 145.1 MB/s`) | **`84.03%`** (`213.0 / 335.1 MB/s`) |
| `zipnn+zstd:3` | `70.37%` (`49.7 / 144.2 MB/s`) | `84.50%` (`102.1 / 247.2 MB/s`) | `85.18%` (`105.2 / 230.3 MB/s`) |
| **`zipnn+lzma:16m`** | **`67.73%`** (`2.2 / 26.4 MB/s`) | `85.70%` (`2.6 / 20.5 MB/s`) | `84.56%` (`5.2 / 24.3 MB/s`) |

> **Tip:** Prefer `-mzipnn+zstd:1` over `-mzipnn+zstd:3` on floating-point LLM weights — it avoids wasting time searching for LZ matches in high-entropy mantissa planes and consistently matches or beats `zstd:3` (and even beats `lzma:16m` on FP16/FP32 while running ~25×–40× faster on encode and ~7×–15× faster on decode).

