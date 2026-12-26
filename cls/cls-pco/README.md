# cls-pco — FreeArc-c CLS v0.11 Plugin for `pcodec` (`pco`)

64-bit native Rust CLS v0.11 plugin (`ClsMain` export only) wrapping
[`pcodec/pcodec`](https://github.com/pcodec/pcodec) (`pco = "1.1.0"`, Apache-2.0)
for lossless compression of numerical sequences (`u8`–`u64`, `i8`–`i64`, `f16`,
`f32`, `f64`).

## Features

- **100% bit-exact lossless** (preserves IEEE-754 signed zeros and `NaN` payloads verbatim).
- **Auto-detects NumPy `.npy` (v1.0 / v2.0 / v3.0)** files (`CLS_PROBE` returns `95` on a complete valid header and `90` on any valid 8-byte `.npy` prefix; falls back to `CLS_FULL_READ` if `CLS_PARTIAL_READ` returns `-2`) and preserves exact header bytes verbatim.
- **Explicit raw typed streams** via `type=f16|f32|f64|i8..i64|u8..u64`, `be=0|1`, `hdr=<bytes>`, and `cols=<N>` (column deinterleaving for multivariate sensor/telemetry streams).
- **Hardened `PCO1` v1 framing** with dual CRC-32 checked before decoding, `256 KiB` bounded reads, automatic raw fallback (`REC_RAW`) when input is unrecognized or incompressible, and exact `-9` (`CLS_ERROR_NO_MORE_DATA_REQUIRED`) propagation.
- **Thread-safe & deterministic** (`CLS_THREAD_SAFE = 1`, `CLS_STREAM_MODE = 11`). Default memory: `96` / `304` MiB (`maxout=256m` drives decode estimate).

## Options

| Option | Default | Description |
|---|---|---|
| `l=` / `level=` | `8` | Pco compression level (`0..12`) |
| `b=` / `block=` | `16m` | Chunk size (`64k..256m`) |
| `maxout=` | `256m` | Maximum decoded chunk size (`1m..512m`) |
| `npy=` | `1` | Auto-detect NumPy `.npy` headers (`0\|1`) |
| `type=` | `none` | Explicit raw type (`f16`, `f32`, `f64`, `i8`..`i64`, `u8`..`u64`, `none`) |
| `be=` / `endian=` | `0` / `le` | Byte order for raw `type=` streams (`0\|1` or `le\|be`) |
| `hdr=` | `0` | Fixed leading header bytes to preserve verbatim in raw `type=` mode (`0..16m`) |
| `cols=` / `stride=` | `1` | Deinterleave `N` numeric columns before compressing (`1..65536`) |
| `delta=` | `auto` | `auto`, `none`, `lookback`, `c1`..`c7` |
| `mode=` | `auto` | `auto`, `classic`, `dict` |
| `verify=` | `1` | Verify reconstructed `raw_crc32` on decode (`0\|1`) |

## Build (optional Rust target)

Kept outside `make -C cls all-platforms` so offline C/C++ builds remain unaffected:

```bash
make -C cls pco          # builds available platforms into cls/build/{linux,win64,linux-arm64}/
make -C cls pco-linux    # cls/build/linux/cls-pco.so
make -C cls pco-win64    # cls/build/win64/cls-pco.dll
make -C cls pco-arm64    # cls/build/linux-arm64/cls-pco.so
make -C cls/cls-pco test # cargo test --locked
```

## Examples

```bash
# Auto-detected .npy float/int datasets (no arc.ini needed)
arc a -mpco archive.arc tensors/*.npy

# Raw interleaved 3-column float32 sensor log (e.g., x, y, z)
arc a -mpco:type=f32:cols=3:l=10 sensors.arc imu.f32
```

## License

Apache-2.0 (`cls-pco` and upstream [`pcodec/pcodec`](https://github.com/pcodec/pcodec)).

