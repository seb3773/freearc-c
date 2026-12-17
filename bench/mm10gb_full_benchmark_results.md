# Global Comparative Benchmark: 10 GB Corpus (79,431 files)
- **Date**: 2026-11-24 / 2026-11-25 (`v1.4.5`)
- **Uncompressed regular-file payload**: 10,000,000,000 bytes (9.313 GiB / 9536.7 MiB) (`10,017,494,016` bytes via `du -sb` including directory inodes)
- **Machine**: 11th Gen Intel(R) Core(TM) i3-1115G4 @ 3.00GHz (2 cores / 4 threads, AVX2/AVX-512, NVMe SSD)

## Detailed Comparative Results

| Compressor | Profile / Method | Archive Size (B) | Size (GiB) | Ratio (%) (of 10 GB) | Encoding Time | Encoding Speed | Decoding Time | Decoding Speed |
|---|---|---|---|---|---|---|---|---|
| **FreeArc-c (Bit-Exact)** | `-mx (Standard)` | 3,961,852,890 B | 3.690 GiB | 39.62% | 1333.2 s (22.2 m) | 7.15 MiB/s | 63.9 s (1.1 m) | 149.2 MiB/s |
| **Zstandard 1.5.4** | `--ultra -22 -T4` | 3,816,208,568 B | 3.554 GiB | 38.16% | 7102.8 s (118.4 m) | 1.34 MiB/s | 27.7 s (0.5 m) | 344.3 MiB/s |
| **7-Zip 26.02** | `-mx=9 -ms=on` | 3,652,676,518 B | 3.402 GiB | 36.53% | 4931.5 s (82.2 m) | 1.93 MiB/s | 76.3 s (1.3 m) | 125.0 MiB/s |
| **FreeArc-c (`v1.4.0` Nobitexact)** | `-nobitexact -mx` | 3,602,280,111 B | 3.355 GiB | 36.02% | 1416.4 s (23.6 m) | 6.73 MiB/s | 889.7 s (14.8 m) | 10.7 MiB/s |
| **FreeArc-c (`v1.4.5` Nobitexact)** | **`-nobitexact -mx`** | **3,352,618,009 B** | **3.122 GiB** | **33.53%** | **1007.7 s (16.8 m)** | **9.46 MiB/s** | **353.3 s (5.9 m)** | **27.00 MiB/s** |

## Analysis & Key Takeaways (`v1.4.5`)
- **FreeArc-c `v1.4.5 -nobitexact` vs `Bit-Exact`**:
  * Size gain: **−609,234,881 bytes** (**−581.01 MiB**, **−15.38%**)
  * Encoding speed: **1.32× faster** (1007.7 s vs 1333.2 s)
- **FreeArc-c `v1.4.5 -nobitexact` vs `v1.4.0 -nobitexact`**:
  * Size gain: **−249,662,102 bytes** (**−238.10 MiB**, **−6.93%**)
  * Encoding speed: **~28.9% faster** (1007.7 s vs 1416.4 s)
  * Decoding speed: **2.52× faster** (353.3 s vs 889.7 s)
  * Legacy `unarc.exe 0.67` compatibility (Wine `t`): **All OK** (`rc=0`, `448.9 s`)
- **FreeArc-c `v1.4.5 -nobitexact` vs 7-Zip Ultra (`-mx=9`)**:
  * Size: FreeArc-c is **300,058,509 bytes (286.16 MiB, 8.21%) smaller** than 7-Zip
  * Encoding speed: FreeArc-c is **4.89× faster** than 7-Zip Ultra (1007.7 s vs 4931.5 s)
- **FreeArc-c `v1.4.5 -nobitexact` vs Zstandard (`--ultra -22 -T4`)**:
  * Ratio: FreeArc-c beats Zstandard Ultra by **463,590,559 bytes** (**442.11 MiB**, **−12.15%**)
  * Encoding speed: FreeArc-c is **7.05× faster** (1007.7 s vs 7102.8 s); Zstandard decoding is faster (27.7 s vs 353.3 s)
